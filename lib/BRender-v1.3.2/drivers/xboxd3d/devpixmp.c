/*
 * Device pixelmap methods: the back buffer and its depth buffer.
 *
 * The back buffer is the D3D device's own (the 3D is drawn straight onto it); what the game draws in 2D goes into
 * memory and is laid over the 3D at each flush, as glrend does.
 */
#include "brassert.h"
#include "drv.h"
#include "pm_ip.h"
#include <string.h>

/*
 * Default dispatch table for device (defined at end of file)
 */
static const struct br_device_pixelmap_dispatch devicePixelmapDispatch;

#define OVERLAY_KEY_565 0xF81F /* magenta: the 2D overlay's see-through colour */

/*
 * Device pixelmap info. template
 */
#define F(f) offsetof(struct br_device_pixelmap, f)
static struct br_tv_template_entry devicePixelmapTemplateEntries[] = {
    { BRT(WIDTH_I32), F(pm_width), BRTV_QUERY | BRTV_ALL, BRTV_CONV_I32_U16, 0 },
    { BRT(HEIGHT_I32), F(pm_height), BRTV_QUERY | BRTV_ALL, BRTV_CONV_I32_U16, 0 },
    { BRT(PIXEL_TYPE_U8), F(pm_type), BRTV_QUERY | BRTV_ALL, BRTV_CONV_I32_U8, 0 },
    { BRT(OUTPUT_FACILITY_O), F(output_facility), BRTV_QUERY | BRTV_ALL, BRTV_CONV_COPY, 0 },
    { BRT(FACILITY_O), F(output_facility), BRTV_QUERY, BRTV_CONV_COPY, 0 },
    { BRT(IDENTIFIER_CSTR), F(pm_identifier), BRTV_QUERY | BRTV_ALL, BRTV_CONV_COPY, 0 },
    { BRT(MSAA_SAMPLES_I32), F(msaa_samples), BRTV_QUERY | BRTV_ALL, BRTV_CONV_COPY, 0 },
};
#undef F

static void fill_key(br_uint_16* px, br_size_t count) {
    br_uint_32* p32 = (br_uint_32*)px;
    br_size_t i;

    for (i = 0; i < count / 2; i++)
        p32[i] = (OVERLAY_KEY_565 << 16) | OVERLAY_KEY_565;
    if (count & 1)
        px[count - 1] = OVERLAY_KEY_565;
}

#define OVERLAY_KEY_PAIR (((br_uint_32)OVERLAY_KEY_565 << 16) | OVERLAY_KEY_565)
#define OVERLAY_BAND 16 /* rows the overlay is looked at in */

/*
 * A 565 pixel of the game's 2D as an A1R5G5B5 texel for the GPU: red and blue kept to 5 bits, green to its top 5
 * (as 565's green is 6), and the top bit made alpha. The key gets alpha 0, which the copy path's alpha test leaves
 * out: the NV2A's colour key is not honoured by every backend (hakuX's HLE GPU ignores it), while the alpha test
 * is.
 */
static br_uint_16 overlay_texel(br_uint_16 c) {
    if (c == OVERLAY_KEY_565)
        return 0;
    return (br_uint_16)(0x8000u | ((c >> 1) & 0x7FE0u) | (c & 0x1Fu));
}

/*
 * Where rows y0..y1 of the overlay hold anything but the key, in pairs of pixels [*lo, *hi) of pairs x0..x1;
 * *lo >= *hi when nothing. The game writes the overlay's memory directly, so this is how its 2D is found.
 */
static void scan_overlay(const br_uint_16* px, br_int_32 stride, int x0, int x1, int y0, int y1, int* lo, int* hi) {
    int l = x1, h = x0, y, i;

    for (y = y0; y < y1; y++) {
        const br_uint_32* row = (const br_uint_32*)(px + y * stride);
        int found = -1, start;

        for (i = x0; i < l; i++) {
            if (row[i] != OVERLAY_KEY_PAIR) {
                found = i;
                break;
            }
        }
        if (found >= 0)
            l = found;
        /* without a find, x0..l was all key */
        start = found >= 0 ? found : l;
        for (i = x1 - 1; i >= start && i >= h; i--) {
            if (row[i] != OVERLAY_KEY_PAIR) {
                h = i + 1;
                break;
            }
        }
    }
    *lo = l;
    *hi = h;
}

/*
 * The direct overlay. The game keeps the address of the 2D's memory (sub-pixelmaps copy it), so it stays put: a window
 * of our own pages whose page table entries are pointed at the pages of the overlay being drawn into, and moved on to
 * the next one at a flush. The x86 page tables map themselves at 0xC0000000 (the PDEs at 0xC0300000), and the title
 * runs in ring 0.
 */
#define XBOX_PTE(va) ((volatile unsigned long*)(0xC0000000u + (((unsigned long)(va) >> 12) << 2)))
#define XBOX_PDE(va) ((volatile unsigned long*)(0xC0300000u + (((unsigned long)(va) >> 22) << 2)))
#define PTE_PRESENT 0x001u
#define PTE_RW 0x002u
#define PTE_LARGE 0x080u
#define PTE_GLOBAL 0x100u
#define PAGE_BYTES 4096

static int page_mapped(const void* va) {
    unsigned long pde = *XBOX_PDE(va);
    return (pde & PTE_PRESENT) && !(pde & PTE_LARGE) && (*XBOX_PTE(va) & PTE_PRESENT);
}

/*
 * A 4 KB page table entry for va's page as it is mapped now, 0 if it isn't. D3D's textures are written through the
 * GPU's aperture at 0xF0000000, which is mapped with 4 MB pages: for those, the same physical page and attributes
 * (the PAT bit is bit 12 in a 4 MB entry, bit 7 in a 4 KB one).
 */
