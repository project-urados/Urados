#ifndef UR_COMPOSITOR_H
#define UR_COMPOSITOR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define URC_MAX_PLANE_FORMATS 8u

enum urc_path {
    URC_PATH_HARDWARE = 0,
    URC_PATH_GPU = 1,
    URC_PATH_UNAVAILABLE = 2,
    URC_PATH_CPU = 3
};

typedef struct urc_plane {
    uint32_t plane_id;
    uint32_t formats[URC_MAX_PLANE_FORMATS];
    uint32_t format_count;
    uint32_t rotation_mask; /* bit 0=0, bit 1=90, bit 2=180, bit 3=270 */
    float min_scale;
    float max_scale;
    int32_t min_z;
    int32_t max_z;
    uint32_t blending;
} urc_plane;

typedef struct urc_surface {
    uint64_t surface_id;
    uint64_t buffer_handle;
    int32_t width;
    int32_t height;
    int32_t z;
    uint32_t format; /* FourCC encoded as four ASCII bytes */
    double x;
    double y;
    double scale_x;
    double scale_y;
    float alpha;
    uint32_t rotation; /* 0, 90, 180, or 270 degrees */
    uint32_t opaque;
} urc_surface;

typedef struct urc_plan_entry {
    uint64_t surface_id;
    uint64_t buffer_handle;
    uint32_t plane_id; /* zero for GPU/CPU/unavailable paths */
    int32_t z;
    uint32_t path; /* enum urc_path */
    uint32_t rotation;
    double x;
    double y;
    double width;
    double height;
} urc_plan_entry;

typedef struct urc_compositor urc_compositor;

/* Return NULL and set errno on invalid input or allocation failure. */
urc_compositor *urc_create(const urc_plane *planes, size_t plane_count,
                           uint32_t gpu_available);
void urc_destroy(urc_compositor *compositor);

/* Return 0 on success, -1 on invalid input/allocation failure. */
int urc_submit(urc_compositor *compositor, const urc_surface *surface);
/* Return 0 on success; writes 1/0 to removed when present/absent. */
int urc_remove(urc_compositor *compositor, uint64_t surface_id,
               uint32_t *removed);
size_t urc_surface_count(const urc_compositor *compositor);

/*
 * Produce a bottom-to-top frame plan. On success, out_count is set to the
 * number of entries. If capacity is too small, returns -2 without writing
 * entries and reports the required capacity in out_count.
 */
int urc_build_plan(const urc_compositor *compositor, urc_plan_entry *entries,
                   size_t capacity, size_t *out_count);

/* Compute output bounds for a translated/scaled quarter-turn transform. */
int urc_transform_bounds(int32_t width, int32_t height, double scale_x,
                         double scale_y, uint32_t rotation, double *out_width,
                         double *out_height);

#ifdef __cplusplus
}
#endif

#endif
