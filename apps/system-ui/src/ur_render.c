#define _POSIX_C_SOURCE 200809L
#include "ur_render.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define URR_FLIP_TIMEOUT_MS 1000
#define URR_MAX_KMS_CARDS 8

static _Thread_local char g_error[256];

static void set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_error, sizeof(g_error), fmt, ap);
    va_end(ap);
}

static void set_egl_error(const char *operation)
{
    set_error("%s failed: EGL error 0x%04x", operation, (unsigned)eglGetError());
}

const char *urr_last_error(void)
{
    return g_error;
}

/* ------------------------------------------------------------------------ */
/* Renderer state                                                           */
/* ------------------------------------------------------------------------ */

typedef struct urr_texture {
    uint64_t handle;
    GLuint id;
    uint32_t width;
    uint32_t height;
} urr_texture;

struct urr_renderer {
    uint32_t backend;
    uint32_t width;
    uint32_t height;
    uint64_t frames;

    EGLDisplay display;
    EGLContext context;
    EGLSurface surface; /* EGL_NO_SURFACE for the offscreen backend */

    GLuint program;
    GLint uniform_tex;
    GLint uniform_alpha;
    GLuint target_texture; /* offscreen only */
    GLuint fbo;            /* offscreen only */

    urr_texture *textures;
    size_t texture_count;
    size_t texture_capacity;
    uint8_t *convert_buffer;
    size_t convert_capacity;

    /* KMS only. */
    int drm_fd;
    char drm_device_path[128];
    uint32_t connector_id;
    uint32_t crtc_id;
    drmModeModeInfo mode;
    struct gbm_device *gbm;
    struct gbm_surface *gbm_surface;
    struct gbm_bo *front_bo;
    uint32_t front_fb;
    int modeset_done;
    volatile int flip_done;
};

static urr_renderer *new_renderer(uint32_t backend, uint32_t width, uint32_t height)
{
    urr_renderer *r = calloc(1, sizeof(*r));
    if (!r) {
        set_error("out of memory");
        return NULL;
    }
    r->backend = backend;
    r->width = width;
    r->height = height;
    r->display = EGL_NO_DISPLAY;
    r->context = EGL_NO_CONTEXT;
    r->surface = EGL_NO_SURFACE;
    r->drm_fd = -1;
    return r;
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

static int is_supported_format(uint32_t format)
{
    return format == URR_FORMAT_XR24 || format == URR_FORMAT_AR24 ||
           format == URR_FORMAT_XB24 || format == URR_FORMAT_AB24;
}

/* ------------------------------------------------------------------------ */
/* EGL / GLES setup shared by both backends                                  */
/* ------------------------------------------------------------------------ */

static EGLDisplay get_platform_display(EGLenum platform, void *native)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay display;

    if (!get_display) {
        set_error("EGL_EXT_platform_base is not available");
        return EGL_NO_DISPLAY;
    }
    display = get_display(platform, native, NULL);
    if (display == EGL_NO_DISPLAY)
        set_egl_error("eglGetPlatformDisplayEXT");
    return display;
}

