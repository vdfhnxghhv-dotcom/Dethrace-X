/*
 * The D3D8 device behind the renderer: palettes, resources freed late, the 2D overlay quad.
 */
#include "drv.h"
#include "brassert.h"

#include <string.h>
#include <xgraphics.h>

typedef struct video_deferred {
    struct video_deferred* next;
    IDirect3DResource8* resource;
    DWORD fence;
    int vb_class;
    UINT width, height, levels;
    D3DFORMAT format;
} video_deferred;

typedef struct {
    float x, y, z, rhw;
    float u, v;
} screen_vertex;
#define SCREEN_FVF (D3DFVF_XYZRHW | D3DFVF_TEX1)

/* bring-up counts of what the driver holds on the GPU */
static int sTexLive, sVbLive;
static br_size_t sTexBytes, sVbBytes, sTexPadding;

/*
 * Small vertex buffers share slabs. D3D gives every buffer whole 4 KB pages of its own, and most of the game's are
 * far smaller (a track is ~1000 models of a few hundred vertices each), so on their own they took about twice what
 * they hold. A slab's buffers are headers of our own registered at their place in it (XGSetVertexBufferHeader, as
 * D3D does for buffers loaded in place); one given back is reused once the GPU is past it and the device no longer
 * holds it (a stream source keeps an internal reference).
 */
#define SUB_SLAB_BYTES (128 * 1024)
#define SUB_MAX_BYTES (32 * 1024)
#define SUB_ALIGN 64

typedef struct sub_range {
    br_uint_32 off, len;
} sub_range;

typedef struct sub_slab {
    struct sub_slab* next;
    br_uint_8* base;
    br_uint_32 used;
    int nfree, maxfree;
    sub_range* free; /* by offset; none touch */
} sub_slab;

typedef struct sub_vb {
    IDirect3DVertexBuffer8 hdr; /* first: what is handed out */
    sub_slab* slab;
    br_uint_32 off, len;
    DWORD fence;
    struct sub_vb* next;
} sub_vb;

static sub_slab *sSlabs, *sSubHint;
static sub_vb *sSubFreed, *sSubFreedTail; /* given back, oldest first */
static int sSubLive, sSlabCount;
static IDirect3DVertexBuffer8* sCacheDropVB; /* locked to drop the GPU's vertex cache */
static br_size_t sSubBytes;

static br_size_t resource_bytes(IDirect3DResource8* r, int* is_tex) {
    *is_tex = 0;
    if (IDirect3DResource8_GetType(r) == D3DRTYPE_TEXTURE) {
        D3DSURFACE_DESC desc;
        br_size_t n = 0;
        UINT i, levels = IDirect3DTexture8_GetLevelCount((IDirect3DTexture8*)r);
        for (i = 0; i < levels; i++) {
            IDirect3DTexture8_GetLevelDesc((IDirect3DTexture8*)r, i, &desc);
            n += desc.Size;
        }
        *is_tex = 1;
        return n;
    }
    if (IDirect3DResource8_GetType(r) == D3DRTYPE_VERTEXBUFFER) {
        *is_tex = 2; /* sizes counted where they are made */
        return 0;
    }
    return 0;
}

static void count_resource(IDirect3DResource8* r, int sign) {
    int kind;
    br_size_t n = resource_bytes(r, &kind);
    if (kind == 1) {
        sTexLive += sign;
        sTexBytes += sign * (long)n;
        sTexPadding += sign * (long)(((n + 4095) & ~(br_size_t)4095) - n);
    } else if (kind == 2) {
        sVbLive += sign;
        sVbBytes += sign * (long)n;
    }
}

/*
 * Mipmapped maps (all made at once when a race has loaded) share chunks, as the small vertex buffers share slabs: D3D
 * gives each texture whole pages of its own and takes its time over every one. A map's texture is a header of our own
 * registered at its place in a chunk (XGSetTextureHeader); a chunk goes once its last map has and the GPU is past
 * them.
 */
#define TEX_CHUNK_BYTES (512 * 1024)

typedef struct tex_chunk {
    struct tex_chunk* next;
    br_uint_8* base;
    br_uint_32 size, used;
    int live;
    DWORD fence;
} tex_chunk;

typedef struct arena_tex {
    IDirect3DTexture8 hdr; /* first: what is handed out */
    tex_chunk* chunk;
    br_uint_32 bytes;
} arena_tex;

static tex_chunk *sTexChunks, *sTexChunksGone;
static int sArenaLive, sArenaChunks;
static br_size_t sArenaBytes;

/* the bytes from a texture's start to its last level's end (D3D aligns each level), to D3D's alignment: measured on
   the header registered at a place of no consequence, as locking only works out addresses */
static __declspec(align(4096)) br_uint_8 sArenaMeasure[4096];

static br_uint_32 arena_bytes(const IDirect3DTexture8* texture) {
    IDirect3DTexture8 copy = *texture, *hdr = &copy; /* Register adds the place to Data: a copy of the header */
    D3DSURFACE_DESC desc;
    D3DLOCKED_RECT first, last;
    UINT levels = IDirect3DTexture8_GetLevelCount(hdr);
    br_uint_32 n;

    D3DResource_Register((D3DResource*)hdr, sArenaMeasure);
    IDirect3DTexture8_GetLevelDesc(hdr, levels - 1, &desc);
    IDirect3DTexture8_LockRect(hdr, 0, &first, NULL, D3DLOCK_READONLY);
    IDirect3DTexture8_UnlockRect(hdr, 0);
    IDirect3DTexture8_LockRect(hdr, levels - 1, &last, NULL, D3DLOCK_READONLY);
    IDirect3DTexture8_UnlockRect(hdr, levels - 1);
    n = (br_uint_32)((br_uint_8*)last.pBits - (br_uint_8*)first.pBits) + desc.Size;
    return (n + D3DTEXTURE_ALIGNMENT - 1) & ~(br_uint_32)(D3DTEXTURE_ALIGNMENT - 1);
}