static unsigned long page_entry(const void* va) {
    unsigned long pde = *XBOX_PDE(va);

    if (!(pde & PTE_PRESENT))
        return 0;
    if (pde & PTE_LARGE) {
        unsigned long e = (pde & 0xFFC00000u) | ((unsigned long)va & 0x003FF000u) | (pde & 0x7Fu);
        if (pde & 0x1000u)
            e |= 0x80u;
        return e;
    }
    return (*XBOX_PTE(va) & PTE_PRESENT) ? *XBOX_PTE(va) : 0;
}

static void invalidate_page(void* va) {
    __asm {
        mov eax, va
        invlpg [eax]
    }
}

/* the window onto overlay k: the CPU's writes still on their way out go first */
static void map_overlay(br_device_pixelmap* root, int k) {
    br_uint_8* win = root->asBack.lockedPixels;
    const unsigned long* src = root->asBack.overlay_ptes + k * root->asBack.pages;
    int i;

    __asm sfence
    for (i = 0; i < root->asBack.pages; i++) {
        *XBOX_PTE(win + i * PAGE_BYTES) = src[i] & ~PTE_GLOBAL;
        invalidate_page(win + i * PAGE_BYTES);
    }
}

/* the GPU fills an overlay with the key, after what came before it in the push buffer (drawing it) */
static void clear_overlay(HVIDEO hVideo, IDirect3DTexture8* tex) {
    IDirect3DDevice8* dev = hVideo->dev;
    IDirect3DSurface8 *surf = NULL, *rt = NULL, *z = NULL;

    IDirect3DTexture8_GetSurfaceLevel(tex, 0, &surf);
    IDirect3DDevice8_GetRenderTarget(dev, &rt);
    IDirect3DDevice8_GetDepthStencilSurface(dev, &z);
    IDirect3DDevice8_SetRenderTarget(dev, surf, NULL);
    IDirect3DDevice8_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xFFFF00FF, 1.0f, 0);
    IDirect3DDevice8_SetRenderTarget(dev, rt, z);
    if (surf != NULL)
        IDirect3DSurface8_Release(surf);
    if (rt != NULL)
        IDirect3DSurface8_Release(rt);
    if (z != NULL)
        IDirect3DSurface8_Release(z);
}

static void undo_direct(br_device_pixelmap* root) {
    br_uint_8* win = root->asBack.lockedPixels;
    int i;

    if (!root->asBack.direct)
        return;
    __asm sfence
    for (i = 0; i < root->asBack.pages; i++) {
        *XBOX_PTE(win + i * PAGE_BYTES) = root->asBack.window_ptes[i];
        invalidate_page(win + i * PAGE_BYTES);
    }
    root->asBack.direct = 0;
}

