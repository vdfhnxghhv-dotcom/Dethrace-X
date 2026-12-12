/* xbox_platform.c -- the harness's platform (harness/hooks.h tHarness_platform) on the Xbox.
 *
 * Video: the game draws its 8-bit picture in memory (BRender's virtual framebuffer, 320x200 or 640x480); each Swap
 * turns it into X8R8G8B8 through the palette, into a linear texture, drawn over the 4:3 screen by D3D8. Two textures,
 * used in turn, so the CPU never writes one the GPU is still reading.
 *
 * With the GPU renderer (the game's 3dfx path, BRender's xboxd3d driver) the driver draws on the device's back
 * buffer itself, with a depth buffer made here; Swap only adds the on-screen keyboard and presents.
 *
 * Input: the controllers become the keyboard the game reads (DOS scan codes, one bit a key; xbox_input.c). */
#include "xbox_dethrace.h"

#include "harness.h"
#include "harness/config.h"
#include "harness/hooks.h"
#include "harness/trace.h"

#include <xtl.h>

static IDirect3D8* sD3D;
static IDirect3DDevice8* sDev;
static IDirect3DTexture8* sTex[2];
static int sTexW, sTexH;
static int sTexNext;
static int sDispW, sDispH;
static int sHaveDevice;

static int sGpu;                 /* the device is for the GPU renderer (xbx_video_use_gpu) */
static int sHwMode;              /* the xboxd3d driver draws: Swap only presents */
static IDirect3DTexture8* sOskTex; /* the on-screen keyboard over the GPU's picture */

static DWORD sPalette[256];
static br_pixelmap* sLastScreen;
static void (*sKeyHandler)(void);
static br_uint_32 sKeyState[8];

/* the 4:3 picture's place on the screen (whole screen at 640x480; pillarboxed at 720p) */
static float sPicX, sPicY, sPicW, sPicH;

typedef struct {
    float x, y, z, rhw;
    float u, v;
} tQuad_vertex;
#define QUAD_FVF (D3DFVF_XYZRHW | D3DFVF_TEX1)

static void make_textures(int w, int h) {
    int i;

    if (sTex[0] != NULL || sTex[1] != NULL) {
        IDirect3DDevice8_BlockUntilIdle(sDev);
    }
    for (i = 0; i < 2; i++) {
        if (sTex[i] != NULL) {
            IDirect3DTexture8_Release(sTex[i]);
            sTex[i] = NULL;
        }
        if (w > 0 && FAILED(IDirect3DDevice8_CreateTexture(sDev, w, h, 1, 0, D3DFMT_LIN_X8R8G8B8, 0, &sTex[i]))) {
            xbx_log("dethrace-x: no %dx%d screen texture\n", w, h);
            sTex[i] = NULL;
        }
    }
    sTexW = w;
    sTexH = h;
    sTexNext = 0;
}

/* the blank count when the frame being made started */
static DWORD sFrameVBlank;

static HRESULT create_device(D3DPRESENT_PARAMETERS* pp, int w, int h, DWORD flags) {
    HRESULT hr;

    memset(pp, 0, sizeof(*pp));
    pp->BackBufferWidth = w;
    pp->BackBufferHeight = h;
    if (sGpu) {
        /* the 3dfx path's 16-bit picture: half the memory and fill of 32-bit, and D3D's own depth buffer, which it
           tiles and compresses (16-bit, as the colour: the NV2A wants them the same size) */
        pp->BackBufferFormat = D3DFMT_R5G6B5;
        pp->EnableAutoDepthStencil = TRUE;
        pp->AutoDepthStencilFormat = D3DFMT_D16;
    } else {
        pp->BackBufferFormat = D3DFMT_X8R8G8B8;
        pp->EnableAutoDepthStencil = FALSE;
    }
    pp->BackBufferCount = sGpu ? 2 : 1;
    pp->SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp->Flags = flags;
    pp->FullScreen_RefreshRateInHz = 60;
    pp->FullScreen_PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    hr = IDirect3D8_CreateDevice(sD3D, 0, D3DDEVTYPE_HAL, NULL, D3DCREATE_HARDWARE_VERTEXPROCESSING, pp, &sDev);
    if (FAILED(hr)) {
        pp->FullScreen_RefreshRateInHz = 0;
        hr = IDirect3D8_CreateDevice(sD3D, 0, D3DDEVTYPE_HAL, NULL, D3DCREATE_HARDWARE_VERTEXPROCESSING, pp, &sDev);
    }
    if (SUCCEEDED(hr)) {
        sDispW = w;
        sDispH = h;
    }
    return hr;
}