static const char *const VERTEX_SHADER =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main(void) {\n"
    "    v_uv = a_uv;\n"
    "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

static const char *const FRAGMENT_SHADER =
    "precision mediump float;\n"
    "uniform sampler2D u_tex;\n"
    "uniform float u_alpha;\n"
    "varying vec2 v_uv;\n"
    "void main(void) {\n"
    "    vec4 c = texture2D(u_tex, v_uv);\n"
    "    gl_FragColor = vec4(c.rgb, c.a * u_alpha);\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *source)
{
    GLint ok = 0;
    GLuint shader = glCreateShader(type);
    if (!shader)
        return 0;
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[200] = "";
        GLsizei length = 0;
        glGetShaderInfoLog(shader, sizeof(log), &length, log);
        set_error("shader compile failed: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

/*
 * EGL binds a context to one thread at a time. Callers (for example the IPC
 * server threads) are serialized by the Python layer, so each operation binds
 * the context, does its work and releases it again. Leaving it bound would
 * make the next thread's eglMakeCurrent fail with EGL_BAD_ACCESS.
 */
static int make_current(urr_renderer *r)
{
    if (!eglMakeCurrent(r->display, r->surface, r->surface, r->context)) {
        set_egl_error("eglMakeCurrent");
        return -1;
    }
    return 0;
}

static void release_current(urr_renderer *r)
{
    if (r->display != EGL_NO_DISPLAY)
        eglMakeCurrent(r->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

/* Create the EGL context, the shader program and fixed attribute locations. */
static int init_gl(urr_renderer *r, EGLConfig config)
{
    GLuint vs, fs;
    GLint linked = 0;
    const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};

    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        set_egl_error("eglBindAPI");
        return -1;
    }
    r->context = eglCreateContext(r->display, config, EGL_NO_CONTEXT, context_attributes);
    if (r->context == EGL_NO_CONTEXT) {
        set_egl_error("eglCreateContext");
        return -1;
    }
    if (make_current(r) != 0)
        return -1;

    vs = compile_shader(GL_VERTEX_SHADER, VERTEX_SHADER);
    fs = compile_shader(GL_FRAGMENT_SHADER, FRAGMENT_SHADER);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        if (!g_error[0]) set_error("shader creation failed");
        return -1;
    }
    r->program = glCreateProgram();
    glAttachShader(r->program, vs);
    glAttachShader(r->program, fs);
    glBindAttribLocation(r->program, 0, "a_pos");
    glBindAttribLocation(r->program, 1, "a_uv");
    glLinkProgram(r->program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    glGetProgramiv(r->program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[200] = "";
        GLsizei length = 0;
        glGetProgramInfoLog(r->program, sizeof(log), &length, log);
        set_error("program link failed: %s", log);
        return -1;
    }
    r->uniform_tex = glGetUniformLocation(r->program, "u_tex");
    r->uniform_alpha = glGetUniformLocation(r->program, "u_alpha");
    glUseProgram(r->program);
    glUniform1i(r->uniform_tex, 0);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_BLEND);
    return 0; /* Context stays current; the caller releases it when setup ends. */
}

/* Pick the first EGL config matching attributes whose visual is wanted_visual. */
static int choose_config(EGLDisplay display, const EGLint *attributes,
                         EGLint wanted_visual, EGLConfig *out)
{
    EGLConfig configs[64];
    EGLint count = 0;
    EGLint i;

    if (!eglChooseConfig(display, attributes, configs, 64, &count)) {
        set_egl_error("eglChooseConfig");
        return -1;
    }
    if (count <= 0) {
        set_error("no matching EGL config for GLES2 rendering");
        return -1;
    }
    if (!wanted_visual) {
        *out = configs[0];
        return 0;
    }
    for (i = 0; i < count; i++) {
        EGLint visual = 0;
        if (eglGetConfigAttrib(display, configs[i], EGL_NATIVE_VISUAL_ID, &visual) &&
            visual == wanted_visual) {
            *out = configs[i];
            return 0;
        }
    }
    set_error("no EGL config for native visual 0x%08x", (unsigned)wanted_visual);
    return -1;
}

/* ------------------------------------------------------------------------ */
/* Offscreen backend                                                        */
/* ------------------------------------------------------------------------ */

static int create_offscreen_target(urr_renderer *r)
{
    GLenum status;

    glGenTextures(1, &r->target_texture);
    glBindTexture(GL_TEXTURE_2D, r->target_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)r->width, (GLsizei)r->height,
                 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &r->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, r->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           r->target_texture, 0);
    status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        set_error("offscreen framebuffer incomplete: 0x%04x", (unsigned)status);
        return -1;
    }
    return 0;
}