static int setup_direct(br_device_pixelmap* root) {
    HVIDEO hVideo = &root->screen->asFront.video;
    int w = root->asBack.alloc_width, h = root->asBack.alloc_height;
    int pages = (int)(((br_size_t)root->pm_row_bytes * h + PAGE_BYTES - 1) / PAGE_BYTES);
    br_uint_8* win;
    unsigned long* ptes;
    int i, k;

    /* The page-table window is the part that doesn't port: it depends on the guest's ring-0 x86 page tables still
       being the CPU's. On the emulator that is not a given, and a guest store through a window PTE that the core
       doesn't expect faults in translated code (SIGSEGV_ACCERR in FEXMemJIT). Copy the 2D instead unless the INI
       asks for the window (Developers/DirectOverlay = 1). */
    if (!xbx_direct_overlay()) {
        static int logged;
        if (!logged) {
            BrLogPrintf("XBOXD3D: 2D copied (DirectOverlay is off)\n");
            logged = 1;
        }
        return 0;
    }
    /* The overlays are laid over the 3D with the 565 key left out. If this backend does not compare it (hakuX's
       HLE GPU), the key would be drawn: copy the 2D instead, as the copy path leaves it out with an alpha test. */
    if (!VIDEO_ColourKey565(hVideo))
        return 0;

    if (root->pm_row_bytes != w * 2 || (root->pm_row_bytes & 63) != 0)
        return 0;
    /* Only reserved: the window always shows an overlay, so pages of its own would lie idle (1.8 MB at 720p). Its
       first page in each 4 MB the window touches is committed, which makes the page tables there; the other entries
       are written into those tables directly, and put back as they were by undo_direct. */
    win = VirtualAlloc(NULL, (SIZE_T)pages * PAGE_BYTES, MEM_RESERVE, PAGE_READWRITE);
    if (win == NULL)
        return 0;
    for (i = 0; i < pages; i++) {
        br_uint_8* p = win + i * PAGE_BYTES;
        if ((i == 0 || ((unsigned long)p & 0x3FFFFFu) == 0)
            && VirtualAlloc(p, PAGE_BYTES, MEM_COMMIT, PAGE_READWRITE) == NULL) {
            VirtualFree(win, 0, MEM_RELEASE);
            return 0;
        }
    }
    ptes = BrResAllocate(root, sizeof(unsigned long) * pages * (1 + VIDEO_OVERLAYS), BR_MEMORY_DRIVER);
    for (i = 0; i < pages; i++) {
        br_uint_8* p = win + i * PAGE_BYTES;
        int committed = i == 0 || ((unsigned long)p & 0x3FFFFFu) == 0;
        unsigned long pte;
        if (committed)
            *p = 0;
        pte = *XBOX_PTE(p);
        if (!(*XBOX_PDE(p) & PTE_PRESENT) || (*XBOX_PDE(p) & PTE_LARGE)
            || (committed && (!page_mapped(p)
                || (pte & (PTE_PRESENT | PTE_RW)) != (PTE_PRESENT | PTE_RW)
                || (pte & ~0xFFFu) != (MmGetPhysicalAddress(p) & ~0xFFFu)))
            || (!committed && (pte & PTE_PRESENT))) {
            BrLogPrintf("XBOXD3D: 2D window page %d not as expected, 2D copied\n", i);
            VirtualFree(win, 0, MEM_RELEASE);
            BrResFree(ptes);
            return 0;
        }
        ptes[i] = pte;
    }
    for (k = 0; k < VIDEO_OVERLAYS; k++) {
        IDirect3DTexture8* tex = root->asBack.overlays[k];
        D3DLOCKED_RECT lr = { 0 };
        int ok = 1;

        if (tex == NULL) {
            if (FAILED(IDirect3DDevice8_CreateTexture(hVideo->dev, w, h, 1, 0, D3DFMT_LIN_R5G6B5, 0, &tex)))
                ok = 0;
            else
                root->asBack.overlays[k] = tex;
        }
        if (ok) {
            if (FAILED(IDirect3DTexture8_LockRect(tex, 0, &lr, NULL, 0)))
                ok = 0;
            if (ok)
                ok = lr.Pitch == root->pm_row_bytes && ((unsigned long)lr.pBits & (PAGE_BYTES - 1)) == 0;
            for (i = 0; ok && i < pages; i++) {
                unsigned long e = page_entry((br_uint_8*)lr.pBits + i * PAGE_BYTES);
                /* A page the window maps has to be writable: a read-only entry is the permission fault that took
                   the translated store down. If any is, use the copy path. */
                ok = (e & (PTE_PRESENT | PTE_RW)) == (PTE_PRESENT | PTE_RW);
                ptes[pages * (1 + k) + i] = e;
            }
            IDirect3DTexture8_UnlockRect(tex, 0);
        }
        if (!ok) {
            unsigned long pde = lr.pBits != NULL ? *XBOX_PDE(lr.pBits) : 0;
            unsigned long pte = lr.pBits != NULL ? page_entry(lr.pBits) : 0;
            BrLogPrintf("XBOXD3D: overlay %d not mappable (pitch %d at %p, pde %08lx pte %08lx), 2D copied\n", k,
                (int)lr.Pitch, lr.pBits, pde, pte);
            VirtualFree(win, 0, MEM_RELEASE);
            BrResFree(ptes);
            return 0;
        }
        clear_overlay(hVideo, tex);
        root->asBack.fences[k] = IDirect3DDevice8_InsertFence(hVideo->dev);
    }
    root->asBack.window_ptes = ptes;
    root->asBack.overlay_ptes = ptes + pages;
    root->asBack.pages = pages;
    root->asBack.lockedPixels = win;
    root->asBack.overlay_index = 0;
    root->asBack.direct = 1;
    IDirect3DDevice8_BlockOnFence(hVideo->dev, root->asBack.fences[0]);
    map_overlay(root, 0);
    BrLogPrintf("XBOXD3D: 2D drawn straight into the overlays (%d pages, window %p, first entry %08lx)\n", pages,
        win, root->asBack.overlay_ptes[0]);
    return 1;
}

/*
 * The memory the game's 2D goes into (the whole back buffer, not this sub-pixelmap's part).
 */
static br_uint_16* overlay_pixels(br_device_pixelmap* self) {
    br_device_pixelmap* root = self->root;
    if (root->asBack.lockedPixels == NULL && !setup_direct(root)) {
        br_size_t n = (br_size_t)root->pm_row_bytes / 2 * root->asBack.alloc_height;
        root->asBack.lockedPixels = BrMemAllocate(n * 2, BR_MEMORY_PIXELS);
        fill_key(root->asBack.lockedPixels, n);
    }
    return root->asBack.lockedPixels;
}

/*
 * Lays the direct overlay's 2D over the 3D, has the GPU clear it after, and moves the window on to the next one
 * (waiting for the GPU only if it is still on that one, VIDEO_OVERLAYS flushes back).
 */
static void flush_direct(br_device_pixelmap* root) {
    HVIDEO hVideo = &root->screen->asFront.video;
    int k = root->asBack.overlay_index;
    RECT r;

    r.left = 0;
    r.top = 0;
    r.right = root->pm_width;
    r.bottom = root->pm_height;
    VIDEO_DrawScreenTexture(hVideo, root->asBack.overlays[k], &r, 1, VIDEO_SCREEN_KEYED, OVERLAY_KEY_565);
    clear_overlay(hVideo, root->asBack.overlays[k]);
    root->asBack.fences[k] = IDirect3DDevice8_InsertFence(hVideo->dev);
    k = (k + 1) % VIDEO_OVERLAYS;
    if (IDirect3DDevice8_IsFencePending(hVideo->dev, root->asBack.fences[k]))
        IDirect3DDevice8_BlockOnFence(hVideo->dev, root->asBack.fences[k]);
    root->asBack.overlay_index = k;
    map_overlay(root, k);
    /* while the game holds the memory it may draw more without saying */
    root->asBack.possiblyDirty = root->asBack.lock_count > 0;
}

static void delete_resources(br_device_pixelmap* self) {
    HVIDEO hVideo = &self->screen->asFront.video;
    int i;

    if (self->use_type == BRT_OFFSCREEN) {
        undo_direct(self);
        for (i = 0; i < VIDEO_OVERLAYS; i++) {
            VIDEO_DeferRelease(hVideo, (IUnknown*)self->asBack.overlays[i]);
            self->asBack.overlays[i] = NULL;
        }
    }
}

