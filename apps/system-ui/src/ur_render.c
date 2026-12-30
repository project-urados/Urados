#define _POSIX_C_SOURCE 200809L
#include "ur_render.h"

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define URR_MAX_KMS_CARDS 8

typedef struct urr_texture {
    uint64_t handle;
    uint32_t width;
    uint32_t height;
    uint8_t *pixels; /* tightly packed RGBA, top row first */
} urr_texture;

struct urr_renderer {
    uint32_t backend;
    uint32_t width;
    uint32_t height;
    uint64_t frames;
    uint8_t *framebuffer;
    size_t framebuffer_bytes;
    urr_texture *textures;
    size_t texture_count;
    size_t texture_capacity;
    int drm_fd;
    char drm_device_path[128];
    uint32_t connector_id;
    uint32_t crtc_id;
    drmModeModeInfo mode;
    uint32_t fb_id;
    struct drm_mode_create_dumb dumb;
    void *dumb_map;
    int modeset_done;
};

static _Thread_local char g_error[256];

static void set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_error, sizeof(g_error), fmt, ap);
    va_end(ap);
}

const char *urr_last_error(void)
{
    return g_error;
}

static int valid_dimensions(uint32_t width, uint32_t height)
{
    return width > 0 && height > 0 && width <= URR_MAX_DIMENSION &&
           height <= URR_MAX_DIMENSION;
}

static int valid_rotation(uint32_t rotation)
{
    return rotation == 0 || rotation == 90 || rotation == 180 || rotation == 270;
}

static int supported_format(uint32_t format)
{
    return format == URR_FORMAT_XR24 || format == URR_FORMAT_AR24 ||
           format == URR_FORMAT_XB24 || format == URR_FORMAT_AB24;
}

static void free_textures(urr_renderer *renderer)
{
    for (size_t index = 0; index < renderer->texture_count; index++)
        free(renderer->textures[index].pixels);
    free(renderer->textures);
    renderer->textures = NULL;
    renderer->texture_count = 0;
    renderer->texture_capacity = 0;
}

static urr_texture *find_texture(urr_renderer *renderer, uint64_t handle)
{
    for (size_t index = 0; index < renderer->texture_count; index++)
        if (renderer->textures[index].handle == handle)
            return &renderer->textures[index];
    return NULL;
}

static urr_texture *get_texture(urr_renderer *renderer, uint64_t handle)
{
    urr_texture *texture = find_texture(renderer, handle);
    if (texture) return texture;
    if (renderer->texture_count == renderer->texture_capacity) {
        size_t capacity = renderer->texture_capacity ? renderer->texture_capacity * 2 : 16;
        urr_texture *grown = realloc(renderer->textures, capacity * sizeof(*grown));
        if (!grown) {
            set_error("out of memory growing texture table");
            return NULL;
        }
        renderer->textures = grown;
        renderer->texture_capacity = capacity;
    }
    texture = &renderer->textures[renderer->texture_count++];
    memset(texture, 0, sizeof(*texture));
    texture->handle = handle;
    return texture;
}

static int allocate_framebuffer(urr_renderer *renderer, uint32_t width, uint32_t height)
{
    size_t pixels;
    if (__builtin_mul_overflow((size_t)width, (size_t)height, &pixels) ||
        __builtin_mul_overflow(pixels, (size_t)4, &renderer->framebuffer_bytes)) {
        set_error("framebuffer size overflow");
        return -1;
    }
    renderer->framebuffer = calloc(1, renderer->framebuffer_bytes);
    if (!renderer->framebuffer) {
        set_error("out of memory allocating framebuffer");
        return -1;
    }
    for (size_t index = 0; index < pixels; index++)
        renderer->framebuffer[index * 4 + 3] = 255;
    return 0;
}