static tex_chunk* arena_chunk_with(br_uint_32 bytes) {
    tex_chunk* c;
    for (c = sTexChunks; c != NULL; c = c->next) {
        if (c->size - c->used >= bytes)
            return c;
    }
    return NULL;
}

static br_uint_32 arena_chunk_size(br_uint_32 bytes) {
    return bytes > TEX_CHUNK_BYTES ? (bytes + 4095) & ~4095u : TEX_CHUNK_BYTES;
}

/* memory a texture of this kind would take now: a new chunk's, or none if one has room */
br_size_t VIDEO_ArenaNeed(UINT width, UINT height, UINT levels, D3DFORMAT format) {
    IDirect3DTexture8 hdr;
    br_uint_32 bytes;

    XGSetTextureHeader(width, height, levels, 0, format, D3DPOOL_DEFAULT, &hdr, 0, 0);
    bytes = arena_bytes(&hdr);
    return arena_chunk_with(bytes) != NULL ? 0 : arena_chunk_size(bytes);
}

IDirect3DTexture8* VIDEO_ArenaTextureGet(HVIDEO hVideo, UINT width, UINT height, UINT levels, D3DFORMAT format) {
    arena_tex* t = BrMemAllocate(sizeof(*t), BR_MEMORY_DRIVER);
    tex_chunk* c;
    br_uint_32 bytes;

    if (t == NULL)
        return NULL;
    XGSetTextureHeader(width, height, levels, 0, format, D3DPOOL_DEFAULT, &t->hdr, 0, 0);
    bytes = arena_bytes(&t->hdr);
    c = arena_chunk_with(bytes);
    if (c == NULL) {
        br_uint_32 size = arena_chunk_size(bytes);
        br_uint_8* base = XPhysicalAlloc(size, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (base == NULL) {
            BrMemFree(t);
            return NULL;
        }
        c = BrMemAllocate(sizeof(*c), BR_MEMORY_DRIVER);
        c->base = base;
        c->size = size;
        c->used = 0;
        c->live = 0;
        c->next = sTexChunks;
        sTexChunks = c;
        sArenaChunks++;
    }
    D3DResource_Register((D3DResource*)&t->hdr, c->base + c->used);
    c->used += bytes;
    c->live++;
    t->chunk = c;
    t->bytes = bytes;
    sArenaLive++;
    sArenaBytes += bytes;
    return &t->hdr;
}

void VIDEO_ArenaTexturePut(HVIDEO hVideo, IDirect3DTexture8* tex) {
    arena_tex* t = (arena_tex*)tex;
    tex_chunk *c, **link;

    if (t == NULL)
        return;
    /* the device's texture stage holds it: let go first, as the header goes now */
    if ((t->hdr.Common & D3DCOMMON_INTREFCOUNT_MASK) != 0) {
        IDirect3DDevice8_SetTexture(hVideo->dev, 0, NULL);
        StoredGLInvalidate();
    }
    c = t->chunk;
    c->live--;
    sArenaLive--;
    sArenaBytes -= t->bytes;
    BrMemFree(t);
    if (c->live == 0) {
        for (link = &sTexChunks; *link != c; link = &(*link)->next)
            ;
        *link = c->next;
        c->fence = IDirect3DDevice8_InsertFence(hVideo->dev);
        c->next = sTexChunksGone;
        sTexChunksGone = c;
    }
}

/* chunks the GPU is past (all of them if all) */
static void arena_reclaim(HVIDEO hVideo, int all) {
    tex_chunk** link = &sTexChunksGone;

    while (*link != NULL) {
        tex_chunk* c = *link;
        if (all || !IDirect3DDevice8_IsFencePending(hVideo->dev, c->fence)) {
            *link = c->next;
            XPhysicalFree(c->base);
            BrMemFree(c);
            sArenaChunks--;
        } else {
            link = &c->next;
        }
    }
}

static void slab_release(sub_slab* s) {
    sub_slab** link = &sSlabs;
    while (*link != s)
        link = &(*link)->next;
    *link = s->next;
    if (sSubHint == s)
        sSubHint = NULL;
    XPhysicalFree(s->base);
    BrMemFree(s->free);
    BrMemFree(s);
    sSlabCount--;
}

static sub_slab* slab_new(void) {
    sub_slab* s;
    br_uint_8* base = XPhysicalAlloc(SUB_SLAB_BYTES, MAXULONG_PTR, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);

    if (base == NULL)
        return NULL;
    s = BrMemAllocate(sizeof(*s), BR_MEMORY_DRIVER);
    s->base = base;
    s->used = 0;
    s->maxfree = 16;
    s->nfree = 1;
    s->free = BrMemAllocate(sizeof(sub_range) * s->maxfree, BR_MEMORY_DRIVER);
    s->free[0].off = 0;
    s->free[0].len = SUB_SLAB_BYTES;
    s->next = sSlabs;
    sSlabs = s;
    sSlabCount++;
    return s;
}

/* first fit */
static int slab_take(sub_slab* s, br_uint_32 len, br_uint_32* off) {
    int i;

    for (i = 0; i < s->nfree; i++) {
        sub_range* r = s->free + i;
        if (r->len >= len) {
            *off = r->off;
            r->off += len;
            r->len -= len;
            if (r->len == 0) {
                memmove(r, r + 1, (s->nfree - i - 1) * sizeof(*r));
                s->nfree--;
            }
            s->used += len;
            return 1;
        }
    }
    return 0;
}

static void slab_give(sub_slab* s, br_uint_32 off, br_uint_32 len) {
    int i = 0;

    while (i < s->nfree && s->free[i].off < off)
        i++;
    s->used -= len;
    if (i > 0 && s->free[i - 1].off + s->free[i - 1].len == off) {
        s->free[i - 1].len += len;
        if (i < s->nfree && off + len == s->free[i].off) {
            s->free[i - 1].len += s->free[i].len;
            memmove(s->free + i, s->free + i + 1, (s->nfree - i - 1) * sizeof(sub_range));
            s->nfree--;
        }
        return;
    }
    if (i < s->nfree && off + len == s->free[i].off) {
        s->free[i].off = off;
        s->free[i].len += len;
        return;
    }
    if (s->nfree == s->maxfree) {
        sub_range* n = BrMemAllocate(sizeof(sub_range) * s->maxfree * 2, BR_MEMORY_DRIVER);
        memcpy(n, s->free, sizeof(sub_range) * s->nfree);
        BrMemFree(s->free);
        s->free = n;
        s->maxfree *= 2;
    }
    memmove(s->free + i + 1, s->free + i, (s->nfree - i) * sizeof(sub_range));
    s->free[i].off = off;
    s->free[i].len = len;
    s->nfree++;
}

static IDirect3DVertexBuffer8* sub_get(br_size_t bytes) {
    br_uint_32 len = (br_uint_32)((bytes + SUB_ALIGN - 1) & ~(br_size_t)(SUB_ALIGN - 1)), off = 0;
    sub_slab* s;
    sub_vb* v;

    /* the slab the last one came from first: the models made every frame keep to one */
    s = sSubHint;
    if (s == NULL || SUB_SLAB_BYTES - s->used < len || !slab_take(s, len, &off)) {
        for (s = sSlabs; s != NULL; s = s->next) {
            if (s != sSubHint && SUB_SLAB_BYTES - s->used >= len && slab_take(s, len, &off))
                break;
        }
    }
    if (s == NULL) {
        s = slab_new();
        if (s == NULL || !slab_take(s, len, &off))
            return NULL;
    }
    sSubHint = s;
    v = BrMemAllocate(sizeof(*v), BR_MEMORY_DRIVER);
    XGSetVertexBufferHeader(0, 0, 0, D3DPOOL_DEFAULT, &v->hdr, 0);
    D3DResource_Register((D3DResource*)&v->hdr, s->base + off);
    v->slab = s;
    v->off = off;
    v->len = len;
    v->next = NULL;
    sSubLive++;
    sSubBytes += len;
    return &v->hdr;
}

static void sub_put(HVIDEO hVideo, IDirect3DVertexBuffer8* vb) {
    sub_vb* v = (sub_vb*)vb;
    v->fence = IDirect3DDevice8_InsertFence(hVideo->dev);
    v->next = NULL;
    if (sSubFreedTail != NULL)
        sSubFreedTail->next = v;
    else
        sSubFreed = v;
    sSubFreedTail = v;
}

/* the given-back ones the GPU and the device are done with go back into their slabs (up to the first the GPU may
   still read: the ones after it are newer); a slab left empty goes when another empty one is kept (the game makes
   some models every frame, which would make and free one each time) */
static int sub_reclaim(HVIDEO hVideo, int all) {
    sub_vb** link = &sSubFreed;
    sub_vb* prev = NULL;
    int n = 0;

    while (*link != NULL) {
        sub_vb* v = *link;
        if (!all && IDirect3DDevice8_IsFencePending(hVideo->dev, v->fence))
            break;
        if (all || (v->hdr.Common & D3DCOMMON_INTREFCOUNT_MASK) == 0) {
            sub_slab* s = v->slab;
            *link = v->next;
            if (sSubFreedTail == v)
                sSubFreedTail = prev;
            StoredGLForgetVertexBuffer(&v->hdr);
            slab_give(s, v->off, v->len);
            sSubLive--;
            sSubBytes -= v->len;
            BrMemFree(v);
            n++;
            if (s->used == 0) {
                sub_slab* o;
                for (o = sSlabs; o != NULL && (o == s || o->used != 0); o = o->next)
                    ;
                if (o != NULL || all)
                    slab_release(s);
            }
        } else {
            prev = v;
            link = &v->next;
        }
    }
    return n;
}

/*
 * One keyed magenta 565 texel drawn on black, read back: 0 if the key took it out. Tries the key as stored first.
 */
#define PROBE_W 32 /* a 64 byte pitch */
#define PROBE_H 4

static br_uint_16 probe_draw(HVIDEO hVideo, IDirect3DTexture8* src, IDirect3DTexture8* dst) {
    IDirect3DDevice8* dev = hVideo->dev;
    IDirect3DSurface8 *surf = NULL, *rt = NULL, *z = NULL;
    D3DLOCKED_RECT lr;
    RECT r = { 0, 0, 1, 1 };
    br_uint_16 px;

    IDirect3DTexture8_GetSurfaceLevel(dst, 0, &surf);
    IDirect3DDevice8_GetRenderTarget(dev, &rt);
    IDirect3DDevice8_GetDepthStencilSurface(dev, &z);
    IDirect3DDevice8_SetRenderTarget(dev, surf, NULL);
    IDirect3DDevice8_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0, 1.0f, 0);
    VIDEO_DrawScreenTexture(hVideo, src, &r, 1, VIDEO_SCREEN_KEYED, 0xF81F);
    IDirect3DDevice8_SetRenderTarget(dev, rt, z);
    if (surf != NULL)
        IDirect3DSurface8_Release(surf);
    if (rt != NULL)
        IDirect3DSurface8_Release(rt);
    if (z != NULL)
        IDirect3DSurface8_Release(z);
    IDirect3DDevice8_BlockUntilIdle(dev);
    IDirect3DTexture8_LockRect(dst, 0, &lr, NULL, D3DLOCK_READONLY);
    px = *(volatile br_uint_16*)lr.pBits;
    IDirect3DTexture8_UnlockRect(dst, 0);
    return px;
}