urr_renderer *urr_create_offscreen(uint32_t width, uint32_t height)
{
    urr_renderer *r;
    EGLint major, minor;
    EGLint attributes[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE};
    EGLConfig config;

    if (!valid_dimensions(width, height)) {
        set_error("offscreen size must be 1..%u per side", URR_MAX_DIMENSION);
        return NULL;
    }
    r = new_renderer(URR_BACKEND_OFFSCREEN, width, height);
    if (!r)
        return NULL;

    r->display = get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY);
    if (r->display == EGL_NO_DISPLAY)
        goto fail;
    if (!eglInitialize(r->display, &major, &minor)) {
        set_egl_error("eglInitialize");
        goto fail;
    }
    if (choose_config(r->display, attributes, 0, &config) != 0)
        goto fail;
    if (init_gl(r, config) != 0)
        goto fail;
    if (create_offscreen_target(r) != 0)
        goto fail;
    glViewport(0, 0, (GLsizei)width, (GLsizei)height);
    release_current(r);
    return r;

fail:
    urr_destroy(r);
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* KMS backend                                                              */
/* ------------------------------------------------------------------------ */

/*
 * Open one DRM device and select its first connected output with a usable
 * mode and CRTC. On failure the file descriptor is closed.
 */
static int open_kms_output(urr_renderer *r, const char *path)
{
    int fd = open(path, O_RDWR | O_CLOEXEC);
    drmModeRes *res;
    int i, found = 0;

    if (fd < 0) {
        set_error("open %s: %s", path, strerror(errno));
        return -1;
    }
    res = drmModeGetResources(fd);
    if (!res) {
        set_error("drmModeGetResources(%s): %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    for (i = 0; i < res->count_connectors && !found; i++) {
        drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[i]);
        drmModeEncoder *enc = NULL;
        uint32_t crtc = 0;
        int m;

        if (!conn)
            continue;
        if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
            int preferred = 0;
            for (m = 0; m < conn->count_modes; m++) {
                if (conn->modes[m].type & DRM_MODE_TYPE_PREFERRED) {
                    preferred = m;
                    break;
                }
            }
            if (conn->encoder_id)
                enc = drmModeGetEncoder(fd, conn->encoder_id);
            if (enc && enc->crtc_id) {
                crtc = enc->crtc_id;
            } else {
                int e;
                for (e = 0; e < conn->count_encoders && !crtc; e++) {
                    drmModeEncoder *candidate = drmModeGetEncoder(fd, conn->encoders[e]);
                    int c;
                    if (!candidate)
                        continue;
                    for (c = 0; c < res->count_crtcs && !crtc; c++) {
                        if (candidate->possible_crtcs & (1u << c))
                            crtc = res->crtcs[c];
                    }
                    drmModeFreeEncoder(candidate);
                }
            }
            if (crtc) {
                r->drm_fd = fd;
                snprintf(r->drm_device_path, sizeof(r->drm_device_path), "%s", path);
                r->connector_id = conn->connector_id;
                r->crtc_id = crtc;
                r->mode = conn->modes[preferred];
                found = 1;
            }
        }
        if (enc)
            drmModeFreeEncoder(enc);
        drmModeFreeConnector(conn);
    }
    drmModeFreeResources(res);
    if (!found) {
        set_error("%s: no connected output with a usable mode", path);
        close(fd);
        return -1;
    }
    return 0;
}

static void flip_handler(int fd, unsigned int frame, unsigned int sec,
                         unsigned int usec, void *data)
{
    urr_renderer *r = data;
    (void)fd;
    (void)frame;
    (void)sec;
    (void)usec;
    r->flip_done = 1;
}

static int wait_for_flip(urr_renderer *r)
{
    while (!r->flip_done) {
        struct pollfd pfd;
        drmEventContext ctx;
        int rc;

        memset(&pfd, 0, sizeof(pfd));
        memset(&ctx, 0, sizeof(ctx));
        pfd.fd = r->drm_fd;
        pfd.events = POLLIN;
        rc = poll(&pfd, 1, URR_FLIP_TIMEOUT_MS);
        if (rc == 0) {
            set_error("timed out waiting for DRM page flip");
            return -1;
        }
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            set_error("poll(drm): %s", strerror(errno));
            return -1;
        }
        ctx.version = 2;
        ctx.page_flip_handler = flip_handler;
        if (drmHandleEvent(r->drm_fd, &ctx) != 0) {
            set_error("drmHandleEvent failed");
            return -1;
        }
    }
    return 0;
}