static urr_renderer *new_renderer(uint32_t backend, uint32_t width, uint32_t height)
{
    urr_renderer *renderer = calloc(1, sizeof(*renderer));
    if (!renderer) {
        set_error("out of memory allocating renderer");
        return NULL;
    }
    renderer->backend = backend;
    renderer->width = width;
    renderer->height = height;
    renderer->drm_fd = -1;
    if (allocate_framebuffer(renderer, width, height) != 0) {
        free(renderer);
        return NULL;
    }
    return renderer;
}

urr_renderer *urr_create_offscreen(uint32_t width, uint32_t height)
{
    if (!valid_dimensions(width, height)) {
        set_error("offscreen size must be 1..%u per side", URR_MAX_DIMENSION);
        return NULL;
    }
    return new_renderer(URR_BACKEND_OFFSCREEN, width, height);
}

static int find_crtc(int fd, drmModeRes *resources, drmModeConnector *connector,
                     uint32_t *crtc_id)
{
    drmModeEncoder *encoder = NULL;
    if (connector->encoder_id)
        encoder = drmModeGetEncoder(fd, connector->encoder_id);
    if (encoder) {
        *crtc_id = encoder->crtc_id;
        drmModeFreeEncoder(encoder);
        if (*crtc_id) return 0;
    }
    for (int index = 0; index < connector->count_encoders; index++) {
        encoder = drmModeGetEncoder(fd, connector->encoders[index]);
        if (!encoder) continue;
        for (int crtc = 0; crtc < resources->count_crtcs; crtc++) {
            if (encoder->possible_crtcs & (1u << crtc)) {
                *crtc_id = resources->crtcs[crtc];
                drmModeFreeEncoder(encoder);
                return 0;
            }
        }
        drmModeFreeEncoder(encoder);
    }
    return -1;
}