/*
 * The NV2A compares a texture's colour key with the texel as stored (0xF81F for magenta in 565); xemu compares it
 * with the texel expanded to ARGB (0xFFFF00FF), so the 2D overlay's magenta covered the 3D there. Some backends
 * (hakuX's HLE GPU) do not compare it at all, and the magenta is drawn: the probe says so too, and DirectOverlay
 * falls back to the copy path, which leaves the key out with an alpha test. Asked once, by drawing, at the first
 * keyed draw: in a frame, as the overlay's own clears are (done as the device was opened, it spoilt the cars'
 * depth on the console).
 */
static void probe_key_565(HVIDEO hVideo) {
    IDirect3DDevice8* dev = hVideo->dev;
    IDirect3DTexture8 *src = NULL, *dst = NULL;
    D3DLOCKED_RECT lr;
    int i;
    float pic_scale = hVideo->pic_scale;
    int pic_x = hVideo->pic_x, pic_y = hVideo->pic_y, bb_width = hVideo->bb_width, bb_height = hVideo->bb_height;

    hVideo->key_probed = BR_TRUE;
    hVideo->key_565_argb = BR_FALSE;
    hVideo->key_565_works = BR_FALSE;
    if (FAILED(IDirect3DDevice8_CreateTexture(dev, PROBE_W, PROBE_H, 1, 0, D3DFMT_LIN_R5G6B5, 0, &src))
        || FAILED(IDirect3DDevice8_CreateTexture(dev, PROBE_W, PROBE_H, 1, 0, D3DFMT_LIN_R5G6B5, 0, &dst))) {
        goto done;
    }
    IDirect3DTexture8_LockRect(src, 0, &lr, NULL, 0);
    for (i = 0; i < PROBE_W * PROBE_H; i++)
        ((br_uint_16*)lr.pBits)[i] = 0xF81F;
    IDirect3DTexture8_UnlockRect(src, 0);

    hVideo->pic_scale = 1.0f;
    hVideo->pic_x = 0;
    hVideo->pic_y = 0;
    hVideo->bb_width = PROBE_W;
    hVideo->bb_height = PROBE_H;
    if (probe_draw(hVideo, src, dst) == 0) {
        hVideo->key_565_works = BR_TRUE; /* compared as stored */
    } else {
        hVideo->key_565_argb = BR_TRUE;
        if (probe_draw(hVideo, src, dst) == 0)
            hVideo->key_565_works = BR_TRUE; /* compared expanded to ARGB */
        else
            hVideo->key_565_argb = BR_FALSE; /* not compared at all */
    }
    BrLogPrintf("XBOXD3D: 565 colour key %s\n", !hVideo->key_565_works ? "not honoured"
            : hVideo->key_565_argb                                 ? "compared as ARGB"
                                                                   : "compared as stored");
done:
    if (src != NULL)
        IDirect3DTexture8_Release(src);
    if (dst != NULL)
        IDirect3DTexture8_Release(dst);
    hVideo->pic_scale = pic_scale;
    hVideo->pic_x = pic_x;
    hVideo->pic_y = pic_y;
    hVideo->bb_width = bb_width;
    hVideo->bb_height = bb_height;
}