static void release_front_buffer(urr_renderer *r)
{
    if (r->front_bo) {
        if (r->front_fb)
            drmModeRmFB(r->drm_fd, r->front_fb);
        gbm_surface_release_buffer(r->gbm_surface, r->front_bo);
    }
    r->front_bo = NULL;
    r->front_fb = 0;
}

/* Hand the just-rendered GBM surface buffer to the display. */
static int kms_present(urr_renderer *r)
{
    struct gbm_bo *bo;
    uint32_t fb = 0;
    uint32_t handle, pitch;
    int rc;

    bo = gbm_surface_lock_front_buffer(r->gbm_surface);
    if (!bo) {
        set_error("gbm_surface_lock_front_buffer failed");
        return -1;
    }
    handle = gbm_bo_get_handle(bo).u32;
    pitch = gbm_bo_get_stride(bo);
    rc = drmModeAddFB(r->drm_fd, r->width, r->height, 24, 32, pitch, handle, &fb);
    if (rc) {
        set_error("drmModeAddFB: %s", strerror(-rc));
        gbm_surface_release_buffer(r->gbm_surface, bo);
        return -1;
    }
    if (!r->modeset_done) {
        rc = drmModeSetCrtc(r->drm_fd, r->crtc_id, fb, 0, 0,
                            &r->connector_id, 1, &r->mode);
        if (rc) {
            set_error("drmModeSetCrtc: %s", strerror(-rc));
            drmModeRmFB(r->drm_fd, fb);
            gbm_surface_release_buffer(r->gbm_surface, bo);
            return -1;
        }
        r->modeset_done = 1;
    } else {
        r->flip_done = 0;
        rc = drmModePageFlip(r->drm_fd, r->crtc_id, fb, DRM_MODE_PAGE_FLIP_EVENT, r);
        if (rc) {
            set_error("drmModePageFlip: %s", strerror(-rc));
            drmModeRmFB(r->drm_fd, fb);
            gbm_surface_release_buffer(r->gbm_surface, bo);
            return -1;
        }
        if (wait_for_flip(r) != 0) {
            drmModeRmFB(r->drm_fd, fb);
            gbm_surface_release_buffer(r->gbm_surface, bo);
            return -1;
        }
    }
    /* The previous buffer is no longer scanned out once the flip completed. */
    release_front_buffer(r);
    r->front_bo = bo;
    r->front_fb = fb;
    return 0;
}