void BR_CMETHOD_DECL(br_device_pixelmap_gl, free)(br_object* _self) {
    br_device_pixelmap* self = (br_device_pixelmap*)_self;

    if (self->sub_pixelmap) {
        return;
    }
    /* as glrend: the game keeps its back buffer for good */
}

const char* BR_CMETHOD_DECL(br_device_pixelmap_gl, identifier)(br_object* self) {
    return ((br_device_pixelmap*)self)->pm_identifier;
}

br_token BR_CMETHOD_DECL(br_device_pixelmap_gl, type)(br_object* self) {
    (void)self;
    return BRT_DEVICE_PIXELMAP;
}

br_boolean BR_CMETHOD_DECL(br_device_pixelmap_gl, isType)(br_object* self, br_token t) {
    (void)self;
    return (t == BRT_DEVICE_PIXELMAP) || (t == BRT_OBJECT);
}

br_device* BR_CMETHOD_DECL(br_device_pixelmap_gl, device)(br_object* self) {
    (void)self;
    return ((br_device_pixelmap*)self)->device;
}

br_size_t BR_CMETHOD_DECL(br_device_pixelmap_gl, space)(br_object* self) {
    (void)self;
    return sizeof(br_device_pixelmap);
}

struct br_tv_template* BR_CMETHOD_DECL(br_device_pixelmap_gl, templateQuery)(br_object* _self) {
    br_device_pixelmap* self = (br_device_pixelmap*)_self;

    if (self->device->templates.devicePixelmapTemplate == NULL)
        self->device->templates.devicePixelmapTemplate = BrTVTemplateAllocate(self->device, devicePixelmapTemplateEntries,
            BR_ASIZE(devicePixelmapTemplateEntries));

    return self->device->templates.devicePixelmapTemplate;
}

br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, resize)(br_device_pixelmap* self, br_int_32 width, br_int_32 height) {
    self->pm_width = width;
    self->pm_height = height;
    return BRE_OK;
}

/*
 * Structure used to unpack the 'match' tokens/values
 */
struct pixelmapMatchTokens {
    br_int_32 width;
    br_int_32 height;
    br_int_32 pixel_bits;
    br_uint_8 type;
    br_token use_type;
    br_int_32 msaa_samples;
};

#define F(f) offsetof(struct pixelmapMatchTokens, f)
static struct br_tv_template_entry pixelmapMatchTemplateEntries[] = {
    { BRT_WIDTH_I32, NULL, F(width), BRTV_SET, BRTV_CONV_COPY },
    { BRT_HEIGHT_I32, NULL, F(height), BRTV_SET, BRTV_CONV_COPY },
    { BRT_PIXEL_BITS_I32, NULL, F(pixel_bits), BRTV_SET, BRTV_CONV_COPY },
    { BRT_PIXEL_TYPE_U8, NULL, F(type), BRTV_SET, BRTV_CONV_COPY },
    { BRT_USE_T, NULL, F(use_type), BRTV_SET, BRTV_CONV_COPY },
    { BRT_MSAA_SAMPLES_I32, NULL, F(msaa_samples), BRTV_SET, BRTV_CONV_COPY },
};
#undef F

br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, match)(br_device_pixelmap* self, br_device_pixelmap** newpm, br_token_value* tv) {
    br_int_32 count;
    br_error err;
    br_device_pixelmap* pm;
    const char* typestring;
    D3DFORMAT format;
    br_int_32 elem_bytes;
    struct pixelmapMatchTokens mt = {
        .width = self->pm_width,
        .height = self->pm_height,
        .pixel_bits = -1,
        .type = BR_PMT_MAX,
        .use_type = BRT_NONE,
        .msaa_samples = 0,
    };
    char tmp[80];

    if (self->device->templates.pixelmapMatchTemplate == NULL) {
        self->device->templates.pixelmapMatchTemplate = BrTVTemplateAllocate(self->device, pixelmapMatchTemplateEntries,
            BR_ASIZE(pixelmapMatchTemplateEntries));
    }

    err = BrTokenValueSetMany(&mt, &count, NULL, tv, self->device->templates.pixelmapMatchTemplate);
    if (err != BRE_OK)
        return err;

    if (mt.use_type == BRT_NO_RENDER)
        mt.use_type = BRT_OFFSCREEN;

    switch (mt.use_type) {
    case BRT_OFFSCREEN:
        typestring = "Backbuffer";
        /* the overlay is 565 whatever the screen says */
        if (mt.type == BR_PMT_MAX)
            mt.type = self->pm_type;
        if (mt.type != BR_PMT_RGB_565)
            return BRE_UNSUPPORTED;
        break;
    case BRT_DEPTH:
        typestring = "Depth";
        /*
         * Depth buffers must be matched with the backbuffer.
         */
        if (self->use_type != BRT_OFFSCREEN)
            return BRE_UNSUPPORTED;

        /*
         * Can't have >1 depth buffer.
         */
        if (self->asBack.depthbuffer != NULL)
            return BRE_FAIL;

        /*
         * Not supporting non-16bpp depth buffers.
         */
        if (mt.pixel_bits != 16)
            return BRE_UNSUPPORTED;

        mt.type = BR_PMT_DEPTH_16;
        break;
    default:
        return BRE_UNSUPPORTED;
    }

    /*
     * Only allow backbuffers to be instantiated from the frontbuffer.
     */
    if (self->use_type == BRT_NONE && mt.use_type != BRT_OFFSCREEN)
        return BRE_UNSUPPORTED;

    err = VIDEOI_BrPixelmapGetTypeDetails(mt.type, &format, &elem_bytes, NULL);
    if (err != BRE_OK)
        return err;

    pm = BrResAllocate(self->device, sizeof(br_device_pixelmap), BR_MEMORY_OBJECT);
    memset(pm, 0, sizeof(br_device_pixelmap));

    pm->dispatch = &devicePixelmapDispatch;
    BrSprintfN(tmp, sizeof(tmp) - 1, "Xbox:%s:%dx%d", typestring, mt.width, mt.height);
    pm->pm_identifier = BrResStrDup(self, tmp);
    pm->device = self->device;
    pm->output_facility = self->output_facility;
    pm->use_type = mt.use_type;
    pm->msaa_samples = 0;
    pm->screen = self->screen;
    ++self->screen->asFront.num_refs;

    pm->pm_type = mt.type;
    pm->pm_width = mt.width;
    pm->pm_height = mt.height;
    pm->pm_row_bytes = elem_bytes * mt.width;
    pm->pm_flags = BR_PMF_NO_ACCESS;
    pm->pm_origin_x = 0;
    pm->pm_origin_y = 0;
    pm->pm_base_x = 0;
    pm->pm_base_y = 0;
    pm->sub_pixelmap = 0;
    pm->parent_height = mt.height;
    pm->root = pm;
    pm->asBack.alloc_width = mt.width;
    pm->asBack.alloc_height = mt.height;

    if (mt.use_type == BRT_DEPTH) {
        self->asBack.depthbuffer = pm;
        pm->asDepth.backbuffer = self;
    }

    /*
     * Copy origin over.
     */
    pm->pm_origin_x = self->pm_origin_x;
    pm->pm_origin_y = self->pm_origin_y;

    *newpm = pm;
    ObjectContainerAddFront(self->output_facility, (br_object*)pm);
    return BRE_OK;
}

