#ifndef UR_RENDER_H
#define UR_RENDER_H

/*
 * GPU renderer for the Urados System UI.
 *
 * Client pixels are uploaded as textures and composited with OpenGL ES 2.0
 * (through EGL and Mesa) onto either:
 *   - URR_BACKEND_OFFSCREEN: an RGBA framebuffer object, read back with
 *     urr_read_pixels(). Used for tests, screenshots and headless hosts.
 *   - URR_BACKEND_KMS: a GBM surface scanned out through DRM/KMS page flips.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define URR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

/*
 * Accepted texture pixel formats, named with DRM fourcc codes. The letters
 * describe the byte order in memory for little-endian 32-bit pixels:
 *   XR24 / AR24: bytes B,G,R,(X|A)   (DRM XRGB8888 / ARGB8888)
 *   XB24 / AB24: bytes R,G,B,(X|A)   (DRM XBGR8888 / ABGR8888)
 * X formats ignore the fourth byte and are treated as fully opaque.
 */
#define URR_FORMAT_XR24 URR_FOURCC('X', 'R', '2', '4')
#define URR_FORMAT_AR24 URR_FOURCC('A', 'R', '2', '4')
#define URR_FORMAT_XB24 URR_FOURCC('X', 'B', '2', '4')
#define URR_FORMAT_AB24 URR_FOURCC('A', 'B', '2', '4')

#define URR_MAX_DIMENSION 8192u

enum urr_backend {
    URR_BACKEND_OFFSCREEN = 0,
    URR_BACKEND_KMS = 1
};

typedef struct urr_renderer urr_renderer;

typedef struct urr_info {
    uint32_t backend;      /* enum urr_backend */
    uint32_t width;
    uint32_t height;
    uint64_t frames;       /* frames rendered so far */
    size_t texture_count;
} urr_info;

/* Bounded runtime details for diagnostics; all strings are NUL-terminated. */
typedef struct urr_graphics_info {
    char egl_vendor[128];
    char egl_version[128];
    char gl_vendor[128];
    char gl_renderer[256];
    char gl_version[256];
    char glsl_version[128];
    char drm_device[128];
    char mode_name[32];
    uint32_t connector_id;
    uint32_t mode_width;
    uint32_t mode_height;
} urr_graphics_info;

/*
 * One composited layer, bottom-to-top order. (x, y, width, height) is the
 * destination rectangle in output pixels, already scaled by the compositor.
 * rotation is a clockwise quarter-turn of the texture inside that rectangle.
 */
typedef struct urr_layer {
    uint64_t buffer_handle;
    double x;
    double y;
    double width;
    double height;
    uint32_t rotation; /* 0, 90, 180, or 270 */
    float alpha;       /* 0.0 .. 1.0 */
} urr_layer;

/* Offscreen renderer with an RGBA target of the given size. */
urr_renderer *urr_create_offscreen(uint32_t width, uint32_t height);

/*
 * KMS renderer. device_path may be NULL to probe /dev/dri/card0..7 for the
 * first card with a connected output. The output mode is the connector's
 * preferred mode. Needs DRM master rights to scan out.
 */
urr_renderer *urr_create_kms(const char *device_path);

void urr_destroy(urr_renderer *renderer);

/* Thread-local message describing the most recent failure on this thread. */
const char *urr_last_error(void);

int urr_get_info(const urr_renderer *renderer, urr_info *info);

/* Query the active EGL/GL implementation and selected KMS output, if any. */
int urr_get_graphics_info(urr_renderer *renderer, urr_graphics_info *info);

/*
 * Upload or replace the texture for buffer_handle. stride is the number of
 * bytes per source row and must be at least width * 4. data_bytes is the
 * size of the pixels buffer and must cover all rows. Textures keep straight
 * (non-premultiplied) alpha; X formats are always treated as opaque.
 * Returns 0 on success, -1 on failure (see urr_last_error).
 */
int urr_texture_upload(urr_renderer *renderer, uint64_t buffer_handle,
                       uint32_t width, uint32_t height, uint32_t format,
                       size_t stride, const void *pixels, size_t data_bytes);

/* Returns 0 on success and writes 1 to removed when a texture existed. */
int urr_texture_remove(urr_renderer *renderer, uint64_t buffer_handle,
                       uint32_t *removed);

/*
 * Composite layers (bottom-to-top) over a cleared background and present the
 * result. Layers whose buffer has no texture are skipped and not counted in
 * drawn. For KMS this also queues a page flip and waits for it to complete.
 */
int urr_render_frame(urr_renderer *renderer, const urr_layer *layers,
                     size_t count, size_t *drawn);

/*
 * Copy the offscreen target as tightly packed RGBA rows, top row first.
 * dst_bytes must be at least width * height * 4. Offscreen backend only.
 */
int urr_read_pixels(urr_renderer *renderer, void *dst, size_t dst_bytes);

#ifdef __cplusplus
}
#endif

#endif
