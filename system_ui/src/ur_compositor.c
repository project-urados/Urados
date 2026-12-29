#include "ur_compositor.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct surface_record {
    urc_surface surface;
    uint64_t sequence;
} surface_record;

struct urc_compositor {
    urc_plane *planes;
    size_t plane_count;
    uint32_t gpu_available;
    surface_record *surfaces;
    size_t surface_count;
    size_t surface_capacity;
    uint64_t next_sequence;
};

static int valid_rotation(uint32_t rotation)
{
    return rotation == 0 || rotation == 90 || rotation == 180 || rotation == 270;
}

static uint32_t rotation_bit(uint32_t rotation)
{
    switch (rotation) {
    case 0: return 1u;
    case 90: return 2u;
    case 180: return 4u;
    case 270: return 8u;
    default: return 0u;
    }
}

static int valid_surface(const urc_surface *surface)
{
    return surface && surface->surface_id != 0 && surface->width > 0 &&
           surface->height > 0 && surface->format != 0 &&
           isfinite(surface->x) && isfinite(surface->y) &&
           isfinite(surface->scale_x) && isfinite(surface->scale_y) &&
           surface->scale_x > 0.0 && surface->scale_y > 0.0 &&
           isfinite(surface->alpha) && surface->alpha >= 0.0f &&
           surface->alpha <= 1.0f && valid_rotation(surface->rotation) &&
           surface->opaque <= 1u;
}

static int valid_plane(const urc_plane *plane)
{
    uint32_t valid_mask = 0x0fu;
    return plane && plane->plane_id != 0 && plane->format_count > 0 &&
           plane->format_count <= URC_MAX_PLANE_FORMATS &&
           (plane->rotation_mask & valid_mask) != 0 &&
           (plane->rotation_mask & ~valid_mask) == 0 &&
           isfinite(plane->min_scale) && isfinite(plane->max_scale) &&
           plane->min_scale > 0.0f && plane->max_scale >= plane->min_scale &&
           plane->min_z <= plane->max_z && plane->blending <= 1u;
}

urc_compositor *urc_create(const urc_plane *planes, size_t plane_count,
                           uint32_t gpu_available)
{
    urc_compositor *compositor;
    size_t i, j;

    if ((plane_count && !planes) || gpu_available > 1u) {
        errno = EINVAL;
        return NULL;
    }
    for (i = 0; i < plane_count; i++) {
        if (!valid_plane(&planes[i])) {
            errno = EINVAL;
            return NULL;
        }
        for (j = 0; j < i; j++) {
            if (planes[i].plane_id == planes[j].plane_id) {
                errno = EINVAL;
                return NULL;
            }
        }
    }

    compositor = calloc(1, sizeof(*compositor));
    if (!compositor)
        return NULL;
    if (plane_count) {
        compositor->planes = malloc(plane_count * sizeof(*compositor->planes));
        if (!compositor->planes) {
            free(compositor);
            return NULL;
        }
        memcpy(compositor->planes, planes, plane_count * sizeof(*planes));
    }
    compositor->plane_count = plane_count;
    compositor->gpu_available = gpu_available;
    return compositor;
}

void urc_destroy(urc_compositor *compositor)
{
    if (!compositor)
        return;
    free(compositor->surfaces);
    free(compositor->planes);
    free(compositor);
}

static size_t find_surface(const urc_compositor *compositor, uint64_t surface_id)
{
    size_t i;
    for (i = 0; i < compositor->surface_count; i++) {
        if (compositor->surfaces[i].surface.surface_id == surface_id)
            return i;
    }
    return compositor->surface_count;
}

int urc_submit(urc_compositor *compositor, const urc_surface *surface)
{
    size_t index;
    surface_record *grown;

    if (!compositor || !valid_surface(surface)) {
        errno = EINVAL;
        return -1;
    }
    index = find_surface(compositor, surface->surface_id);
    if (index < compositor->surface_count) {
        compositor->surfaces[index].surface = *surface;
        return 0;
    }
    if (compositor->surface_count == compositor->surface_capacity) {
        size_t capacity = compositor->surface_capacity ? compositor->surface_capacity * 2 : 8;
        if (capacity < compositor->surface_capacity ||
            capacity > SIZE_MAX / sizeof(*compositor->surfaces)) {
            errno = EOVERFLOW;
            return -1;
        }
        grown = realloc(compositor->surfaces, capacity * sizeof(*compositor->surfaces));
        if (!grown)
            return -1;
        compositor->surfaces = grown;
        compositor->surface_capacity = capacity;
    }
    compositor->surfaces[compositor->surface_count].surface = *surface;
    compositor->surfaces[compositor->surface_count].sequence = compositor->next_sequence++;
    compositor->surface_count++;
    return 0;
}