br_boolean VIDEO_ColourKey565(HVIDEO hVideo) {
    if (!hVideo->key_probed)
        probe_key_565(hVideo);
    return hVideo->key_565_works;
}

HVIDEO VIDEO_Open(HVIDEO hVideo, IDirect3DDevice8* dev) {
    IDirect3DSurface8* bb;
    D3DSURFACE_DESC desc;

    memset(hVideo, 0, sizeof(*hVideo));
    hVideo->dev = dev;
    if (FAILED(IDirect3DDevice8_GetBackBuffer(dev, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) {
        return NULL;
    }
    IDirect3DSurface8_GetDesc(bb, &desc);
    IDirect3DSurface8_Release(bb);
    hVideo->bb_width = (int)desc.Width;
    hVideo->bb_height = (int)desc.Height;
    return hVideo;
}

void VIDEO_Close(HVIDEO hVideo) {
    int i;

    IDirect3DDevice8_SetStreamSource(hVideo->dev, 0, NULL, 0);
    IDirect3DDevice8_BlockUntilIdle(hVideo->dev);
    VIDEO_FrameDone(hVideo);
    sub_reclaim(hVideo, 1);
    arena_reclaim(hVideo, 1);
    if (sCacheDropVB != NULL) {
        IDirect3DResource8_Release((IDirect3DResource8*)sCacheDropVB);
        sCacheDropVB = NULL;
    }
    for (i = 0; i < VIDEO_VB_CLASSES; i++) {
        while (hVideo->vb_head[i] != NULL) {
            video_deferred* d = hVideo->vb_head[i];
            hVideo->vb_head[i] = d->next;
            IDirect3DResource8_Release(d->resource);
            BrMemFree(d);
        }
        hVideo->vb_tail[i] = NULL;
    }
    hVideo->vb_pooled = 0;
    while (hVideo->tex_head != NULL) {
        video_deferred* d = hVideo->tex_head;
        hVideo->tex_head = d->next;
        IDirect3DResource8_Release(d->resource);
        BrMemFree(d);
    }
    hVideo->tex_pooled = 0;
    for (i = 0; i < VIDEO_PALETTES; i++) {
        if (hVideo->palettes[i] != NULL) {
            IDirect3DPalette8_Release(hVideo->palettes[i]);
            hVideo->palettes[i] = NULL;
        }
    }
}

/*
 * A vertex buffer or texture the GPU may still be reading: released once it is past here.
 */
void VIDEO_DeferRelease(HVIDEO hVideo, IUnknown* resource) {
    video_deferred* d;

    if (resource == NULL)
        return;
    d = BrMemAllocate(sizeof(*d), BR_MEMORY_DRIVER);
    d->resource = (IDirect3DResource8*)resource;
    d->fence = IDirect3DDevice8_InsertFence(hVideo->dev);
    d->next = hVideo->deferred;
    hVideo->deferred = d;
}

void VIDEO_FrameDone(HVIDEO hVideo) {
    video_deferred** link = &hVideo->deferred;

    while (*link != NULL) {
        video_deferred* d = *link;
        if (!IDirect3DDevice8_IsFencePending(hVideo->dev, d->fence)) {
            *link = d->next;
            count_resource(d->resource, -1);
            IDirect3DResource8_Release(d->resource);
            BrMemFree(d);
        } else {
            link = &d->next;
        }
    }
    arena_reclaim(hVideo, 0);
    /* slab space given back is written again without dropping the GPU's vertex cache (gstored.c): dropped here, once,
       before anything is drawn from it */
    if (sub_reclaim(hVideo, 0) > 0) {
        BYTE* p;
        if (sCacheDropVB == NULL)
            IDirect3DDevice8_CreateVertexBuffer(hVideo->dev, 64, 0, 0, D3DPOOL_DEFAULT, &sCacheDropVB);
        if (sCacheDropVB != NULL) {
            IDirect3DVertexBuffer8_Lock(sCacheDropVB, 0, 0, &p, D3DLOCK_NOOVERWRITE);
            IDirect3DVertexBuffer8_Unlock(sCacheDropVB);
        }
    }
}

static int vb_class_of(br_size_t bytes) {
    int c = 0;
    while (c < VIDEO_VB_CLASSES - 1 && ((br_size_t)256 << c) < bytes)
        c++;
    return ((br_size_t)256 << c) >= bytes ? c : -1;
}

/*
 * A vertex buffer of at least bytes, ready to be written: one the GPU is done with from the pool, else a new one.
 * *vb_class is what VIDEO_VertexBufferPut wants back (-1: too big to pool).
 */
IDirect3DVertexBuffer8* VIDEO_VertexBufferGet(HVIDEO hVideo, br_size_t bytes, int* vb_class) {
    IDirect3DVertexBuffer8* vb;
    int c = vb_class_of(bytes);
    video_deferred* d;

    if (bytes <= SUB_MAX_BYTES) {
        vb = sub_get(bytes);
        if (vb != NULL) {
            *vb_class = VIDEO_VB_SUB;
            return vb;
        }
    }
    *vb_class = c;
    if (c >= 0) {
        d = hVideo->vb_head[c];
        if (d != NULL && !IDirect3DDevice8_IsFencePending(hVideo->dev, d->fence)) {
            hVideo->vb_head[c] = d->next;
            if (d->next == NULL)
                hVideo->vb_tail[c] = NULL;
            hVideo->vb_pooled -= (br_size_t)256 << c;
            vb = (IDirect3DVertexBuffer8*)d->resource;
            BrMemFree(d);
            return vb;
        }
        bytes = (br_size_t)256 << c;
    }
    {
        HRESULT hr = IDirect3DDevice8_CreateVertexBuffer(hVideo->dev, (UINT)bytes, 0, 0, D3DPOOL_DEFAULT, &vb);
        if (FAILED(hr))
            return NULL;
    }
    count_resource((IDirect3DResource8*)vb, 1);
    sVbBytes += bytes;
    return vb;
}

/*
 * Gives a vertex buffer back: reused once the GPU is past what has been drawn so far.
 */
void VIDEO_VertexBufferPut(HVIDEO hVideo, IDirect3DVertexBuffer8* vb, int vb_class) {
    video_deferred* d;

    if (vb == NULL)
        return;
    if (vb_class == VIDEO_VB_SUB) {
        sub_put(hVideo, vb);
        return;
    }
    if (vb_class < 0 || hVideo->vb_pooled + ((br_size_t)256 << vb_class) > VIDEO_VB_POOL_BYTES) {
        VIDEO_DeferRelease(hVideo, (IUnknown*)vb);
        return;
    }
    d = BrMemAllocate(sizeof(*d), BR_MEMORY_DRIVER);
    d->resource = (IDirect3DResource8*)vb;
    d->fence = IDirect3DDevice8_InsertFence(hVideo->dev);
    d->vb_class = vb_class;
    d->next = NULL;
    if (hVideo->vb_tail[vb_class] != NULL)
        hVideo->vb_tail[vb_class]->next = d;
    else
        hVideo->vb_head[vb_class] = d;
    hVideo->vb_tail[vb_class] = d;
    hVideo->vb_pooled += (br_size_t)256 << vb_class;
}

/*
 * A texture, ready to be written: a pooled one of the same size, levels and format the GPU is done with, else new.
 */
IDirect3DTexture8* VIDEO_TextureGet(HVIDEO hVideo, UINT width, UINT height, UINT levels, D3DFORMAT format) {
    IDirect3DTexture8* tex;
    video_deferred** link;

    for (link = &hVideo->tex_head; *link != NULL; link = &(*link)->next) {
        video_deferred* d = *link;
        if (d->width == width && d->height == height && d->levels == levels && d->format == format) {
            if (IDirect3DDevice8_IsFencePending(hVideo->dev, d->fence))
                break; /* the ones after it are newer */
            *link = d->next;
            hVideo->tex_pooled--;
            tex = (IDirect3DTexture8*)d->resource;
            BrMemFree(d);
            return tex;
        }
    }
    {
        HRESULT hr = IDirect3DDevice8_CreateTexture(hVideo->dev, width, height, levels, 0, format, 0, &tex);
        if (FAILED(hr))
            return NULL;
    }
    count_resource((IDirect3DResource8*)tex, 1);
    return tex;
}

/*
 * Releases a texture the GPU is not using (it has been idled) at once.
 */
void VIDEO_TextureRelease(HVIDEO hVideo, IDirect3DTexture8* tex) {
    (void)hVideo;
    count_resource((IDirect3DResource8*)tex, -1);
    IDirect3DResource8_Release((IDirect3DResource8*)tex);
}

/*
 * Gives a texture back: reused once the GPU is past what has been drawn so far; the oldest go when the pool is full.
 */
void VIDEO_TexturePut(HVIDEO hVideo, IDirect3DTexture8* tex) {
    video_deferred *d, **link;
    D3DSURFACE_DESC desc;

    if (tex == NULL)
        return;
    if (hVideo->tex_pooled >= VIDEO_TEX_POOL) {
        d = hVideo->tex_head;
        hVideo->tex_head = d->next;
        hVideo->tex_pooled--;
        VIDEO_DeferRelease(hVideo, (IUnknown*)d->resource);
        BrMemFree(d);
    }
    IDirect3DTexture8_GetLevelDesc(tex, 0, &desc);
    d = BrMemAllocate(sizeof(*d), BR_MEMORY_DRIVER);
    d->resource = (IDirect3DResource8*)tex;
    d->fence = IDirect3DDevice8_InsertFence(hVideo->dev);
    d->width = desc.Width;
    d->height = desc.Height;
    d->levels = IDirect3DTexture8_GetLevelCount(tex);
    d->format = desc.Format;
    d->next = NULL;
    for (link = &hVideo->tex_head; *link != NULL; link = &(*link)->next)
        ;
    *link = d;
    hVideo->tex_pooled++;
}

/*
 * The palette for the CLUT as it is now. Black is see-through (alpha 0) where colour keying is on, as glrend
 * keys out black texels.
 */
IDirect3DPalette8* VIDEO_Palette(HVIDEO hVideo, struct br_device_clut* clut) {
    IDirect3DPalette8* pal;
    D3DCOLOR* entries;
    int i;

    if (hVideo->palette_valid && hVideo->palette_revision == clut->revision)
        return hVideo->palettes[hVideo->palette_index];

    hVideo->palette_index = (hVideo->palette_index + 1) % VIDEO_PALETTES;
    pal = hVideo->palettes[hVideo->palette_index];
    if (pal == NULL) {
        if (FAILED(IDirect3DDevice8_CreatePalette(hVideo->dev, D3DPALETTE_256, &pal)))
            return NULL;
        hVideo->palettes[hVideo->palette_index] = pal;
    } else {
        IDirect3DResource8_BlockUntilNotBusy((IDirect3DResource8*)pal);
    }
    IDirect3DPalette8_Lock(pal, &entries, 0);
    for (i = 0; i < CLUT_SIZE; i++) {
        br_colour c = clut->entries[i] & 0x00FFFFFF;
        entries[i] = c == 0 ? 0 : (0xFF000000u | c);
    }
    IDirect3DPalette8_Unlock(pal);
    hVideo->palette_revision = clut->revision;
    hVideo->palette_valid = BR_TRUE;
    return pal;
}

void VIDEO_SetViewport(HVIDEO hVideo, int x, int y, int w, int h, float min_z, float max_z) {
    D3DVIEWPORT8 vp;

    vp.X = (DWORD)x;
    vp.Y = (DWORD)y;
    vp.Width = (DWORD)w;
    vp.Height = (DWORD)h;
    vp.MinZ = min_z;
    vp.MaxZ = max_z;
    IDirect3DDevice8_SetViewport(hVideo->dev, &vp);
}

/*
 * Parts of a linear texture laid over the game's picture (the 2D overlay): rects are in the texture's pixels,
 * which are the picture's. VIDEO_SCREEN_KEYED leaves out the texels equal to key: the NV2A compares the texel as
 * stored, so the key is in the texture's own format (0xF81F for magenta in 565). VIDEO_SCREEN_ALPHA_TEST leaves out
 * the texels whose alpha is 0, which is how the copied overlays carry the same key (and how a backend that ignores
 * the colour key still hides it).
 */
void VIDEO_DrawScreenTexture(HVIDEO hVideo, IDirect3DTexture8* tex, const RECT* rects, int count, int transparency,
    DWORD key) {
    IDirect3DDevice8* dev = hVideo->dev;
    screen_vertex q[4 * VIDEO_SCREEN_RECTS];
    float s = hVideo->pic_scale;
    float ox = (float)hVideo->pic_x - 0.5f;
    float oy = (float)hVideo->pic_y - 0.5f;
    int i, n;
    br_boolean colour_key = transparency == VIDEO_SCREEN_KEYED;

    if (count > VIDEO_SCREEN_RECTS)
        count = VIDEO_SCREEN_RECTS;
    if (count <= 0)
        return;
    if (colour_key && !hVideo->key_probed)
        probe_key_565(hVideo);
    if (colour_key && hVideo->key_565_argb) {
        /* the 565 key expanded as the texel is: 5 and 6 bits to 8 by repeating the top bits */
        DWORD r5 = (key >> 11) & 0x1F, g6 = (key >> 5) & 0x3F, b5 = key & 0x1F;
        key = 0xFF000000u | (((r5 << 3) | (r5 >> 2)) << 16) | (((g6 << 2) | (g6 >> 4)) << 8) | ((b5 << 3) | (b5 >> 2));
    }
    for (n = 0; n < count; n++) {
        const RECT* r = &rects[n];
        screen_vertex* v = &q[n * 4];
        float x0 = ox + r->left * s, x1 = ox + r->right * s;
        float y0 = oy + r->top * s, y1 = oy + r->bottom * s;

        v[0].x = x0;
        v[0].y = y0;
        v[0].u = (float)r->left;
        v[0].v = (float)r->top;
        v[1].x = x1;
        v[1].y = y0;
        v[1].u = (float)r->right;
        v[1].v = (float)r->top;
        v[2].x = x1;
        v[2].y = y1;
        v[2].u = (float)r->right;
        v[2].v = (float)r->bottom;
        v[3].x = x0;
        v[3].y = y1;
        v[3].u = (float)r->left;
        v[3].v = (float)r->bottom;
        for (i = 0; i < 4; i++) {
            v[i].z = 0.0f;
            v[i].rhw = 1.0f;
        }
    }

    VIDEO_SetViewport(hVideo, 0, 0, hVideo->bb_width, hVideo->bb_height, 0.0f, 1.0f);
    IDirect3DDevice8_SetVertexShader(dev, SCREEN_FVF);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHATESTENABLE, transparency == VIDEO_SCREEN_ALPHA_TEST);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHAFUNC, D3DCMP_GREATER);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHAREF, 0);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
    IDirect3DDevice8_SetTexture(dev, 0, (IDirect3DBaseTexture8*)tex);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_MAGFILTER, D3DTEXF_POINT);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_MINFILTER, D3DTEXF_POINT);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_MIPFILTER, D3DTEXF_NONE);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORKEYOP,
        colour_key ? D3DTCOLORKEYOP_KILL : D3DTCOLORKEYOP_DISABLE);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORKEYCOLOR, key);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    IDirect3DDevice8_SetTextureStageState(dev, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    IDirect3DDevice8_DrawPrimitiveUP(dev, D3DPT_QUADLIST, count, q, sizeof(q[0]));
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_COLORKEYOP, D3DTCOLORKEYOP_DISABLE);
    IDirect3DDevice8_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    IDirect3DDevice8_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice8_SetTexture(dev, 0, NULL);
    StoredGLInvalidate();
}