br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, rectangleStretchCopy)(br_device_pixelmap* self, br_rectangle* d,
    br_device_pixelmap* src, br_rectangle* s) {
    return BRE_FAIL;
}

br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, rectangleCopy)(br_device_pixelmap* self, br_point* p,
    br_device_pixelmap* src, br_rectangle* sr) {
    return BRE_FAIL;
}

/*
 * A rectangle of this pixelmap in the device back buffer's pixels (scaled and placed on it).
 */
static void rect_to_screen(br_device_pixelmap* self, const br_rectangle* r, D3DRECT* out) {
    HVIDEO hVideo = &self->screen->asFront.video;
    float s = hVideo->pic_scale;
    int x0 = self->pm_base_x + r->x;
    int y0 = self->pm_base_y + r->y;

    out->x1 = hVideo->pic_x + (LONG)(x0 * s);
    out->x2 = hVideo->pic_x + (LONG)((x0 + r->w) * s);
    out->y1 = hVideo->pic_y + (LONG)(y0 * s);
    out->y2 = hVideo->pic_y + (LONG)((y0 + r->h) * s);
}

br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, rectangleFill)(br_device_pixelmap* self, br_rectangle* rect, br_uint_32 colour) {
    HVIDEO hVideo = &self->screen->asFront.video;
    br_rectangle rr;
    D3DRECT dr;

    if (PixelmapRectangleClip(&rr, rect, (br_pixelmap*)self) == BR_CLIP_REJECT)
        return BRE_OK;

    if (self->use_type == BRT_DEPTH) {
        /*
         * The game clears its depth buffer before each view it draws, at 0,0 the size of the view, wherever the view
         * is: a clear of all of it (the NV2A's fast one), which covers the view wherever it is.
         */
        IDirect3DDevice8_Clear(hVideo->dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
        return BRE_OK;
    }

    if (self->use_type != BRT_OFFSCREEN)
        return BRE_UNSUPPORTED;

    if (self->pm_pixels != NULL) {
        /* locked: the game is drawing 2D */
        br_uint_16* px = self->pm_pixels;
        br_int_32 stride = self->pm_row_bytes / 2;
        int x, y, lo, hi;

        if (self->pm_type != BR_PMT_RGB_565)
            return BRE_UNSUPPORTED;
        if (self->root->asBack.direct && rr.w * rr.h >= 64 * 64) {
            /*
             * The fill covers the 2D drawn so far and the 3D under it: lay that 2D over now and start an overlay with
             * nothing in it, so the fill is a clear of the device's picture (the overlay's memory can't be read back
             * fast to look).
             */
            br_uint_32 c = colour & 0xFFFF;
            D3DCOLOR argb = 0xFF000000u | ((((c >> 11) & 31) * 255 / 31) << 16)
                | ((((c >> 5) & 63) * 255 / 63) << 8) | ((c & 31) * 255 / 31);
            if (self->root->asBack.possiblyDirty)
                flush_direct(self->root);
            /* the new overlay has nothing in it yet (a flush straight after, as the sky's, has nothing to lay) */
            self->root->asBack.possiblyDirty = 0;
            rect_to_screen(self, &rr, &dr);
            IDirect3DDevice8_Clear(hVideo->dev, 1, &dr, D3DCLEAR_TARGET, argb, 1.0f, 0);
            return BRE_OK;
        }
        if (!self->root->asBack.direct && (stride & 1) == 0 && rr.w * rr.h >= 64 * 64) {
            /*
             * Nothing of the 2D under it yet (the sky behind the 3D, a cleared panel): the fill covers what has been
             * drawn so far, so it is a clear of the device's picture, with no pixels to fill and lay over.
             */
            int ax = self->pm_base_x + rr.x, ay = self->pm_base_y + rr.y;
            scan_overlay(px, stride, ax / 2, (ax + rr.w + 1) / 2, ay, ay + rr.h, &lo, &hi);
            if (lo >= hi) {
                br_uint_32 c = colour & 0xFFFF;
                D3DCOLOR argb = 0xFF000000u | ((((c >> 11) & 31) * 255 / 31) << 16)
                    | ((((c >> 5) & 63) * 255 / 63) << 8) | ((c & 31) * 255 / 31);
                rect_to_screen(self, &rr, &dr);
                IDirect3DDevice8_Clear(hVideo->dev, 1, &dr, D3DCLEAR_TARGET, argb, 1.0f, 0);
                return BRE_OK;
            }
        }
        for (y = rr.y; y < rr.y + rr.h; y++) {
            br_uint_16* row = px + (self->pm_base_y + y) * stride + self->pm_base_x;
            for (x = rr.x; x < rr.x + rr.w; x++)
                row[x] = (br_uint_16)colour;
        }
        self->root->asBack.possiblyDirty = 1;
    } else {
        /* a clear of the 3D picture underneath */
        br_uint_32 c = colour & 0xFFFF;
        D3DCOLOR argb = 0xFF000000u | ((((c >> 11) & 31) * 255 / 31) << 16) | ((((c >> 5) & 63) * 255 / 63) << 8)
            | ((c & 31) * 255 / 31);
        rect_to_screen(self, &rr, &dr);
        IDirect3DDevice8_Clear(hVideo->dev, 1, &dr, D3DCLEAR_TARGET, argb, 1.0f, 0);
    }
    return BRE_OK;
}

br_error BR_CMETHOD(br_device_pixelmap_gl, rectangleStretchCopyTo)(br_device_pixelmap* self, br_rectangle* dr,
    br_device_pixelmap* _src, br_rectangle* sr) {
    return BRE_FAIL;
}

/*
 * Pixelmap->Device, addressable same-size copy: into the 2D overlay.
 */
br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, rectangleCopyTo)(br_device_pixelmap* self, br_point* p,
    br_device_pixelmap* src, br_rectangle* sr) {
    br_rectangle ar;
    br_point ap;
    br_uint_16* dst;
    br_int_32 stride;
    int x, y;

    if (self->use_type != BRT_OFFSCREEN)
        return BRE_FAIL;
    if (PixelmapRectangleClipTwo(&ar, &ap, sr, p, (br_pixelmap*)self, (br_pixelmap*)src) == BR_CLIP_REJECT)
        return BRE_OK;

    dst = overlay_pixels(self);
    stride = self->pm_row_bytes / 2;

    switch (src->pm_type) {
    case BR_PMT_RGB_565:
        for (y = 0; y < ar.h; y++) {
            const br_uint_16* s = (const br_uint_16*)((const br_uint_8*)src->pm_pixels
                                      + (src->pm_base_y + ar.y + y) * src->pm_row_bytes)
                + src->pm_base_x + ar.x;
            memcpy(dst + (self->pm_base_y + ap.y + y) * stride + self->pm_base_x + ap.x, s, ar.w * 2);
        }
        break;
    case BR_PMT_INDEX_8: {
        const br_colour* map = src->pm_map != NULL ? src->pm_map->pixels : ObjectDevice(self)->clut->entries;
        for (y = 0; y < ar.h; y++) {
            const br_uint_8* s = (const br_uint_8*)src->pm_pixels + (src->pm_base_y + ar.y + y) * src->pm_row_bytes
                + src->pm_base_x + ar.x;
            br_uint_16* d = dst + (self->pm_base_y + ap.y + y) * stride + self->pm_base_x + ap.x;
            for (x = 0; x < ar.w; x++) {
                br_colour c = map[s[x]];
                d[x] = (br_uint_16)BR_COLOUR_565(BR_RED(c) >> 3, BR_GRN(c) >> 2, BR_BLU(c) >> 3);
            }
        }
        break;
    }
    default:
        return BRE_FAIL;
    }
    self->root->asBack.possiblyDirty = 1;
    return BRE_OK;
}