static int init_kms_gl(urr_renderer *r)
{
    EGLint major, minor;
    EGLint attributes[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
        EGL_NONE};
    EGLConfig config;

    r->gbm = gbm_create_device(r->drm_fd);
    if (!r->gbm) {
        set_error("gbm_create_device failed");
        return -1;
    }
    r->gbm_surface = gbm_surface_create(r->gbm, r->width, r->height,
                                        GBM_FORMAT_XRGB8888,
                                        GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
    if (!r->gbm_surface) {
        set_error("gbm_surface_create(%ux%u) failed", r->width, r->height);
        return -1;
    }
    r->display = get_platform_display(EGL_PLATFORM_GBM_KHR, r->gbm);
    if (r->display == EGL_NO_DISPLAY)
        return -1;
    if (!eglInitialize(r->display, &major, &minor)) {
        set_egl_error("eglInitialize");
        return -1;
    }
    if (choose_config(r->display, attributes, GBM_FORMAT_XRGB8888, &config) != 0)
        return -1;
    r->surface = eglCreateWindowSurface(
        r->display, config, (EGLNativeWindowType)(uintptr_t)r->gbm_surface, NULL);
    if (r->surface == EGL_NO_SURFACE) {
        set_egl_error("eglCreateWindowSurface");
        return -1;
    }
    if (init_gl(r, config) != 0)
        return -1;
    glViewport(0, 0, (GLsizei)r->width, (GLsizei)r->height);
    release_current(r);
    return 0;
}

urr_renderer *urr_create_kms(const char *device_path)
{
    urr_renderer *r;
    int ok = -1;

    r = new_renderer(URR_BACKEND_KMS, 0, 0);
    if (!r)
        return NULL;

    if (device_path) {
        ok = open_kms_output(r, device_path);
    } else {
        char path[32];
        int i;
        for (i = 0; i < URR_MAX_KMS_CARDS && ok != 0; i++) {
            snprintf(path, sizeof(path), "/dev/dri/card%d", i);
            if (access(path, F_OK) != 0)
                continue;
            ok = open_kms_output(r, path);
        }
        if (ok != 0 && !g_error[0])
            set_error("no DRM device with a connected output found");
    }
    if (ok != 0)
        goto fail;

    /* Use the connector's mode size for the scanout buffer. */
    r->width = r->mode.hdisplay;
    r->height = r->mode.vdisplay;
    if (!valid_dimensions(r->width, r->height)) {
        set_error("unsupported output mode %ux%u", r->width, r->height);
        goto fail;
    }
    if (init_kms_gl(r) != 0)
        goto fail;
    return r;

fail:
    urr_destroy(r);
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* Common lifecycle                                                         */
/* ------------------------------------------------------------------------ */

void urr_destroy(urr_renderer *r)
{
    size_t i;

    if (!r)
        return;
    if (r->context != EGL_NO_CONTEXT && make_current(r) == 0) {
        for (i = 0; i < r->texture_count; i++)
            glDeleteTextures(1, &r->textures[i].id);
        if (r->fbo)
            glDeleteFramebuffers(1, &r->fbo);
        if (r->target_texture)
            glDeleteTextures(1, &r->target_texture);
        if (r->program)
            glDeleteProgram(r->program);
    }
    free(r->textures);
    free(r->convert_buffer);

    if (r->backend == URR_BACKEND_KMS) {
        if (r->modeset_done && r->drm_fd >= 0) {
            /* Blank the output on shutdown rather than leaving a stale scanout. */
            drmModeSetCrtc(r->drm_fd, r->crtc_id, 0, 0, 0, NULL, 0, NULL);
        }
        release_front_buffer(r);
    }
    if (r->display != EGL_NO_DISPLAY) {
        eglMakeCurrent(r->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (r->context != EGL_NO_CONTEXT)
            eglDestroyContext(r->display, r->context);
        if (r->surface != EGL_NO_SURFACE)
            eglDestroySurface(r->display, r->surface);
        eglTerminate(r->display);
    }
    if (r->gbm_surface)
        gbm_surface_destroy(r->gbm_surface);
    if (r->gbm)
        gbm_device_destroy(r->gbm);
    if (r->drm_fd >= 0)
        close(r->drm_fd);
    free(r);
}

int urr_get_info(const urr_renderer *r, urr_info *info)
{
    if (!r || !info) {
        set_error("invalid renderer or info pointer");
        return -1;
    }
    info->backend = r->backend;
    info->width = r->width;
    info->height = r->height;
    info->frames = r->frames;
    info->texture_count = r->texture_count;
    return 0;
}

static void copy_graphics_string(char *dst, size_t dst_size, const char *src)
{
    if (!dst_size)
        return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_size, "%s", src);
}

int urr_get_graphics_info(urr_renderer *r, urr_graphics_info *info)
{
    const GLubyte *value;

    if (!r || !info) {
        set_error("invalid renderer or graphics info pointer");
        return -1;
    }
    memset(info, 0, sizeof(*info));
    if (make_current(r) != 0)
        return -1;

    copy_graphics_string(info->egl_vendor, sizeof(info->egl_vendor),
                         eglQueryString(r->display, EGL_VENDOR));
    copy_graphics_string(info->egl_version, sizeof(info->egl_version),
                         eglQueryString(r->display, EGL_VERSION));
    value = glGetString(GL_VENDOR);
    copy_graphics_string(info->gl_vendor, sizeof(info->gl_vendor),
                         (const char *)value);
    value = glGetString(GL_RENDERER);
    copy_graphics_string(info->gl_renderer, sizeof(info->gl_renderer),
                         (const char *)value);
    value = glGetString(GL_VERSION);
    copy_graphics_string(info->gl_version, sizeof(info->gl_version),
                         (const char *)value);
    value = glGetString(GL_SHADING_LANGUAGE_VERSION);
    copy_graphics_string(info->glsl_version, sizeof(info->glsl_version),
                         (const char *)value);
    copy_graphics_string(info->drm_device, sizeof(info->drm_device),
                         r->drm_device_path);
    if (r->backend == URR_BACKEND_KMS) {
        info->connector_id = r->connector_id;
        info->mode_width = r->mode.hdisplay;
        info->mode_height = r->mode.vdisplay;
        copy_graphics_string(info->mode_name, sizeof(info->mode_name), r->mode.name);
    }
    release_current(r);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Textures                                                                 */
/* ------------------------------------------------------------------------ */

static urr_texture *find_texture(urr_renderer *r, uint64_t handle)
{
    size_t i;
    for (i = 0; i < r->texture_count; i++) {
        if (r->textures[i].handle == handle)
            return &r->textures[i];
    }
    return NULL;
}

/*
 * Convert a client row of pixels to tightly packed RGBA. Source byte order
 * follows the DRM fourcc: XR24/AR24 are B,G,R,x and XB24/AB24 are R,G,B,x.
 */
static void convert_rows(uint8_t *dst, const uint8_t *src, size_t stride,
                         uint32_t width, uint32_t height, uint32_t format)
{
    int bgr = (format == URR_FORMAT_XR24 || format == URR_FORMAT_AR24);
    int ignore_alpha = (format == URR_FORMAT_XR24 || format == URR_FORMAT_XB24);
    uint32_t x, y;

    for (y = 0; y < height; y++) {
        const uint8_t *in = src + (size_t)y * stride;
        uint8_t *out = dst + (size_t)y * width * 4u;
        for (x = 0; x < width; x++) {
            const uint8_t *p = in + (size_t)x * 4u;
            uint8_t *o = out + (size_t)x * 4u;
            o[0] = bgr ? p[2] : p[0];
            o[1] = p[1];
            o[2] = bgr ? p[0] : p[2];
            o[3] = ignore_alpha ? 0xffu : p[3];
        }
    }
}

int urr_texture_upload(urr_renderer *r, uint64_t buffer_handle, uint32_t width,
                       uint32_t height, uint32_t format, size_t stride,
                       const void *pixels, size_t data_bytes)
{
    size_t row_bytes, needed, last_row;
    urr_texture *texture;
    const uint8_t *src = pixels;

    if (!r || !pixels) {
        set_error("invalid renderer or pixel pointer");
        return -1;
    }
    if (!valid_dimensions(width, height)) {
        set_error("texture size must be 1..%u per side", URR_MAX_DIMENSION);
        return -1;
    }
    if (!is_supported_format(format)) {
        set_error("unsupported pixel format");
        return -1;
    }
    row_bytes = (size_t)width * 4u;
    if (stride < row_bytes || (size_t)height > SIZE_MAX / stride) {
        set_error("invalid stride");
        return -1;
    }
    last_row = (size_t)(height - 1) * stride;
    if (data_bytes < last_row + row_bytes) {
        set_error("pixel buffer too small for %ux%u", width, height);
        return -1;
    }

    needed = row_bytes * height;
    if (needed > r->convert_capacity) {
        uint8_t *grown = realloc(r->convert_buffer, needed);
        if (!grown) {
            set_error("out of memory for texture conversion");
            return -1;
        }
        r->convert_buffer = grown;
        r->convert_capacity = needed;
    }
    convert_rows(r->convert_buffer, src, stride, width, height, format);

    if (make_current(r) != 0)
        return -1;
    texture = find_texture(r, buffer_handle);
    if (!texture) {
        urr_texture *grown;
        GLuint id = 0;
        if (r->texture_count == r->texture_capacity) {
            size_t capacity = r->texture_capacity ? r->texture_capacity * 2 : 8;
            grown = realloc(r->textures, capacity * sizeof(*r->textures));
            if (!grown) {
                set_error("out of memory for texture table");
                return -1;
            }
            r->textures = grown;
            r->texture_capacity = capacity;
        }
        glGenTextures(1, &id);
        if (!id) {
            set_error("glGenTextures failed");
            return -1;
        }
        texture = &r->textures[r->texture_count++];
        texture->handle = buffer_handle;
        texture->id = id;
        texture->width = 0;
        texture->height = 0;
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        glBindTexture(GL_TEXTURE_2D, texture->id);
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (texture->width == width && texture->height == height) {
        /* Same size: update in place, avoiding a reallocation. */
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)width, (GLsizei)height,
                        GL_RGBA, GL_UNSIGNED_BYTE, r->convert_buffer);
    } else {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)width, (GLsizei)height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, r->convert_buffer);
        texture->width = width;
        texture->height = height;
    }
    {
        GLenum error = glGetError();
        if (error) {
            release_current(r);
            set_error("texture upload failed: GL error 0x%04x", (unsigned)error);
            return -1;
        }
    }
    release_current(r);
    return 0;
}