br_error VIDEOI_BrPixelmapGetTypeDetails(br_uint_8 pmType, D3DFORMAT* format, br_int_32* elemBytes,
    br_boolean* blended) {
    br_boolean b = BR_FALSE;

    switch (pmType) {
    case BR_PMT_INDEX_8:
        *format = D3DFMT_P8;
        *elemBytes = 1;
        break;
    case BR_PMT_RGB_565:
        *format = D3DFMT_R5G6B5;
        *elemBytes = 2;
        break;
    case BR_PMT_DEPTH_16:
        *format = D3DFMT_LIN_D16;
        *elemBytes = 2;
        break;
    default:
        return BRE_FAIL;
    }
    if (blended != NULL)
        *blended = b;
    return BRE_OK;
}

/*
 * BRender's projection takes the near plane to z/w = +1 and the far one to -1; D3D wants 0 and 1:
 * z' = (w - z) / 2.
 */
br_matrix4* VIDEOI_BrToD3DProjection(br_matrix4* m) {
    int i;
    for (i = 0; i < 4; i++)
        m->m[i][2] = (m->m[i][3] - m->m[i][2]) * 0.5f;
    return m;
}

/*
 * Geometry shared with the game: the track models' positions and map coordinates, which the game keeps reading
 * (collisions, picking, shadows) and the GPU draws from, as one copy in place of two (gstored.c
 * XboxD3D_GeometryStoredShare). It is CPU cached memory, as the game reads it all the time and write-combined memory
 * is slow to read: it is written once, at the track's load, and the CPU's caches written back to memory before the
 * GPU reads it (VIDEO_ShareDone); nothing writes it after. It goes with the track (VIDEO_ShareFree).
 */