static int setup_kms(urr_renderer *renderer, const char *device_path)
{
    drmModeRes *resources = NULL;
    drmModeConnector *selected = NULL;
    const char *path = device_path;
    char candidate[64];

    for (int card = 0; card < URR_MAX_KMS_CARDS && !selected; card++) {
        if (!path) {
            snprintf(candidate, sizeof(candidate), "/dev/dri/card%d", card);
            path = candidate;
        }
        renderer->drm_fd = open(path, O_RDWR | O_CLOEXEC);
        if (renderer->drm_fd < 0) {
            if (device_path) break;
            path = NULL;
            continue;
        }
        if (drmSetMaster(renderer->drm_fd) != 0 && errno != EBUSY) {
            close(renderer->drm_fd);
            renderer->drm_fd = -1;
            if (device_path) break;
            path = NULL;
            continue;
        }
        resources = drmModeGetResources(renderer->drm_fd);
        if (!resources) {
            close(renderer->drm_fd);
            renderer->drm_fd = -1;
            if (device_path) break;
            path = NULL;
            continue;
        }
        for (int index = 0; index < resources->count_connectors; index++) {
            drmModeConnector *connector = drmModeGetConnector(
                renderer->drm_fd, resources->connectors[index]);
            if (!connector) continue;
            if (connector->connection == DRM_MODE_CONNECTED && connector->count_modes > 0) {
                selected = connector;
                break;
            }
            drmModeFreeConnector(connector);
        }
        if (!selected) {
            drmModeFreeResources(resources);
            resources = NULL;
            close(renderer->drm_fd);
            renderer->drm_fd = -1;
            if (device_path) break;
            path = NULL;
        }
    }
    if (!selected || !resources) {
        set_error("no connected DRM/KMS output found");
        return -1;
    }
    if (find_crtc(renderer->drm_fd, resources, selected, &renderer->crtc_id) != 0) {
        set_error("no usable DRM CRTC for connector %u", selected->connector_id);
        drmModeFreeConnector(selected);
        drmModeFreeResources(resources);
        return -1;
    }
    renderer->connector_id = selected->connector_id;
    renderer->mode = selected->modes[0];
    for (int index = 0; index < selected->count_modes; index++)
        if (selected->modes[index].type & DRM_MODE_TYPE_PREFERRED)
            renderer->mode = selected->modes[index];
    renderer->width = renderer->mode.hdisplay;
    renderer->height = renderer->mode.vdisplay;
    free(renderer->framebuffer);
    renderer->framebuffer = NULL;
    if (allocate_framebuffer(renderer, renderer->width, renderer->height) != 0) {
        drmModeFreeConnector(selected);
        drmModeFreeResources(resources);
        return -1;
    }
    snprintf(renderer->drm_device_path, sizeof(renderer->drm_device_path), "%s", path);

    memset(&renderer->dumb, 0, sizeof(renderer->dumb));
    renderer->dumb.width = renderer->width;
    renderer->dumb.height = renderer->height;
    renderer->dumb.bpp = 32;
    if (ioctl(renderer->drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &renderer->dumb) != 0)
        goto fail_kms;
    if (drmModeAddFB(renderer->drm_fd, renderer->width, renderer->height, 24, 32,
                     renderer->dumb.pitch, renderer->dumb.handle, &renderer->fb_id) != 0)
        goto fail_kms;
    {
        struct drm_mode_map_dumb map = { .handle = renderer->dumb.handle };
        if (ioctl(renderer->drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0)
            goto fail_kms;
        renderer->dumb_map = mmap(NULL, renderer->dumb.size, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, renderer->drm_fd, map.offset);
        if (renderer->dumb_map == MAP_FAILED) {
            renderer->dumb_map = NULL;
            goto fail_kms;
        }
    }
    drmModeFreeConnector(selected);
    drmModeFreeResources(resources);
    return 0;

fail_kms:
    if (renderer->fb_id) drmModeRmFB(renderer->drm_fd, renderer->fb_id);
    if (renderer->dumb.handle)
        ioctl(renderer->drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &renderer->dumb);
    drmModeFreeConnector(selected);
    drmModeFreeResources(resources);
    set_error("failed to create DRM dumb scanout buffer: %s", strerror(errno));
    return -1;
}

urr_renderer *urr_create_kms(const char *device_path)
{
    urr_renderer *renderer = new_renderer(URR_BACKEND_KMS, 1, 1);
    if (!renderer) return NULL;
    if (setup_kms(renderer, device_path) != 0) {
        urr_destroy(renderer);
        return NULL;
    }
    return renderer;
}

void urr_destroy(urr_renderer *renderer)
{
    if (!renderer) return;
    if (renderer->dumb_map)
        munmap(renderer->dumb_map, renderer->dumb.size);
    if (renderer->drm_fd >= 0) {
        if (renderer->fb_id) drmModeRmFB(renderer->drm_fd, renderer->fb_id);
        if (renderer->dumb.handle)
            ioctl(renderer->drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &renderer->dumb);
        drmDropMaster(renderer->drm_fd);
        close(renderer->drm_fd);
    }
    free_textures(renderer);
    free(renderer->framebuffer);
    free(renderer);
}

int urr_get_info(const urr_renderer *renderer, urr_info *info)
{
    if (!renderer || !info) {
        set_error("invalid info arguments");
        return -1;
    }
    info->backend = renderer->backend;
    info->width = renderer->width;
    info->height = renderer->height;
    info->frames = renderer->frames;
    info->texture_count = renderer->texture_count;
    return 0;
}

int urr_get_graphics_info(urr_renderer *renderer, urr_graphics_info *info)
{
    if (!renderer || !info) {
        set_error("invalid graphics info arguments");
        return -1;
    }
    memset(info, 0, sizeof(*info));
    if (renderer->backend == URR_BACKEND_KMS) {
        snprintf(info->drm_device, sizeof(info->drm_device), "%s", renderer->drm_device_path);
        snprintf(info->mode_name, sizeof(info->mode_name), "%s", renderer->mode.name);
        info->connector_id = renderer->connector_id;
        info->mode_width = renderer->mode.hdisplay;
        info->mode_height = renderer->mode.vdisplay;
    }
    return 0;
}

int urr_texture_upload(urr_renderer *renderer, uint64_t buffer_handle,
                       uint32_t width, uint32_t height, uint32_t format,
                       size_t stride, const void *pixels, size_t data_bytes)
{
    urr_texture *texture;
    size_t row_bytes;
    size_t bytes;
    if (!renderer || !pixels || !valid_dimensions(width, height) || !supported_format(format)) {
        set_error("invalid texture arguments");
        return -1;
    }
    row_bytes = (size_t)width * 4;
    if (stride < row_bytes || __builtin_mul_overflow(stride, (size_t)height, &bytes) ||
        data_bytes < bytes) {
        set_error("texture data is too small for stride and dimensions");
        return -1;
    }
    texture = get_texture(renderer, buffer_handle);
    if (!texture) return -1;
    uint8_t *copy = malloc((size_t)width * height * 4);
    if (!copy) {
        set_error("out of memory uploading texture");
        return -1;
    }
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *source = (const uint8_t *)pixels + (size_t)y * stride;
        uint8_t *destination = copy + (size_t)y * row_bytes;
        for (uint32_t x = 0; x < width; x++) {
            const uint8_t *pixel = source + (size_t)x * 4;
            uint8_t *out = destination + (size_t)x * 4;
            if (format == URR_FORMAT_XR24 || format == URR_FORMAT_AR24) {
                out[0] = pixel[2]; out[1] = pixel[1]; out[2] = pixel[0]; out[3] = pixel[3];
            } else {
                out[0] = pixel[0]; out[1] = pixel[1]; out[2] = pixel[2]; out[3] = pixel[3];
            }
            if (format == URR_FORMAT_XR24 || format == URR_FORMAT_XB24) out[3] = 255;
        }
    }
    free(texture->pixels);
    texture->pixels = copy;
    texture->width = width;
    texture->height = height;
    return 0;
}

