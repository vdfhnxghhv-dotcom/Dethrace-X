/*
 * Private device pixelmap structure
 */
#ifndef _DEVPIXMP_H_
#define _DEVPIXMP_H_

#ifdef __cplusplus
extern "C" {
#endif

#ifdef BR_DEVICE_PIXELMAP_PRIVATE

/*
 * Private state of device pixelmap
 */
typedef struct br_device_pixelmap {
    /*
     * Dispatch table
     */
    const struct br_device_pixelmap_dispatch* dispatch;

    /*
     * Standard handle identifier
     */
    const char* pm_identifier;

    /** Standard pixelmap members (not including identifier) **/

    BR_PIXELMAP_MEMBERS

    /** End of br_pixelmap fields **/

    struct br_device* device;
    struct br_output_facility* output_facility;

    /*
     * Type of buffer (when matched)
     */
    br_token use_type;

    /*
     * No. MSAA samples
     */
    br_int_32 msaa_samples;

    /*
     * Pointer to renderer currently opened on this pixelmap (N.B. This is only set on the screen
     * pixelmap)
     */
    struct br_renderer* renderer;

    /*
     * Current screen pixelmap. Valid on ALL types. The screen points to itself.
     */
    struct br_device_pixelmap* screen;

    br_uint_16 parent_height;
    br_boolean sub_pixelmap;

    /* the whole buffer a sub-pixelmap is part of (itself if it isn't one): the 2D overlay is the root's */
    struct br_device_pixelmap* root;

    union {
        struct {
            br_device_gl_callback_procs callbacks;
            VIDEO video;
            br_int_32 num_refs;
        } asFront;
        struct {
            struct br_device_pixelmap* depthbuffer;
            float clearColour[4];
            /*
             * The game draws its 2D into memory (directLock, as glrend); a flush copies it into the next of a
             * ring of linear textures (A1R5G5B5, the key's alpha 0), lays that over the 3D with an alpha test
             * leaving the key out, and makes the memory magenta again.
             */
            void* lockedPixels;
            IDirect3DTexture8* overlays[VIDEO_OVERLAYS];
            int overlay_index;
            int possiblyDirty;
            int locked;
            /*
             * direct: lockedPixels is a window whose pages are those of overlays[overlay_index] (page table entries
             * changed at each flush), so the 2D goes straight into the texture the GPU lays over; the GPU clears
             * each overlay to the key after drawing it.
             */
            int direct;
            int pages;
            unsigned long* window_ptes;     /* the window's own entries, put back when done */
            unsigned long* overlay_ptes;    /* VIDEO_OVERLAYS x pages */
            unsigned long fences[VIDEO_OVERLAYS];
            int lock_count;
            /* the size the buffer and its overlays were made at: the picture may be set smaller (XboxD3D_SetPicture),
               on the same rows */
            int alloc_width, alloc_height;
        } asBack;
        struct {
            struct br_device_pixelmap* backbuffer;
        } asDepth;
    };

    struct br_device_clut* clut;
} br_device_pixelmap;

#endif

#ifdef __cplusplus
};
#endif
#endif