#define SHARE_CHUNK_BYTES (512 * 1024)
#define SHARE_ALIGN 64

typedef struct share_chunk {
    struct share_chunk* next;
    br_uint_8* base;
    br_uint_32 used, size;
} share_chunk;

static share_chunk* sShareChunks;
static br_size_t sShareBytes;
static int sShareLive;
static DWORD sShareShader;

void* VIDEO_ShareAlloc(br_size_t bytes) {
    br_uint_32 len = (br_uint_32)((bytes + SHARE_ALIGN - 1) & ~(br_size_t)(SHARE_ALIGN - 1));
    share_chunk* c;
    void* p;

    for (c = sShareChunks; c != NULL; c = c->next) {
        if (c->size - c->used >= len)
            break;
    }
    if (c == NULL) {
        br_uint_32 size = len > SHARE_CHUNK_BYTES ? (len + 4095) & ~4095u : SHARE_CHUNK_BYTES;
        br_uint_8* base = XPhysicalAlloc(size, MAXULONG_PTR, 0, PAGE_READWRITE);
        if (base == NULL)
            return NULL;
        c = BrMemAllocate(sizeof(*c), BR_MEMORY_DRIVER);
        c->base = base;
        c->used = 0;
        c->size = size;
        c->next = sShareChunks;
        sShareChunks = c;
    }
    p = c->base + c->used;
    c->used += len;
    sShareBytes += len;
    return p;
}