int urr_texture_remove(urr_renderer *renderer, uint64_t buffer_handle, uint32_t *removed)
{
    if (!renderer || !removed) {
        set_error("invalid texture removal arguments");
        return -1;
    }
    for (size_t index = 0; index < renderer->texture_count; index++) {
        if (renderer->textures[index].handle != buffer_handle) continue;
        free(renderer->textures[index].pixels);
        renderer->textures[index] = renderer->textures[--renderer->texture_count];
        *removed = 1;
        return 0;
    }
    *removed = 0;
    return 0;
}

static uint8_t blend_channel(uint8_t source, uint8_t destination, unsigned alpha)
{
    return (uint8_t)((source * alpha + destination * (255u - alpha) + 127u) / 255u);
}

static int blend_layer(urr_renderer *renderer, const urr_layer *layer, const urr_texture *texture)
{
    int left = (int)floor(layer->x);
    int top = (int)floor(layer->y);
    int right = (int)ceil(layer->x + layer->width);
    int bottom = (int)ceil(layer->y + layer->height);
    unsigned layer_alpha;
    if (layer->width <= 0 || layer->height <= 0) return 0;
    if (!valid_rotation(layer->rotation) || layer->alpha < 0.0f || layer->alpha > 1.0f) {
        set_error("invalid layer rotation or alpha");
        return -1;
    }
    layer_alpha = (unsigned)lroundf(layer->alpha * 255.0f);
    if (right <= 0 || bottom <= 0 || left >= (int)renderer->width || top >= (int)renderer->height)
        return 0;
    for (int y = top < 0 ? 0 : top; y < bottom && y < (int)renderer->height; y++) {
        for (int x = left < 0 ? 0 : left; x < right && x < (int)renderer->width; x++) {
            double u = ((double)x + 0.5 - layer->x) / layer->width;
            double v = ((double)y + 0.5 - layer->y) / layer->height;
            double tx, ty;
            uint32_t sx, sy;
            uint8_t *destination;
            const uint8_t *source;
            unsigned alpha;
            if (layer->rotation == 0) { tx = u; ty = v; }
            else if (layer->rotation == 90) { tx = v; ty = 1.0 - u; }
            else if (layer->rotation == 180) { tx = 1.0 - u; ty = 1.0 - v; }
            else { tx = 1.0 - v; ty = u; }
            sx = (uint32_t)fmin(fmax(tx * texture->width, 0), texture->width - 1);
            sy = (uint32_t)fmin(fmax(ty * texture->height, 0), texture->height - 1);
            source = texture->pixels + ((size_t)sy * texture->width + sx) * 4;
            destination = renderer->framebuffer + ((size_t)y * renderer->width + x) * 4;
            alpha = (unsigned)source[3] * layer_alpha / 255u;
            destination[0] = blend_channel(source[0], destination[0], alpha);
            destination[1] = blend_channel(source[1], destination[1], alpha);
            destination[2] = blend_channel(source[2], destination[2], alpha);
            destination[3] = 255;
        }
    }
    return 1;
}