void xbx_video_use_gpu(void) {
    sGpu = 1;
}

int xbx_video_init(void) {
    D3DPRESENT_PARAMETERS pp;
    DWORD vflags = XGetVideoFlags();
    HRESULT hr;

    if (sHaveDevice) {
        return 0;
    }
    if (sGpu) {
        Direct3D_SetPushBufferSize(1024 * 1024, 64 * 1024);
    }
    sD3D = Direct3DCreate8(D3D_SDK_VERSION);
    if (sD3D == NULL) {
        return -1;
    }
    /* 720p when the dashboard allows it, else 480p / 480i; the game's 4:3 picture is pillarboxed at 720p */
    hr = E_FAIL;
    if (vflags & XC_VIDEO_FLAGS_HDTV_720p) {
        /* D3D's only 1280x720 -> 720p mode is a widescreen one: without the flag it picks a 480p signal */
        hr = create_device(&pp, 1280, 720, D3DPRESENTFLAG_PROGRESSIVE | D3DPRESENTFLAG_WIDESCREEN);
    }
    if (FAILED(hr)) {
        hr = create_device(&pp, 640, 480, (vflags & XC_VIDEO_FLAGS_HDTV_480p) ? D3DPRESENTFLAG_PROGRESSIVE : 0);
    }
    if (FAILED(hr)) {
        xbx_log("dethrace-x: CreateDevice failed (%08lx)\n", (unsigned long)hr);
        return -1;
    }
    sPicH = (float)sDispH;
    sPicW = (float)(sDispH * 4 / 3);
    sPicX = (float)((sDispW - (int)sPicW) / 2);
    sPicY = 0.0f;

    IDirect3DDevice8_SetVertexShader(sDev, QUAD_FVF);
    IDirect3DDevice8_SetRenderState(sDev, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice8_SetRenderState(sDev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice8_SetRenderState(sDev, D3DRS_ZENABLE, D3DZB_FALSE);
    IDirect3DDevice8_SetRenderState(sDev, D3DRS_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(sDev, D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_MIPFILTER, D3DTEXF_NONE);
    IDirect3DDevice8_SetTextureStageState(sDev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    IDirect3DDevice8_SetTextureStageState(sDev, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);

    IDirect3DDevice8_Clear(sDev, 0, NULL, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);
    IDirect3DDevice8_Present(sDev, NULL, NULL, NULL, NULL);
    sHaveDevice = 1;
    xbx_log("dethrace-x: video %dx%d%s\n", sDispW, sDispH, (pp.Flags & D3DPRESENTFLAG_PROGRESSIVE) ? "p" : "i");
    return 0;
}

void* xbx_video_device(void) {
    return sDev;
}

void xbx_video_size(int* w, int* h) {
    *w = sDispW;
    *h = sDispH;
}

/* the display will be 720p (xbx_video_init) */
int xbx_video_hd_capable(void) {
    return (XGetVideoFlags() & XC_VIDEO_FLAGS_HDTV_720p) != 0;
}

/* A solid screen (start-up messages draw nothing else). */
void xbx_video_clear(DWORD colour) {
    if (!sHaveDevice) {
        return;
    }
    IDirect3DDevice8_Clear(sDev, 0, NULL, D3DCLEAR_TARGET, colour, 1.0f, 0);
    IDirect3DDevice8_Present(sDev, NULL, NULL, NULL, NULL);
}

static void present(br_pixelmap* src) {
    IDirect3DTexture8* tex;
    D3DLOCKED_RECT lr;
    const br_uint_8* row;
    DWORD* dst;
    int x, y, w, h;
    tQuad_vertex quad[4];
    int linear;

    if (!sHaveDevice || src == NULL || src->pixels == NULL) {
        return;
    }
    w = src->width;
    h = src->height;
    if (w != sTexW || h != sTexH) {
        make_textures(w, h);
    }
    tex = sTex[sTexNext];
    if (tex == NULL) {
        return;
    }
    sTexNext ^= 1;
    /* the GPU read this one two frames ago: done with it long since, but make sure */
    IDirect3DTexture8_BlockUntilNotBusy(tex);
    if (FAILED(IDirect3DTexture8_LockRect(tex, 0, &lr, NULL, 0))) {
        return;
    }
    for (y = 0; y < h; y++) {
        row = (const br_uint_8*)src->pixels + (src->base_y + y) * src->row_bytes + src->base_x;
        dst = (DWORD*)((char*)lr.pBits + y * lr.Pitch);
        for (x = 0; x + 4 <= w; x += 4) {
            dst[x + 0] = sPalette[row[x + 0]];
            dst[x + 1] = sPalette[row[x + 1]];
            dst[x + 2] = sPalette[row[x + 2]];
            dst[x + 3] = sPalette[row[x + 3]];
        }
        for (; x < w; x++) {
            dst[x] = sPalette[row[x]];
        }
    }
    xbx_osk_draw((unsigned long*)lr.pBits, lr.Pitch, w, h);
    IDirect3DTexture8_UnlockRect(tex, 0);

    /* linear textures take texel coordinates; whole multiples look best sharp, the rest smooth */
    linear = !((int)sPicW % w == 0 && (int)sPicH % h == 0);
    quad[0].x = sPicX - 0.5f;
    quad[0].y = sPicY - 0.5f;
    quad[0].u = 0.0f;
    quad[0].v = 0.0f;
    quad[1].x = sPicX + sPicW - 0.5f;
    quad[1].y = sPicY - 0.5f;
    quad[1].u = (float)w;
    quad[1].v = 0.0f;
    quad[2].x = sPicX + sPicW - 0.5f;
    quad[2].y = sPicY + sPicH - 0.5f;
    quad[2].u = (float)w;
    quad[2].v = (float)h;
    quad[3].x = sPicX - 0.5f;
    quad[3].y = sPicY + sPicH - 0.5f;
    quad[3].u = 0.0f;
    quad[3].v = (float)h;
    for (x = 0; x < 4; x++) {
        quad[x].z = 0.0f;
        quad[x].rhw = 1.0f;
    }
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_MAGFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_MINFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    if (sPicX > 0.0f || sPicY > 0.0f) {
        IDirect3DDevice8_Clear(sDev, 0, NULL, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);
    }
    IDirect3DDevice8_BeginScene(sDev);
    IDirect3DDevice8_SetTexture(sDev, 0, (IDirect3DBaseTexture8*)tex);
    IDirect3DDevice8_DrawPrimitiveUP(sDev, D3DPT_QUADLIST, 1, quad, sizeof(tQuad_vertex));
    IDirect3DDevice8_SetTexture(sDev, 0, NULL);
    IDirect3DDevice8_EndScene(sDev);
    IDirect3DDevice8_Present(sDev, NULL, NULL, NULL, NULL);
}

/* The GPU renderer's frame: the on-screen keyboard (drawn as for the software picture, over nothing, the alpha test
 * leaving that out), then present. */
static void present_hw(int w, int h) {
    if (xbx_osk_active()) {
        D3DLOCKED_RECT lr;
        tQuad_vertex quad[4];
        int x, y;

        if (sOskTex == NULL
            && FAILED(IDirect3DDevice8_CreateTexture(sDev, w, h, 1, 0, D3DFMT_LIN_A8R8G8B8, 0, &sOskTex))) {
            sOskTex = NULL;
        }
        if (sOskTex != NULL) {
            IDirect3DTexture8_BlockUntilNotBusy(sOskTex);
            IDirect3DTexture8_LockRect(sOskTex, 0, &lr, NULL, 0);
            for (y = 0; y < h; y++) {
                DWORD* row = (DWORD*)((char*)lr.pBits + y * lr.Pitch);
                for (x = 0; x < w; x++) {
                    row[x] = 0; /* alpha 0: the alpha test leaves it out */
                }
            }
            xbx_osk_draw((unsigned long*)lr.pBits, lr.Pitch, w, h);
            IDirect3DTexture8_UnlockRect(sOskTex, 0);
            quad[0].x = sPicX - 0.5f;
            quad[0].y = sPicY - 0.5f;
            quad[0].u = 0.0f;
            quad[0].v = 0.0f;
            quad[1].x = sPicX + sPicW - 0.5f;
            quad[1].y = sPicY - 0.5f;
            quad[1].u = (float)w;
            quad[1].v = 0.0f;
            quad[2].x = sPicX + sPicW - 0.5f;
            quad[2].y = sPicY + sPicH - 0.5f;
            quad[2].u = (float)w;
            quad[2].v = (float)h;
            quad[3].x = sPicX - 0.5f;
            quad[3].y = sPicY + sPicH - 0.5f;
            quad[3].u = 0.0f;
            quad[3].v = (float)h;
            for (x = 0; x < 4; x++) {
                quad[x].z = 0.0f;
                quad[x].rhw = 1.0f;
            }
            {
                D3DVIEWPORT8 vp = { 0, 0, (DWORD)sDispW, (DWORD)sDispH, 0.0f, 1.0f };
                IDirect3DDevice8_SetViewport(sDev, &vp);
            }
            IDirect3DDevice8_SetVertexShader(sDev, QUAD_FVF);
            IDirect3DDevice8_SetRenderState(sDev, D3DRS_ZENABLE, D3DZB_FALSE);
            IDirect3DDevice8_SetRenderState(sDev, D3DRS_ALPHABLENDENABLE, FALSE);
            IDirect3DDevice8_SetRenderState(sDev, D3DRS_ALPHATESTENABLE, TRUE);
            IDirect3DDevice8_SetRenderState(sDev, D3DRS_ALPHAFUNC, D3DCMP_GREATER);
            IDirect3DDevice8_SetRenderState(sDev, D3DRS_ALPHAREF, 0);
            IDirect3DDevice8_SetRenderState(sDev, D3DRS_FOGENABLE, FALSE);
            IDirect3DDevice8_SetRenderState(sDev, D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALL);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_MAGFILTER, D3DTEXF_LINEAR);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_COLORKEYOP, D3DTCOLORKEYOP_DISABLE);
            IDirect3DDevice8_SetTexture(sDev, 0, (IDirect3DBaseTexture8*)sOskTex);
            IDirect3DDevice8_DrawPrimitiveUP(sDev, D3DPT_QUADLIST, 1, quad, sizeof(tQuad_vertex));
            IDirect3DDevice8_SetTexture(sDev, 0, NULL);
            IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            IDirect3DDevice8_SetRenderState(sDev, D3DRS_ALPHATESTENABLE, FALSE);
        }
    }
    IDirect3DDevice8_Present(sDev, NULL, NULL, NULL, NULL);
    /*
     * Pacing: the next frame starts on a vertical blank. Left to Present alone, the CPU runs up to three frames
     * ahead and is let go at uneven times (22 ms, then 11 ms, ...): every frame is still shown for one refresh, but
     * the game time in them goes up unevenly, which is seen as judder. Waiting for the blank when this frame was
     * done inside the refresh it started in makes each frame a refresh of game time; a frame that ran over one
     * doesn't wait.
     */
    {
        D3DFIELD_STATUS fs;
        IDirect3DDevice8_GetDisplayFieldStatus(sDev, &fs);
        if (fs.VBlankCount == sFrameVBlank) {
            IDirect3DDevice8_BlockUntilVerticalBlank(sDev);
            IDirect3DDevice8_GetDisplayFieldStatus(sDev, &fs);
        }
        sFrameVBlank = fs.VBlankCount;
    }
}

/* ---------------------------------------------------------------- the port's menu (xbox_menu.c)
 *
 * While it is open the game is held inside its Swap: the frame it had just made is shown again every video frame,
 * dimmed, with the menu over it. The game's clock (GetTicks) leaves out the time it was open and the sound is
 * paused, so nothing in the game can tell. */
static DWORD sPausedMs;

/* the quad drawing state the software picture's present() uses */
static void quad_state(void) {
    D3DVIEWPORT8 vp = { 0, 0, (DWORD)sDispW, (DWORD)sDispH, 0.0f, 1.0f };

    IDirect3DDevice8_SetViewport(sDev, &vp);
    IDirect3DDevice8_SetVertexShader(sDev, QUAD_FVF);
    IDirect3DDevice8_SetRenderState(sDev, D3DRS_ZENABLE, D3DZB_FALSE);
    IDirect3DDevice8_SetRenderState(sDev, D3DRS_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(sDev, D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(sDev, D3DRS_FOGENABLE, FALSE);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_COLORKEYOP, D3DTCOLORKEYOP_DISABLE);
    IDirect3DDevice8_SetTextureStageState(sDev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    IDirect3DDevice8_SetTextureStageState(sDev, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
}

/* a linear texture over a part of the display */
static void draw_texture(IDirect3DTexture8* tex, float x, float y, float w, float h, int tw, int th) {
    tQuad_vertex q[4];
    int i;

    q[0].x = x - 0.5f;
    q[0].y = y - 0.5f;
    q[0].u = 0.0f;
    q[0].v = 0.0f;
    q[1].x = x + w - 0.5f;
    q[1].y = y - 0.5f;
    q[1].u = (float)tw;
    q[1].v = 0.0f;
    q[2].x = x + w - 0.5f;
    q[2].y = y + h - 0.5f;
    q[2].u = (float)tw;
    q[2].v = (float)th;
    q[3].x = x - 0.5f;
    q[3].y = y + h - 0.5f;
    q[3].u = 0.0f;
    q[3].v = (float)th;
    for (i = 0; i < 4; i++) {
        q[i].z = 0.0f;
        q[i].rhw = 1.0f;
    }
    quad_state();
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_MAGFILTER, (tw == (int)w) ? D3DTEXF_POINT : D3DTEXF_LINEAR);
    IDirect3DDevice8_SetTextureStageState(sDev, 0, D3DTSS_MINFILTER, (tw == (int)w) ? D3DTEXF_POINT : D3DTEXF_LINEAR);
    IDirect3DDevice8_SetTexture(sDev, 0, (IDirect3DBaseTexture8*)tex);
    IDirect3DDevice8_DrawPrimitiveUP(sDev, D3DPT_QUADLIST, 1, q, sizeof(tQuad_vertex));
    IDirect3DDevice8_SetTexture(sDev, 0, NULL);
}

/* The menu, until it closes. The frame behind it: the GPU renderer's back buffer as it is now (copied: the menu
 * draws over the back buffer), or the software picture's texture just shown. */
static void run_menu(void) {
    DWORD t0 = GetTickCount();
    IDirect3DTexture8* snap = NULL;
    IDirect3DTexture8* shown = NULL;
    int snap_w = 0, snap_h = 0;
    float sx = 0.0f, sy = 0.0f, sw = 0.0f, sh = 0.0f;

    xbx_audio_pause(1);
    if (sHwMode) {
        IDirect3DSurface8* back = NULL;
        IDirect3DSurface8* dst = NULL;

        if (SUCCEEDED(IDirect3DDevice8_CreateTexture(sDev, sDispW, sDispH, 1, 0, D3DFMT_LIN_R5G6B5, 0, &snap))
            && SUCCEEDED(IDirect3DDevice8_GetBackBuffer(sDev, 0, D3DBACKBUFFER_TYPE_MONO, &back))
            && SUCCEEDED(IDirect3DTexture8_GetSurfaceLevel(snap, 0, &dst))) {
            IDirect3DDevice8_CopyRects(sDev, back, NULL, 0, dst, NULL);
        }
        if (dst != NULL) {
            IDirect3DSurface8_Release(dst);
        }
        if (back != NULL) {
            IDirect3DSurface8_Release(back);
        }
        shown = snap;
        snap_w = sDispW;
        snap_h = sDispH;
        sw = (float)sDispW;
        sh = (float)sDispH;
    } else if (sTex[sTexNext ^ 1] != NULL) {
        shown = sTex[sTexNext ^ 1];
        snap_w = sTexW;
        snap_h = sTexH;
        sx = sPicX;
        sy = sPicY;
        sw = sPicW;
        sh = sPicH;
    }
    while (xbx_menu_update()) {
        IDirect3DDevice8_Clear(sDev, 0, NULL, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);
        if (shown != NULL) {
            draw_texture(shown, sx, sy, sw, sh, snap_w, snap_h);
        }
        ovl_begin(sDev, sPicX, sPicY, sPicW, sPicH, sDispW, sDispH);
        xbx_menu_draw();
        ovl_end();
        IDirect3DDevice8_Present(sDev, NULL, NULL, NULL, NULL);
    }
    ovl_free();
    IDirect3DDevice8_BlockUntilIdle(sDev);
    if (snap != NULL) {
        IDirect3DTexture8_Release(snap);
    }
    quad_state();
    xbx_audio_pause(0);
    sPausedMs += GetTickCount() - t0;
    /* the next frame starts its own refresh */
    {
        D3DFIELD_STATUS fs;
        IDirect3DDevice8_GetDisplayFieldStatus(sDev, &fs);
        sFrameVBlank = fs.VBlankCount;
    }
}

/* ---------------------------------------------------------------- the platform's entry points */

static void XB_CreateWindow(const char* title, int width, int height, tHarness_window_type window_type) {
    (void)title;
    xbx_log("dethrace-x: screen %dx%d%s\n", width, height, window_type == eWindow_type_opengl ? " (GPU)" : "");
    xbx_video_init();
    if (window_type == eWindow_type_opengl && sHaveDevice && !sHwMode) {
        if (sGpu) {
            sHwMode = 1;
        } else {
            xbx_log("dethrace-x: the device has no depth buffer for the GPU renderer\n");
        }
        /* the software picture's textures aren't needed */
        make_textures(0, 0);
    }
}

/* the GPU renderer's way to the D3D device */
static void* XB_GL_GetProcAddress(const char* name) {
    if (strcmp(name, "IDirect3DDevice8") == 0) {
        return sDev;
    }
    return NULL;
}

static void XB_Swap(br_pixelmap* back_buffer) {
    xbx_input_poll(sKeyState, sKeyHandler);
    if (sHwMode) {
        xbx_hd_draw_sides();
        if (xbx_menu_update()) {
            /* the menu shows this frame itself */
            run_menu();
        } else {
            present_hw(back_buffer->width, back_buffer->height);
        }
        sLastScreen = NULL;
        return;
    }
    present(back_buffer);
    sLastScreen = back_buffer;
    if (xbx_menu_update()) {
        run_menu();
    }
}

static void XB_PaletteChanged(br_colour entries[256]) {
    int i;

    for (i = 0; i < 256; i++) {
        sPalette[i] = 0xFF000000u | (BR_RED(entries[i]) << 16) | (BR_GRN(entries[i]) << 8) | BR_BLU(entries[i]);
    }
    if (sLastScreen != NULL) {
        present(sLastScreen);
    }
}

static void XB_ProcessWindowMessages(void) {
    xbx_input_poll(sKeyState, sKeyHandler);
}

static void XB_SetKeyHandler(void (*handler_func)(void)) {
    sKeyHandler = handler_func;
}

static void XB_GetKeyboardState(br_uint_32* buffer) {
    memcpy(buffer, sKeyState, sizeof(sKeyState));
}

static int XB_GetMouseButtons(int* pButton1, int* pButton2) {
    static DWORD last;
    DWORD now = GetTickCount();

    /* the "press a key" loops call this on every pass but never swap: read the pads here too */
    if (now - last >= 4) {
        last = now;
        xbx_input_poll(sKeyState, sKeyHandler);
    }
    *pButton1 = 0;
    *pButton2 = 0;
    return 0;
}

static int XB_GetMousePosition(int* pX, int* pY) {
    (void)pX;
    (void)pY;
    return 0;
}

static void XB_DestroyWindow(void) {
}

static int XB_SetWindowPos(void* hWnd, int x, int y, int nWidth, int nHeight) {
    (void)hWnd;
    (void)x;
    (void)y;
    (void)nWidth;
    (void)nHeight;
    return 0;
}

static int XB_ShowCursor(int show) {
    (void)show;
    return 0;
}

static void XB_Sleep(br_uint_32 ms) {
    Sleep(ms);
}

/* the game's clock: stopped while the port's menu is open */
static br_uint_32 XB_GetTicks(void) {
    return GetTickCount() - sPausedMs;
}

static int XB_ShowErrorMessage(char* title, char* message) {
    xbx_log("dethrace-x: %s: %s\n", title ? title : "error", message ? message : "");
    xbx_fatal_screen(message);
    return 0;
}

static void XB_GetViewport(int* x, int* y, float* width_multiplier, float* height_multiplier) {
    *x = 0;
    *y = 0;
    *width_multiplier = 1.0f;
    *height_multiplier = 1.0f;
}

static int XB_Platform_Init(tHarness_platform* platform) {
    platform->ProcessWindowMessages = XB_ProcessWindowMessages;
    platform->Sleep = XB_Sleep;
    platform->GetTicks = XB_GetTicks;
    platform->ShowCursor = XB_ShowCursor;
    platform->SetWindowPos = XB_SetWindowPos;
    platform->DestroyWindow = XB_DestroyWindow;
    platform->SetKeyHandler = XB_SetKeyHandler;
    platform->GetKeyboardState = XB_GetKeyboardState;
    platform->GetMousePosition = XB_GetMousePosition;
    platform->GetMouseButtons = XB_GetMouseButtons;
    platform->ShowErrorMessage = XB_ShowErrorMessage;
    platform->CreateWindow_ = XB_CreateWindow;
    platform->Swap = XB_Swap;
    platform->PaletteChanged = XB_PaletteChanged;
    platform->GL_GetProcAddress = XB_GL_GetProcAddress;
    platform->GetViewport = XB_GetViewport;
    return 0;
}

const tPlatform_bootstrap XBOX_bootstrap = {
    "xbox",
    "Xbox (D3D8 + XInput)",
    ePlatform_cap_software | ePlatform_cap_opengl,
    XB_Platform_Init,
};

/* physical memory free now, bytes */
unsigned long xbx_memory_free(void) {
    MEMORYSTATUS ms;
    GlobalMemoryStatus(&ms);
    return (unsigned long)ms.dwAvailPhys;
}