/*
 * Device->Pixelmap, addressable same-size copy.
 */
br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, rectangleCopyFrom)(br_device_pixelmap* self, br_point* p,
    br_device_pixelmap* dest, br_rectangle* r) {
    return BRE_FAIL;
}

br_error BR_CMETHOD(br_device_pixelmap_gl, text)(br_device_pixelmap* self, br_point* point, br_font* font,
    const char* text, br_uint_32 colour) {
    return BRE_FAIL;
}

br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, allocateSub)(br_device_pixelmap* self, br_device_pixelmap** newpm, br_rectangle* rect) {
    br_device_pixelmap* pm;
    br_rectangle out;

    /*
     * Create the new structure and copy
     */
    pm = BrResAllocate(self->device, sizeof(*pm), BR_MEMORY_PIXELMAP);

    /*
     * Set all the fields to be the same as the parent pixelmap for now
     */
    *pm = *self;

    /*
     * Create sub-window (clipped against original)
     */
    if (PixelmapRectangleClip(&out, rect, (br_pixelmap*)self) == BR_CLIP_REJECT)
        return BRE_FAIL;

    pm->sub_pixelmap = BR_TRUE;
    pm->parent_height = self->sub_pixelmap ? self->parent_height : self->pm_height;

    /*
     * Pixel rows are not contiguous
     */
    if (out.w != self->pm_width)
        pm->pm_flags &= ~BR_PMF_LINEAR;

    pm->pm_base_x += out.x;
    pm->pm_base_y += out.y;

    pm->pm_width = out.w;
    pm->pm_height = out.h;

    pm->pm_origin_x = 0;
    pm->pm_origin_y = 0;

    *newpm = (br_device_pixelmap*)pm;

    return BRE_OK;
}

/*
 * Lays the game's 2D over the 3D and starts it afresh.
 */
static br_error flush_overlay(br_device_pixelmap* self);