/* a vertex buffer header for shared geometry at p (the header is the caller's) */
void VIDEO_ShareHeader(IDirect3DVertexBuffer8* hdr, void* p) {
    XGSetVertexBufferHeader(0, 0, 0, D3DPOOL_DEFAULT, hdr, 0);
    D3DResource_Register((D3DResource*)hdr, p);
    sShareLive++;
}

/* the headers of a model going: the device made to let go of them if a stream still has them */
void VIDEO_ShareHeadersGone(HVIDEO hVideo, IDirect3DVertexBuffer8* pos, IDirect3DVertexBuffer8* uv) {
    if ((pos->Common & D3DCOMMON_INTREFCOUNT_MASK) != 0 || (uv->Common & D3DCOMMON_INTREFCOUNT_MASK) != 0) {
        IDirect3DDevice8_SetStreamSource(hVideo->dev, 0, NULL, 0);
        IDirect3DDevice8_SetStreamSource(hVideo->dev, 1, NULL, 0);
    }
    StoredGLForgetVertexBuffer(pos);
    sShareLive--;
}

/* the fixed function reading positions from stream 0 and map coordinates from stream 1; the colour is the one set
   with SetVertexDataColor (a persistent attribute) */
DWORD VIDEO_ShareShader(HVIDEO hVideo) {
    static const DWORD decl[] = {
        D3DVSD_STREAM(0),
        D3DVSD_REG(D3DVSDE_POSITION, D3DVSDT_FLOAT3),
        D3DVSD_STREAM(1),
        D3DVSD_REG(D3DVSDE_TEXCOORD0, D3DVSDT_FLOAT2),
        D3DVSD_END(),
    };

    if (sShareShader == 0 && FAILED(IDirect3DDevice8_CreateVertexShader(hVideo->dev, decl, NULL, &sShareShader, 0)))
        sShareShader = 0;
    return sShareShader;
}