static int present_kms(urr_renderer *renderer)
{
    uint8_t *destination = renderer->dumb_map;
    for (uint32_t y = 0; y < renderer->height; y++) {
        uint32_t *row = (uint32_t *)(destination + (size_t)y * renderer->dumb.pitch);
        for (uint32_t x = 0; x < renderer->width; x++) {
            const uint8_t *pixel = renderer->framebuffer + ((size_t)y * renderer->width + x) * 4;
            row[x] = (uint32_t)pixel[2] | ((uint32_t)pixel[1] << 8) |
                     ((uint32_t)pixel[0] << 16);
        }
    }
    if (!renderer->modeset_done) {
        if (drmModeSetCrtc(renderer->drm_fd, renderer->crtc_id, renderer->fb_id,
                           0, 0, &renderer->connector_id, 1, &renderer->mode) != 0) {
            set_error("drmModeSetCrtc failed: %s", strerror(errno));
            return -1;
        }
        renderer->modeset_done = 1;
    }
    return 0;
}

int urr_render_frame(urr_renderer *renderer, const urr_layer *layers,
                     size_t count, size_t *drawn)
{
    if (!renderer || !drawn || (count && !layers)) {
        set_error("invalid render arguments");
        return -1;
    }
    memset(renderer->framebuffer, 0, renderer->framebuffer_bytes);
    for (size_t index = 0; index < (size_t)renderer->width * renderer->height; index++)
        renderer->framebuffer[index * 4 + 3] = 255;
    *drawn = 0;
    for (size_t index = 0; index < count; index++) {
        if (!valid_rotation(layers[index].rotation) ||
            layers[index].alpha < 0.0f || layers[index].alpha > 1.0f) {
            set_error("invalid layer rotation or alpha");
            return -1;
        }
        urr_texture *texture = find_texture(renderer, layers[index].buffer_handle);
        if (!texture) continue;
        int result = blend_layer(renderer, &layers[index], texture);
        if (result < 0) return -1;
        if (result > 0) (*drawn)++;
    }
    if (renderer->backend == URR_BACKEND_KMS && present_kms(renderer) != 0)
        return -1;
    renderer->frames++;
    return 0;
}

int urr_read_pixels(urr_renderer *renderer, void *dst, size_t dst_bytes)
{
    if (!renderer || !dst || renderer->backend != URR_BACKEND_OFFSCREEN) {
        set_error("pixel readback is available only for offscreen rendering");
        return -1;
    }
    if (dst_bytes < renderer->framebuffer_bytes) {
        set_error("pixel readback buffer is too small");
        return -1;
    }
    memcpy(dst, renderer->framebuffer, renderer->framebuffer_bytes);
    return 0;
}