br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, flush)(br_device_pixelmap* self) {
    br_error r;

    /*
     * Asked for by the game (before 3D that goes over its 2D, as the map's view; and at each swap): while it holds
     * the memory, it may have drawn into it since the driver last looked (a fill that found the overlay empty), so
     * whatever is there is laid over now.
     */
    if (self->use_type == BRT_OFFSCREEN && self->root->asBack.lock_count > 0)
        self->root->asBack.possiblyDirty = 1;
    r = flush_overlay(self);
    return r;
}

static br_error flush_overlay(br_device_pixelmap* self) {
    HVIDEO hVideo = &self->screen->asFront.video;
    IDirect3DTexture8* tex;
    D3DLOCKED_RECT lr;
    br_uint_16* px;
    br_int_32 stride;
    RECT rects[VIDEO_SCREEN_RECTS];
    int count = 0;
    int w, h, y, n;

    if (self->use_type != BRT_OFFSCREEN)
        return BRE_OK;
    self = self->root;
    w = self->pm_width;
    h = self->pm_height;
    if (!self->asBack.possiblyDirty || self->asBack.lockedPixels == NULL)
        return BRE_OK;
    if (self->asBack.direct) {
        flush_direct(self);
        return BRE_OK;
    }
    self->asBack.possiblyDirty = 0;

    px = self->asBack.lockedPixels;
    stride = self->pm_row_bytes / 2;

    /* the bands with 2D in them, neighbours joined */
    if ((stride & 1) != 0) {
        rects[0].left = 0;
        rects[0].top = 0;
        rects[0].right = w;
        rects[0].bottom = h;
        count = 1;
    } else {
        int pairs = (w + 1) / 2;
        for (y = 0; y < h; y += OVERLAY_BAND) {
            int y1 = y + OVERLAY_BAND < h ? y + OVERLAY_BAND : h;
            int lo, hi;

            scan_overlay(px, stride, 0, pairs, y, y1, &lo, &hi);
            if (lo >= hi)
                continue;
            lo *= 2;
            hi = hi * 2 < w ? hi * 2 : w;
            if (count > 0 && rects[count - 1].bottom == y) {
                RECT* r = &rects[count - 1];
                r->left = lo < r->left ? lo : r->left;
                r->right = hi > r->right ? hi : r->right;
                r->bottom = y1;
            } else if (count < VIDEO_SCREEN_RECTS) {
                rects[count].left = lo;
                rects[count].top = y;
                rects[count].right = hi;
                rects[count].bottom = y1;
                count++;
            }
        }
    }
    if (count == 0)
        return BRE_OK;

    self->asBack.overlay_index = (self->asBack.overlay_index + 1) % VIDEO_OVERLAYS;
    tex = self->asBack.overlays[self->asBack.overlay_index];
    /* a DirectOverlay attempt that failed may have left 565 textures here: the copy path's are A1R5G5B5 */
    if (tex != NULL) {
        D3DSURFACE_DESC desc;
        if (SUCCEEDED(IDirect3DTexture8_GetLevelDesc(tex, 0, &desc)) && desc.Format == D3DFMT_LIN_A1R5G5B5) {
            /* reuse it */
        } else {
            IDirect3DTexture8_Release(tex);
            self->asBack.overlays[self->asBack.overlay_index] = NULL;
            tex = NULL;
        }
    }
    if (tex == NULL) {
        if (FAILED(IDirect3DDevice8_CreateTexture(hVideo->dev, self->asBack.alloc_width, self->asBack.alloc_height, 1, 0,
                D3DFMT_LIN_A1R5G5B5, 0, &tex)))
            return BRE_FAIL;
        self->asBack.overlays[self->asBack.overlay_index] = tex;
    }
    /* waits for the GPU only if it is still drawing this one, VIDEO_OVERLAYS flushes ago */
    IDirect3DTexture8_LockRect(tex, 0, &lr, NULL, 0);
    for (n = 0; n < count; n++) {
        const RECT* r = &rects[n];
        for (y = r->top; y < r->bottom; y++) {
            br_uint_16* src = px + y * stride + r->left;
            br_uint_16* dst = (br_uint_16*)((br_uint_8*)lr.pBits + y * lr.Pitch + r->left * 2);
            int x;
            for (x = 0; x < r->right - r->left; x++)
                dst[x] = overlay_texel(src[x]);
            fill_key(src, (br_size_t)(r->right - r->left));
        }
    }
    IDirect3DTexture8_UnlockRect(tex, 0);

    /* the alpha test leaves the key out; unlike the NV2A's colour key, every backend compares it */
    VIDEO_DrawScreenTexture(hVideo, tex, rects, count, VIDEO_SCREEN_ALPHA_TEST, 0);
    return BRE_OK;
}

br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, directLock)(br_device_pixelmap* self, br_boolean block) {
    ASSERT(self->use_type == BRT_OFFSCREEN);

    self->pm_pixels = (br_uint_8*)overlay_pixels(self);
    self->pm_flags &= ~BR_PMF_NO_ACCESS;
    if (!self->asBack.locked)
        self->root->asBack.lock_count++;
    self->asBack.locked = 1;
    self->root->asBack.possiblyDirty = 1;
    return BRE_OK;
}

br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, directUnlock)(br_device_pixelmap* self) {
    ASSERT(self->use_type == BRT_OFFSCREEN);

    self->pm_pixels = NULL;
    self->pm_flags |= BR_PMF_NO_ACCESS;
    self->root->asBack.possiblyDirty = 1;
    if (self->asBack.locked && self->root->asBack.lock_count > 0)
        self->root->asBack.lock_count--;
    self->asBack.locked = 0;
    return BRE_OK;
}

/*
 * Default dispatch table for device pixelmap
 */