/* all of a track's written: the CPU's caches to memory for the GPU, and the GPU's vertex cache dropped (the memory
   may have been another track's) */
void VIDEO_ShareDone(HVIDEO hVideo) {
    BYTE* p;

    int i;

    if (sShareChunks == NULL)
        return;
    /* the vertex buffers the shared models had, pooled: let go (the pool is for models made in the race) */
    for (i = 0; i < VIDEO_VB_CLASSES; i++) {
        while (hVideo->vb_head[i] != NULL) {
            video_deferred* d = hVideo->vb_head[i];
            hVideo->vb_head[i] = d->next;
            VIDEO_DeferRelease(hVideo, (IUnknown*)d->resource);
            BrMemFree(d);
        }
        hVideo->vb_tail[i] = NULL;
    }
    hVideo->vb_pooled = 0;
    __asm wbinvd
    if (sCacheDropVB == NULL)
        IDirect3DDevice8_CreateVertexBuffer(hVideo->dev, 64, 0, 0, D3DPOOL_DEFAULT, &sCacheDropVB);
    if (sCacheDropVB != NULL) {
        IDirect3DVertexBuffer8_Lock(sCacheDropVB, 0, 0, &p, D3DLOCK_NOOVERWRITE);
        IDirect3DVertexBuffer8_Unlock(sCacheDropVB);
    }
    BrLogPrintf("XBOXD3D: %lu KB of geometry shared with the game\n", (unsigned long)(sShareBytes / 1024));
}

/* the track gone: its shared geometry, once the GPU is done with it (kept if a model drawn from it is still about) */
void VIDEO_ShareFree(HVIDEO hVideo) {
    if (sShareChunks == NULL)
        return;
    if (sShareLive != 0) {
        BrLogPrintf("XBOXD3D: %d models still drawn from shared geometry, kept\n", sShareLive);
        return;
    }
    IDirect3DDevice8_BlockUntilIdle(hVideo->dev);
    while (sShareChunks != NULL) {
        share_chunk* c = sShareChunks;
        sShareChunks = c->next;
        XPhysicalFree(c->base);
        BrMemFree(c);
    }
    sShareBytes = 0;
}
