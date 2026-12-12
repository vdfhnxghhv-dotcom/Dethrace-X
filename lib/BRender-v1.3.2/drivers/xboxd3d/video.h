/*
 * The Xbox's D3D8 behind the renderer (xboxd3d: glrend's structure, drawn by the NV2A's fixed function).
 */
#ifndef VIDEO_H_
#define VIDEO_H_

#ifdef __cplusplus
extern "C" {
#endif

#define BR_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)

/* Palettes in flight: a CLUT change takes the next one, so frames the GPU is still drawing keep theirs. */
#define VIDEO_PALETTES 4

/* 2D overlays in flight: each flush of the game's 2D takes the next one. Three: the CPU is at most two frames ahead
   (two back buffers), so in a race (one flush a frame) the one coming round again is never still being read. */
#define VIDEO_OVERLAYS 3

/* The most rects VIDEO_DrawScreenTexture draws at once */
#define VIDEO_SCREEN_RECTS 32

/* Vertex buffer size classes kept for reuse, and the most bytes kept */
#define VIDEO_VB_CLASSES 16
#define VIDEO_VB_POOL_BYTES (1024 * 1024)

/* Textures of maps that went away, kept for one of the same size and format (the pratcam's is made every frame) */
#define VIDEO_TEX_POOL 8

typedef struct _VIDEO {
    IDirect3DDevice8* dev;
    /* the device's back buffer size, and where the game's picture goes on it (4:3, pillarboxed) */
    int bb_width, bb_height;
    int pic_x, pic_y;
    float pic_scale;

    IDirect3DPalette8* palettes[VIDEO_PALETTES];
    int palette_index;
    br_uint_32 palette_revision;
    br_boolean palette_valid;

    /* resources freed only once the GPU is past the frame that last used them */
    struct video_deferred* deferred;

    /*
     * Vertex buffers of models that went away, by size class (256 << class bytes), oldest first: the game
     * rebuilds some models every frame (skids, shadows, smoke) and a new contiguous buffer each time is slow.
     */
    struct video_deferred* vb_head[VIDEO_VB_CLASSES];
    struct video_deferred* vb_tail[VIDEO_VB_CLASSES];
    br_size_t vb_pooled;

    /* oldest first */
    struct video_deferred* tex_head;
    int tex_pooled;

    /* the colour key of a 565 texture is compared with the texel expanded to ARGB (xemu), not as stored (NV2A);
       and some backends (hakuX's HLE GPU) do not compare it at all, so DirectOverlay falls back to copying then */
    br_boolean key_565_argb, key_565_works, key_probed;
} VIDEO, *HVIDEO;

/*
 * Per-scene and per-model state worked out from BRender's (cache.c, as glrend's shader blocks).
 */
typedef struct shader_data_light {
    br_vector4 position;
    br_vector4 direction;
    br_vector4 half;
    br_vector4 colour;
    br_vector4 iclq;
    br_vector2 spot_angles;
    float _pad0, _pad1;
} shader_data_light;

typedef struct shader_data_scene {
    br_vector4 eye_view;
    shader_data_light lights[BR_MAX_LIGHTS];
    uint32_t num_lights;
    br_vector4 clip_planes[BR_MAX_CLIP_PLANES];
    uint32_t num_clip_planes;
    float hither_z;
    float yon_z;
} shader_data_scene;

typedef struct shader_data_model {
    br_matrix4 model_view;
    br_matrix4 projection;
    br_matrix4 projection_brender;
    br_matrix4 mvp;
    br_matrix4 normal_matrix;
    br_matrix4 environment_matrix;
    br_matrix4 map_transform;
    br_vector4 surface_colour;
    br_vector4 clear_colour;
    br_vector4 eye_m;
    float ka;
    float ks;
    float kd;
    float power;
    uint32_t lighting;
    uint32_t uv_source;
    uint32_t disable_colour_key;
    uint32_t disable_texture;
    uint32_t fog_enabled;
    br_vector3 fog_colour;
    float fog_min;
    float fog_max;
    float alpha;
    uint32_t prelit;
} shader_data_model;

#ifdef __cplusplus
};
#endif

#endif /* VIDEO_H_ */