int urr_texture_remove(urr_renderer *r, uint64_t buffer_handle, uint32_t *removed)
{
    size_t i;

    if (!r || !removed) {
        set_error("invalid renderer or removed pointer");
        return -1;
    }
    *removed = 0;
    for (i = 0; i < r->texture_count; i++) {
        if (r->textures[i].handle != buffer_handle)
            continue;
        if (make_current(r) != 0)
            return -1;
        glDeleteTextures(1, &r->textures[i].id);
        release_current(r);
        r->textures[i] = r->textures[r->texture_count - 1];
        r->texture_count--;
        *removed = 1;
        return 0;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Frame composition                                                        */
/* ------------------------------------------------------------------------ */

/*
 * Build a triangle strip (TL, BL, TR, BR) covering the layer rectangle. The
 * texture is rotated clockwise inside that rectangle by rotating the UVs.
 */
static void build_quad(const urr_layer *layer, uint32_t out_w, uint32_t out_h,
                       float verts[16])
{
    static const float base_uv[4][2] = {{0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}};
    const int order[4] = {0, 3, 1, 2}; /* TL, BL, TR, BR as strip vertices */
    float x0 = (float)layer->x, y0 = (float)layer->y;
    float x1 = (float)(layer->x + layer->width);
    float y1 = (float)(layer->y + layer->height);
    float px[4], py[4];
    unsigned shift = (4u - layer->rotation / 90u) % 4u;
    int i;

    px[0] = x0 / (float)out_w * 2.f - 1.f;   /* TL */
    py[0] = 1.f - y0 / (float)out_h * 2.f;
    px[1] = x1 / (float)out_w * 2.f - 1.f;   /* TR */
    py[1] = py[0];
    px[2] = px[1];                            /* BR */
    py[2] = 1.f - y1 / (float)out_h * 2.f;
    px[3] = px[0];                            /* BL */
    py[3] = py[2];

    for (i = 0; i < 4; i++) {
        int corner = order[i];
        const float *uv = base_uv[(corner + shift) % 4u];
        verts[i * 4 + 0] = px[corner];
        verts[i * 4 + 1] = py[corner];
        verts[i * 4 + 2] = uv[0];
        verts[i * 4 + 3] = uv[1];
    }
}

static int validate_layer(const urr_layer *layer)
{
    if (!isfinite(layer->x) || !isfinite(layer->y) || !isfinite(layer->width) ||
        !isfinite(layer->height) || layer->width < 0.0 || layer->height < 0.0) {
        set_error("layer geometry must be finite and non-negative");
        return -1;
    }
    if (!valid_rotation(layer->rotation)) {
        set_error("layer rotation must be 0, 90, 180, or 270");
        return -1;
    }
    if (!isfinite(layer->alpha) || layer->alpha < 0.0f || layer->alpha > 1.0f) {
        set_error("layer alpha must be between 0 and 1");
        return -1;
    }
    return 0;
}

int urr_render_frame(urr_renderer *r, const urr_layer *layers, size_t count,
                     size_t *drawn)
{
    size_t i, n = 0;
    GLenum error;

    if (!r || (count && !layers) || !drawn) {
        set_error("invalid renderer, layers or drawn pointer");
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (validate_layer(&layers[i]) != 0)
            return -1;
    }
    if (make_current(r) != 0)
        return -1;

    if (r->backend == URR_BACKEND_OFFSCREEN)
        glBindFramebuffer(GL_FRAMEBUFFER, r->fbo);
    else
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, (GLsizei)r->width, (GLsizei)r->height);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(r->program);
    glActiveTexture(GL_TEXTURE0);
    /* Keep destination alpha at 1 so the output is always opaque. */
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);

    for (i = 0; i < count; i++) {
        const urr_layer *layer = &layers[i];
        urr_texture *texture;
        float verts[16];

        if (layer->width == 0.0 || layer->height == 0.0)
            continue;
        texture = find_texture(r, layer->buffer_handle);
        if (!texture)
            continue; /* No pixels uploaded yet; nothing to draw. */

        build_quad(layer, r->width, r->height, verts);
        glBindTexture(GL_TEXTURE_2D, texture->id);
        glUniform1f(r->uniform_alpha, layer->alpha);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), verts);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), verts + 2);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        n++;
    }

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    error = glGetError();
    if (error) {
        release_current(r);
        set_error("GL draw failed: GL error 0x%04x", (unsigned)error);
        return -1;
    }
    if (r->backend == URR_BACKEND_KMS) {
        if (!eglSwapBuffers(r->display, r->surface)) {
            release_current(r);
            set_egl_error("eglSwapBuffers");
            return -1;
        }
        if (kms_present(r) != 0) {
            release_current(r);
            return -1;
        }
    }
    release_current(r);
    r->frames++;
    *drawn = n;
    return 0;
}