int urc_remove(urc_compositor *compositor, uint64_t surface_id,
               uint32_t *removed)
{
    size_t index;
    if (!compositor || surface_id == 0 || !removed) {
        errno = EINVAL;
        return -1;
    }
    index = find_surface(compositor, surface_id);
    *removed = index < compositor->surface_count;
    if (*removed) {
        if (index + 1 < compositor->surface_count) {
            memmove(&compositor->surfaces[index], &compositor->surfaces[index + 1],
                    (compositor->surface_count - index - 1) * sizeof(*compositor->surfaces));
        }
        compositor->surface_count--;
    }
    return 0;
}

size_t urc_surface_count(const urc_compositor *compositor)
{
    return compositor ? compositor->surface_count : 0;
}

static int compare_records(const void *left, const void *right)
{
    const surface_record *a = *(const surface_record * const *)left;
    const surface_record *b = *(const surface_record * const *)right;
    if (a->surface.z < b->surface.z) return -1;
    if (a->surface.z > b->surface.z) return 1;
    if (a->sequence < b->sequence) return -1;
    if (a->sequence > b->sequence) return 1;
    return 0;
}

static int plane_supports(const urc_plane *plane, const urc_surface *surface)
{
    uint32_t i;
    int format_supported = 0;
    int needs_blending = !surface->opaque || surface->alpha < 1.0f;

    if (!(plane->rotation_mask & rotation_bit(surface->rotation)) ||
        surface->z < plane->min_z || surface->z > plane->max_z ||
        surface->scale_x < plane->min_scale || surface->scale_x > plane->max_scale ||
        surface->scale_y < plane->min_scale || surface->scale_y > plane->max_scale ||
        (needs_blending && !plane->blending))
        return 0;
    for (i = 0; i < plane->format_count; i++) {
        if (plane->formats[i] == surface->format) {
            format_supported = 1;
            break;
        }
    }
    return format_supported;
}

int urc_transform_bounds(int32_t width, int32_t height, double scale_x,
                         double scale_y, uint32_t rotation, double *out_width,
                         double *out_height)
{
    double result_width, result_height;
    if (width <= 0 || height <= 0 || !isfinite(scale_x) || !isfinite(scale_y) ||
        scale_x <= 0.0 || scale_y <= 0.0 || !valid_rotation(rotation) ||
        !out_width || !out_height) {
        errno = EINVAL;
        return -1;
    }
    result_width = (double)width * scale_x;
    result_height = (double)height * scale_y;
    if (!isfinite(result_width) || !isfinite(result_height)) {
        errno = ERANGE;
        return -1;
    }
    if (rotation == 90 || rotation == 270) {
        double swap = result_width;
        result_width = result_height;
        result_height = swap;
    }
    *out_width = result_width;
    *out_height = result_height;
    return 0;
}

int urc_build_plan(const urc_compositor *compositor, urc_plan_entry *entries,
                   size_t capacity, size_t *out_count)
{
    surface_record **ordered = NULL;
    unsigned char *used_planes = NULL;
    size_t i, j, count;

    if (!compositor || !out_count) {
        errno = EINVAL;
        return -1;
    }
    count = compositor->surface_count;
    *out_count = count;
    if (capacity < count || (count && !entries))
        return -2;
    if (!count)
        return 0;

    ordered = malloc(count * sizeof(*ordered));
    if (!ordered)
        return -1;
    if (compositor->plane_count) {
        used_planes = calloc(compositor->plane_count, sizeof(*used_planes));
        if (!used_planes) {
            free(ordered);
            return -1;
        }
    }
    for (i = 0; i < count; i++)
        ordered[i] = &compositor->surfaces[i];
    qsort(ordered, count, sizeof(*ordered), compare_records);

    for (i = 0; i < count; i++) {
        const urc_surface *surface = &ordered[i]->surface;
        const urc_plane *selected = NULL;
        double width, height;
        urc_plan_entry *entry = &entries[i];

        for (j = 0; j < compositor->plane_count; j++) {
            if (!used_planes[j] && plane_supports(&compositor->planes[j], surface)) {
                selected = &compositor->planes[j];
                used_planes[j] = 1;
                break;
            }
        }
        if (urc_transform_bounds(surface->width, surface->height,
                                 surface->scale_x, surface->scale_y,
                                 surface->rotation, &width, &height) != 0) {
            free(used_planes);
            free(ordered);
            return -1;
        }
        entry->surface_id = surface->surface_id;
        entry->buffer_handle = surface->buffer_handle;
        entry->plane_id = selected ? selected->plane_id : 0;
        entry->z = surface->z;
        entry->path = selected ? URC_PATH_HARDWARE :
                      compositor->gpu_available ? URC_PATH_GPU : URC_PATH_UNAVAILABLE;
        entry->rotation = surface->rotation;
        entry->x = surface->x;
        entry->y = surface->y;
        entry->width = width;
        entry->height = height;
    }
    free(used_planes);
    free(ordered);
    return 0;
}