static const struct br_device_pixelmap_dispatch devicePixelmapDispatch = {
    .__reserved0 = NULL,
    .__reserved1 = NULL,
    .__reserved2 = NULL,
    .__reserved3 = NULL,
    ._free = BR_CMETHOD_REF(br_device_pixelmap_gl, free),
    ._identifier = BR_CMETHOD_REF(br_device_pixelmap_gl, identifier),
    ._type = BR_CMETHOD_REF(br_device_pixelmap_gl, type),
    ._isType = BR_CMETHOD_REF(br_device_pixelmap_gl, isType),
    ._device = BR_CMETHOD_REF(br_device_pixelmap_gl, device),
    ._space = BR_CMETHOD_REF(br_device_pixelmap_gl, space),

    ._templateQuery = BR_CMETHOD_REF(br_device_pixelmap_gl, templateQuery),
    ._query = BR_CMETHOD_REF(br_object, query),
    ._queryBuffer = BR_CMETHOD_REF(br_object, queryBuffer),
    ._queryMany = BR_CMETHOD_REF(br_object, queryMany),
    ._queryManySize = BR_CMETHOD_REF(br_object, queryManySize),
    ._queryAll = BR_CMETHOD_REF(br_object, queryAll),
    ._queryAllSize = BR_CMETHOD_REF(br_object, queryAllSize),

    ._validSource = BR_CMETHOD_REF(br_device_pixelmap_mem, validSource),
    ._resize = BR_CMETHOD_REF(br_device_pixelmap_gl, resize),
    ._match = BR_CMETHOD_REF(br_device_pixelmap_gl, match),
    ._allocateSub = BR_CMETHOD_REF(br_device_pixelmap_gl, allocateSub),

    ._copy = BR_CMETHOD_REF(br_device_pixelmap_gen, copy),
    ._copyTo = BR_CMETHOD_REF(br_device_pixelmap_gen, copyTo),
    ._copyFrom = BR_CMETHOD_REF(br_device_pixelmap_gen, copyFrom),
    ._fill = BR_CMETHOD_REF(br_device_pixelmap_gen, fill),
    ._doubleBuffer = BR_CMETHOD_REF(br_device_pixelmap_fail, doubleBuffer),

    ._copyDirty = BR_CMETHOD_REF(br_device_pixelmap_gen, copyDirty),
    ._copyToDirty = BR_CMETHOD_REF(br_device_pixelmap_gen, copyToDirty),
    ._copyFromDirty = BR_CMETHOD_REF(br_device_pixelmap_gen, copyFromDirty),
    ._fillDirty = BR_CMETHOD_REF(br_device_pixelmap_gen, fillDirty),
    ._doubleBufferDirty = BR_CMETHOD_REF(br_device_pixelmap_gen, doubleBufferDirty),

    ._rectangle = BR_CMETHOD_REF(br_device_pixelmap_gen, rectangle),
    ._rectangle2 = BR_CMETHOD_REF(br_device_pixelmap_gen, rectangle2),
    ._rectangleCopy = BR_CMETHOD_REF(br_device_pixelmap_gl, rectangleCopy),
    ._rectangleCopyTo = BR_CMETHOD_REF(br_device_pixelmap_gl, rectangleCopyTo),
    ._rectangleCopyFrom = BR_CMETHOD_REF(br_device_pixelmap_gl, rectangleCopyFrom),
    ._rectangleStretchCopy = BR_CMETHOD_REF(br_device_pixelmap_gl, rectangleStretchCopy),
    ._rectangleStretchCopyTo = BR_CMETHOD_REF(br_device_pixelmap_gl, rectangleStretchCopyTo),
    ._rectangleStretchCopyFrom = BR_CMETHOD_REF(br_device_pixelmap_fail, rectangleStretchCopyFrom),
    ._rectangleFill = BR_CMETHOD_REF(br_device_pixelmap_gl, rectangleFill),
    ._pixelSet = BR_CMETHOD_REF(br_device_pixelmap_mem, pixelSet),
    ._line = BR_CMETHOD_REF(br_device_pixelmap_mem, line),
    ._copyBits = BR_CMETHOD_REF(br_device_pixelmap_fail, copyBits),

    ._text = BR_CMETHOD_REF(br_device_pixelmap_gl, text),
    ._textBounds = BR_CMETHOD_REF(br_device_pixelmap_gen, textBounds),

    ._rowSize = BR_CMETHOD_REF(br_device_pixelmap_fail, rowSize),
    ._rowQuery = BR_CMETHOD_REF(br_device_pixelmap_fail, rowQuery),
    ._rowSet = BR_CMETHOD_REF(br_device_pixelmap_fail, rowSet),

    ._pixelQuery = BR_CMETHOD_REF(br_device_pixelmap_fail, pixelQuery),
    ._pixelAddressQuery = BR_CMETHOD_REF(br_device_pixelmap_fail, pixelAddressQuery),

    ._pixelAddressSet = BR_CMETHOD_REF(br_device_pixelmap_fail, pixelAddressSet),
    ._originSet = BR_CMETHOD_REF(br_device_pixelmap_mem, originSet),

    ._flush = BR_CMETHOD_REF(br_device_pixelmap_gl, flush),
    ._synchronise = BR_CMETHOD_REF(br_device_pixelmap_fail, synchronise),
    ._directLock = BR_CMETHOD_REF(br_device_pixelmap_gl, directLock),
    ._directUnlock = BR_CMETHOD_REF(br_device_pixelmap_gl, directUnlock),
    ._getControls = BR_CMETHOD_REF(br_device_pixelmap_fail, getControls),
    ._setControls = BR_CMETHOD_REF(br_device_pixelmap_fail, setControls)
};