int urr_read_pixels(urr_renderer *r, void *dst, size_t dst_bytes)
{
    size_t row_bytes, row;
    uint8_t *out = dst;
    uint8_t *tmp;

    if (!r || !dst) {
        set_error("invalid renderer or destination");
        return -1;
    }
    if (r->backend != URR_BACKEND_OFFSCREEN) {
        set_error("read_pixels is only available for the offscreen backend");
        return -1;
    }
    row_bytes = (size_t)r->width * 4u;
    if (dst_bytes < row_bytes * r->height) {
        set_error("destination buffer too small");
        return -1;
    }
    if (make_current(r) != 0)
        return -1;
    glBindFramebuffer(GL_FRAMEBUFFER, r->fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, (GLsizei)r->width, (GLsizei)r->height, GL_RGBA,
                 GL_UNSIGNED_BYTE, dst);
    if (glGetError() != GL_NO_ERROR) {
        release_current(r);
        set_error("glReadPixels failed");
        return -1;
    }
    release_current(r);
    /* GL returns the bottom row first; flip to top-first scan order. */
    tmp = malloc(row_bytes);
    if (!tmp) {
        set_error("out of memory for row flip");
        return -1;
    }
    for (row = 0; row < r->height / 2; row++) {
        uint8_t *top = out + row * row_bytes;
        uint8_t *bottom = out + (r->height - 1 - row) * row_bytes;
        memcpy(tmp, top, row_bytes);
        memcpy(top, bottom, row_bytes);
        memcpy(bottom, tmp, row_bytes);
    }
    free(tmp);
    return 0;
}
