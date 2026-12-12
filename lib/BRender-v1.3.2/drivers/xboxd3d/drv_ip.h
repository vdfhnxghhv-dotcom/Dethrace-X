/*
 * Prototypes for functions internal to driver
 */
#ifndef _DRV_IP_H_
#define _DRV_IP_H_

#ifndef NO_PROTOTYPES

#ifdef __cplusplus
extern "C" {
#endif

/*
 * video.c
 */
HVIDEO VIDEO_Open(HVIDEO hVideo, IDirect3DDevice8* dev);
void VIDEO_Close(HVIDEO hVideo);
void VIDEO_DeferRelease(HVIDEO hVideo, IUnknown* resource);
void VIDEO_FrameDone(HVIDEO hVideo);
#define VIDEO_VB_SUB (-2) /* the vb_class of one in a shared slab */
IDirect3DVertexBuffer8* VIDEO_VertexBufferGet(HVIDEO hVideo, br_size_t bytes, int* vb_class);
void VIDEO_VertexBufferPut(HVIDEO hVideo, IDirect3DVertexBuffer8* vb, int vb_class);
#define VIDEO_VB_SHARE (-3) /* the vb_class of a model drawn from geometry shared with the game */
void* VIDEO_ShareAlloc(br_size_t bytes);
void VIDEO_ShareHeader(IDirect3DVertexBuffer8* hdr, void* p);
void VIDEO_ShareHeadersGone(HVIDEO hVideo, IDirect3DVertexBuffer8* pos, IDirect3DVertexBuffer8* uv);
DWORD VIDEO_ShareShader(HVIDEO hVideo);
void VIDEO_ShareDone(HVIDEO hVideo);
void VIDEO_ShareFree(HVIDEO hVideo);
IDirect3DTexture8* VIDEO_TextureGet(HVIDEO hVideo, UINT width, UINT height, UINT levels, D3DFORMAT format);
void VIDEO_TexturePut(HVIDEO hVideo, IDirect3DTexture8* tex);
void VIDEO_TextureRelease(HVIDEO hVideo, IDirect3DTexture8* tex);
br_size_t VIDEO_ArenaNeed(UINT width, UINT height, UINT levels, D3DFORMAT format);
IDirect3DTexture8* VIDEO_ArenaTextureGet(HVIDEO hVideo, UINT width, UINT height, UINT levels, D3DFORMAT format);
void VIDEO_ArenaTexturePut(HVIDEO hVideo, IDirect3DTexture8* tex);
IDirect3DPalette8* VIDEO_Palette(HVIDEO hVideo, struct br_device_clut* clut);
void VIDEO_SetViewport(HVIDEO hVideo, int x, int y, int w, int h, float min_z, float max_z);

/* Whether this backend compares the 565 colour key at all (probed on the first call) */
br_boolean VIDEO_ColourKey565(HVIDEO hVideo);

/* How VIDEO_DrawScreenTexture leaves out the texels that aren't the picture. */
#define VIDEO_SCREEN_OPAQUE 0     /* every texel */
#define VIDEO_SCREEN_KEYED 1      /* the 565 colour key (the DirectOverlay textures) */
#define VIDEO_SCREEN_ALPHA_TEST 2 /* texels whose alpha is 0 (the copied overlays) */
void VIDEO_DrawScreenTexture(HVIDEO hVideo, IDirect3DTexture8* tex, const RECT* rects, int count,
    int transparency, DWORD key);
br_error VIDEOI_BrPixelmapGetTypeDetails(br_uint_8 pmType, D3DFORMAT* format, br_int_32* elemBytes, br_boolean* blended);
br_matrix4* VIDEOI_BrToD3DProjection(br_matrix4* m);

/*
 * device.c
 */
br_device* DeviceGLAllocate(const char* identifier, const char* arguments);

/*
 * rendfcty.c
 */
br_renderer_facility* RendererFacilityGLInit(br_device* dev);

/*
 * outfcty.c
 */
br_output_facility* OutputFacilityGLInit(br_device* dev, br_renderer_facility* rendfcty);

/*
 * renderer.c
 */
br_renderer* RendererGLAllocate(br_device* device, br_renderer_facility* facility, br_device_pixelmap* dest);

/*
 * devpixmp.c
 */
br_error BR_CMETHOD_DECL(br_device_pixelmap_gl, match)(br_device_pixelmap* self, br_device_pixelmap** newpm,
    br_token_value* tv);

/*
 * devpmglf.c
 */
br_device_pixelmap* DevicePixelmapGLAllocateFront(br_device* dev, br_output_facility* outfcty, br_token_value* tv);

/*
 * sbuffer.c
 */
struct br_buffer_stored* BufferStoredGLAllocate(br_renderer* renderer, br_token use, struct br_device_pixelmap* pm,
    br_token_value* tv);
IDirect3DTexture8* BufferStoredGLGetTexture(br_buffer_stored* self);

/*
 * gv1buckt.c
 */
br_geometry_v1_buckets* GeometryV1BucketsGLAllocate(br_renderer_facility* type, const char* id);

/*
 * gv1model.c
 */
br_geometry_v1_model* GeometryV1ModelGLAllocate(br_renderer_facility* type, const char* id);

/*
 * gstored.c
 */
br_geometry_stored* GeometryStoredGLAllocate(br_geometry_v1_model* gv1model, const char* id, br_renderer* r,
    struct v11model* model);

/*
 * onscreen.c
 */
br_token GLOnScreenCheck(br_renderer* self, const br_matrix4* model_to_screen, const br_bounds3_f* bounds);

/*
 * sstate.c
 */
br_renderer_state_stored* RendererStateStoredGLAllocate(br_renderer* renderer, state_stack* base_state, br_uint_32 m,
    br_token_value* tv);

/*
 * state.c
 */
void StateGLInit(state_all* state, void* res);
void StateGLInitMatrix(state_all* state);
void StateGLInitCull(state_all* state);
void StateGLInitClip(state_all* state);
void StateGLInitSurface(state_all* state);
void StateGLInitPrimitive(state_all* state);
void StateGLInitOutput(state_all* state);
void StateGLInitHidden(state_all* state);
void StateGLInitLight(state_all* state);
struct br_tv_template* StateGLGetStateTemplate(state_all* state, br_token part, br_int_32 index);
void StateGLTemplateActions(state_all* state, uint32_t mask);
void StateGLReset(state_cache* cache);
br_boolean StateGLPush(state_all* state, uint32_t mask);
br_boolean StateGLPop(state_all* state, uint32_t mask);
const br_matrix34* StateGLBaseModelToView(const state_all* state);
void StateGLMatrixWrite(state_all* state);
void StateGLDefault(state_all* state, uint32_t mask);
void StateGLUpdateScene(state_cache* cache, state_stack* state);
void StateGLUpdateModel(state_cache* cache, state_matrix* matrix);
void StateGLUpdateModelView(state_cache* cache, const state_matrix* matrix);
void StateGLCopy(state_stack* dst, state_stack* src, uint32_t mask);

/*
 * v1model.c
 */
void StoredGLRenderGroup(br_geometry_stored* self, br_renderer* renderer, const gl_groupinfo* groupinfo);
void StoredGLInvalidate(void);
void StoredGLForgetVertexBuffer(IDirect3DVertexBuffer8* vb);

/*
 * util.c
 */
br_uint_8 DeviceGLTypeOrBits(br_uint_8 pixel_type, br_int_32 pixel_bits);

/*
 * ext_procs.c
 */
void DevicePixelmapGLGetViewport(br_device_pixelmap* self, int* x, int* y, float* width_multiplier,
    float* height_multiplier);
void DevicePixelmapGLSwapBuffers(br_device_pixelmap* self);
void DevicePixelmapGLFree(br_device_pixelmap* self);

/*
 * Null geometry
 */
br_geometry_lighting* GeometryLightingNullAllocate(br_renderer_facility* type, const char* id);
br_geometry_primitives* GeometryPrimitivesNullAllocate(br_renderer_facility* type, const char* id);

/*
 * devclut.c
 */
struct br_device_clut* DeviceClutGLAllocate(br_device* dev, char* identifier);

#define GL_CHECK_ERROR()

#ifdef __cplusplus
};
#endif

#endif
#endif /* _DRV_IP_H_ */
