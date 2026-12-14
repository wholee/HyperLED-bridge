/*
 * egl.c - Surfaceless EGL/GLES2 DMA-BUF downscaling and CPU RGB24 fallback.
 */

#define _GNU_SOURCE
#include "bridge.h"

#if defined(__has_include) && __has_include(<drm_fourcc.h>)
#include <drm_fourcc.h>
#else
#include <drm/drm_fourcc.h>
#endif
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if HYPERLED_ENABLE_PIPEWIRE
const char *spa_video_fmt_str(enum spa_video_format fmt) {
    switch (fmt) {
    case SPA_VIDEO_FORMAT_BGRx:
        return "BGRx";
    case SPA_VIDEO_FORMAT_BGRA:
        return "BGRA";
    case SPA_VIDEO_FORMAT_RGBx:
        return "RGBx";
    case SPA_VIDEO_FORMAT_RGBA:
        return "RGBA";
#if HYPERLED_PW_HAS_10BIT
    case SPA_VIDEO_FORMAT_xRGB_210LE:
        return "xRGB_210LE";
    case SPA_VIDEO_FORMAT_ARGB_210LE:
        return "ARGB_210LE";
    case SPA_VIDEO_FORMAT_xBGR_210LE:
        return "xBGR_210LE";
    case SPA_VIDEO_FORMAT_ABGR_210LE:
        return "ABGR_210LE";
    case SPA_VIDEO_FORMAT_RGBx_102LE:
        return "RGBx_102LE";
    case SPA_VIDEO_FORMAT_RGBA_102LE:
        return "RGBA_102LE";
    case SPA_VIDEO_FORMAT_BGRx_102LE:
        return "BGRx_102LE";
    case SPA_VIDEO_FORMAT_BGRA_102LE:
        return "BGRA_102LE";
#endif
#if HYPERLED_PW_HAS_F16
    case SPA_VIDEO_FORMAT_RGBA_F16:
        return "RGBA_F16";
#endif
    default:
        return "Unsupported";
    }
}
#endif /* HYPERLED_ENABLE_PIPEWIRE */

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    if (!s)
        return 0;
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char info[256];
        glGetShaderInfoLog(s, sizeof(info), NULL, info);
        log_msg("EGL", "Shader compile failed: %s", info);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

int resize_egl_fbo(struct egl_ctx *e, int32_t out_w, int32_t out_h) {
    if (!e->ready)
        return -1;
    if (!eglMakeCurrent(e->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, e->ctx)) {
        log_msg("EGL", "eglMakeCurrent failed in resize_egl_fbo (err=0x%x)", eglGetError());
        return -1;
    }
    glBindTexture(GL_TEXTURE_2D, e->fbo_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, out_w, out_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindFramebuffer(GL_FRAMEBUFFER, e->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, e->fbo_tex, 0);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE ? 0 : -1;
}

void destroy_egl(struct egl_ctx *e) {
    if (e->dpy != EGL_NO_DISPLAY) {
        if (e->ctx != EGL_NO_CONTEXT &&
            eglMakeCurrent(e->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, e->ctx)) {
            if (e->fbo)
                glDeleteFramebuffers(1, &e->fbo);
            if (e->fbo_tex)
                glDeleteTextures(1, &e->fbo_tex);
            if (e->ext_tex)
                glDeleteTextures(1, &e->ext_tex);
            if (e->prog)
                glDeleteProgram(e->prog);
        }
        eglMakeCurrent(e->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (e->ctx != EGL_NO_CONTEXT)
            eglDestroyContext(e->dpy, e->ctx);
        eglTerminate(e->dpy);
    }
    memset(e, 0, sizeof(*e));
    e->dpy = EGL_NO_DISPLAY;
    e->ctx = EGL_NO_CONTEXT;
}

/*
 * Compare two /dev/dri/ node paths (e.g. /dev/dri/card1 vs /dev/dri/renderD129)
 * by exact match or by resolving their underlying /sys/class/drm/<node>/device
 * PCI/platform device symlink.
 */
static int drm_nodes_same_gpu(const char *node_a, const char *node_b) {
    if (!node_a || !node_b || !*node_a || !*node_b)
        return 0;
    if (strcmp(node_a, node_b) == 0)
        return 1;
    const char *base_a = strrchr(node_a, '/');
    const char *base_b = strrchr(node_b, '/');
    base_a = base_a ? base_a + 1 : node_a;
    base_b = base_b ? base_b + 1 : node_b;

    char sys_a[PATH_MAX], sys_b[PATH_MAX];
    char real_a[PATH_MAX], real_b[PATH_MAX];
    snprintf(sys_a, sizeof(sys_a), "/sys/class/drm/%s/device", base_a);
    snprintf(sys_b, sizeof(sys_b), "/sys/class/drm/%s/device", base_b);
    if (realpath(sys_a, real_a) && realpath(sys_b, real_b))
        return strcmp(real_a, real_b) == 0;
    return 0;
}

/*
 * Try to initialize an EGLDisplay and create a headless GLES2 context on it.
 * Returns 0 on success (leaving e->dpy and e->ctx valid and current), or -1
 * on failure (cleaning up any partial EGL state on dpy).
 */
static int try_setup_egl_display(struct egl_ctx *e, EGLDisplay dpy, const char *label) {
    if (dpy == EGL_NO_DISPLAY)
        return -1;

    EGLint major = 0, minor = 0;
    if (!eglInitialize(dpy, &major, &minor)) {
        log_msg("EGL", "eglInitialize(%s) failed (err=0x%x)", label, eglGetError());
        return -1;
    }

    PFNEGLCREATEIMAGEKHRPROC create_image =
        (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLDESTROYIMAGEKHRPROC destroy_image =
        (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_tex2d =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!create_image || !destroy_image || !image_target_tex2d) {
        log_msg("EGL", "Display %s missing required EGL/GLES image extensions", label);
        eglTerminate(dpy);
        return -1;
    }

    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attrs_pbuf[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE
    };
    const EGLint cfg_attrs_any[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE
    };
    EGLConfig cfg;
    EGLint num_cfg = 0;
    if ((!eglChooseConfig(dpy, cfg_attrs_pbuf, &cfg, 1, &num_cfg) || num_cfg == 0) &&
        (!eglChooseConfig(dpy, cfg_attrs_any, &cfg, 1, &num_cfg) || num_cfg == 0)) {
        log_msg("EGL", "eglChooseConfig(%s) failed (err=0x%x)", label, eglGetError());
        eglTerminate(dpy);
        return -1;
    }

    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (ctx == EGL_NO_CONTEXT) {
        log_msg("EGL", "eglCreateContext(%s) failed (err=0x%x)", label, eglGetError());
        eglTerminate(dpy);
        return -1;
    }

    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        log_msg("EGL", "eglMakeCurrent(%s) failed (err=0x%x)", label, eglGetError());
        eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
        return -1;
    }

    e->dpy = dpy;
    e->ctx = ctx;
    e->create_image = create_image;
    e->destroy_image = destroy_image;
    e->image_target_tex2d = image_target_tex2d;
#ifdef EGL_EXT_image_dma_buf_import_modifiers
    e->query_dmabuf_modifiers =
        (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
#endif
    log_msg("EGL", "Initialized headless EGL %d.%d via %s", major, minor, label);
    return 0;
}

/*
 * Enumerate EGLDeviceEXT devices and try EGL_PLATFORM_DEVICE_EXT.
 * When preferred_drm_node is non-NULL, only devices matching that physical GPU
 * are tried; otherwise all devices are tried in enumeration order (essential
 * for headless NVIDIA proprietary drivers where EGL_PLATFORM_SURFACELESS_MESA
 * is unavailable).
 */
static int try_init_egl_device_ext(struct egl_ctx *e,
                                   PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display,
                                   const char *preferred_drm_node) {
#ifdef EGL_EXT_device_enumeration
    if (!get_platform_display)
        return -1;

    PFNEGLQUERYDEVICESEXTPROC query_devices =
        (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    if (!query_devices)
        return -1;

    PFNEGLQUERYDEVICESTRINGEXTPROC query_device_string =
        (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");

    EGLDeviceEXT devices[16];
    EGLint num_devices = 0;
    if (!query_devices(16, devices, &num_devices) || num_devices <= 0)
        return -1;

    for (EGLint i = 0; i < num_devices; i++) {
        const char *drm_file = NULL;
        if (query_device_string)
            drm_file = query_device_string(devices[i], EGL_DRM_DEVICE_FILE_EXT);

        if (preferred_drm_node) {
            if (!drm_file || !drm_nodes_same_gpu(drm_file, preferred_drm_node))
                continue;
        }

        char label[128];
        snprintf(label, sizeof(label), "EGL_PLATFORM_DEVICE_EXT[%d:%s]",
                 i, drm_file ? drm_file : "unknown");
        EGLDisplay dpy = get_platform_display(EGL_PLATFORM_DEVICE_EXT, devices[i], NULL);
        if (try_setup_egl_display(e, dpy, label) == 0)
            return 0;
    }
#else
    (void)e;
    (void)get_platform_display;
    (void)preferred_drm_node;
#endif
    return -1;
}

/*
 * Initialize a headless (surfaceless) EGL + GLES2 context for zero-copy
 * DMA-BUF import and GPU bilinear downscaling into an out_w x out_h RGBA FBO.
 *
 * Orientation invariant:
 *   The vertex shader maps NDC [-1, 1] directly to UV [0, 1] without flipping Y.
 *   Because DMA-BUF row 0 is at the top of the image while OpenGL's FBO origin
 *   (0, 0) is at the bottom-left, sampling without a Y-flip places DMA-BUF row 0
 *   at FBO y=0; glReadPixels() then reads from FBO y=0 upward, producing a
 *   top-to-bottom RGB24 image directly with no CPU row flip required.
 */
int init_egl_for_drm_node(struct egl_ctx *e, int32_t out_w, int32_t out_h,
                          const char *drm_node_path) {
    memset(e, 0, sizeof(*e));
    e->dpy = EGL_NO_DISPLAY;
    e->ctx = EGL_NO_CONTEXT;

    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");

    int ok = -1;
    int pinned_node = 0;
    /* 1. If a specific DRM card node was requested (multi-GPU KMS), match it first. */
    if (drm_node_path && drm_node_path[0] != '\0') {
        ok = try_init_egl_device_ext(e, get_platform_display, drm_node_path);
        if (ok == 0)
            pinned_node = 1;
    }

    /* 2. Standard Mesa surfaceless display (AMD/Intel on SteamOS/CachyOS/Bazzite). */
    if (ok < 0 && get_platform_display) {
        EGLDisplay dpy = get_platform_display(
            EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
        ok = try_setup_egl_display(e, dpy, "EGL_PLATFORM_SURFACELESS_MESA");
    }

    /* 3. EGL_PLATFORM_DEVICE_EXT fallback (NVIDIA proprietary & headless multi-GPU). */
    if (ok < 0)
        ok = try_init_egl_device_ext(e, get_platform_display, NULL);

    /* 4. Final fallback to EGL_DEFAULT_DISPLAY. */
    if (ok < 0) {
        EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        ok = try_setup_egl_display(e, dpy, "EGL_DEFAULT_DISPLAY");
    }

    if (ok < 0) {
        log_msg("EGL", "All headless EGL display backends failed");
        return -1;
    }

    if (pinned_node)
        snprintf(e->bound_drm_node, sizeof(e->bound_drm_node), "%s", drm_node_path);

    const char *vs_src =
        "attribute vec2 a_pos;\n"
        "attribute vec2 a_uv;\n"
        "varying vec2 v_uv;\n"
        "void main() {\n"
        "  v_uv = a_uv;\n"
        "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "}\n";
    const char *fs_src =
        "#extension GL_OES_EGL_image_external : require\n"
        "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
        "precision highp float;\n"
        "#else\n"
        "precision mediump float;\n"
        "#endif\n"
        "varying vec2 v_uv;\n"
        "uniform samplerExternalOES u_tex;\n"
        "uniform int u_tonemap;\n"
        "vec3 bt2020_to_bt709(vec3 c) {\n"
        "  mat3 m = mat3(\n"
        "     1.6605, -0.1246, -0.0182,\n"
        "    -0.5876,  1.1329, -0.1006,\n"
        "    -0.0728, -0.0083,  1.1187\n"
        "  );\n"
        "  return max(m * c, vec3(0.0));\n"
        "}\n"
        "vec3 tonemap_hdr_linear(vec3 lin2020) {\n"
        "  vec3 rgb = bt2020_to_bt709(lin2020);\n"
        "  float peak = max(max(rgb.r, rgb.g), max(rgb.b, 1e-4));\n"
        "  float mapped = (peak * (1.0 + peak * 0.0625)) / (1.0 + peak);\n"
        "  rgb = clamp(rgb * (mapped / peak), 0.0, 1.0);\n"
        "  return pow(rgb, vec3(1.0 / 2.2));\n"
        "}\n"
        "void main() {\n"
        "  vec4 s = texture2D(u_tex, v_uv);\n"
        "  if (u_tonemap == 1) {\n"
        "    vec3 p = pow(max(s.rgb, vec3(0.0)), vec3(1.0 / 78.84375));\n"
        "    vec3 num = max(p - 0.8359375, vec3(0.0));\n"
        "    vec3 den = max(18.8515625 - 18.6875 * p, vec3(1e-5));\n"
        "    vec3 lin = pow(num / den, vec3(1.0 / 0.1593017578125)) * (10000.0 / 203.0);\n"
        "    gl_FragColor = vec4(tonemap_hdr_linear(lin), 1.0);\n"
        "  } else if (u_tonemap == 2) {\n"
        "    vec3 e = max(s.rgb, vec3(0.0));\n"
        "    vec3 lo = (e * e) / 3.0;\n"
        "    vec3 hi = (exp((e - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;\n"
        "    vec3 scene = mix(lo, hi, step(vec3(0.5), e));\n"
        "    float y = max(dot(scene, vec3(0.2627, 0.6780, 0.0593)), 1e-5);\n"
        "    vec3 lin = scene * pow(y, 0.2) * (1000.0 / 203.0);\n"
        "    gl_FragColor = vec4(tonemap_hdr_linear(lin), 1.0);\n"
        "  } else {\n"
        "    gl_FragColor = s;\n"
        "  }\n"
        "}\n";

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        destroy_egl(e);
        return -1;
    }

    e->prog = glCreateProgram();
    glAttachShader(e->prog, vs);
    glAttachShader(e->prog, fs);
    glBindAttribLocation(e->prog, 0, "a_pos");
    glBindAttribLocation(e->prog, 1, "a_uv");
    glLinkProgram(e->prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(e->prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        log_msg("EGL", "Shader program link failed");
        destroy_egl(e);
        return -1;
    }
    e->u_tex_loc = glGetUniformLocation(e->prog, "u_tex");
    e->u_tonemap_loc = glGetUniformLocation(e->prog, "u_tonemap");
    glUseProgram(e->prog);
    if (e->u_tex_loc >= 0)
        glUniform1i(e->u_tex_loc, 0);
    if (e->u_tonemap_loc >= 0)
        glUniform1i(e->u_tonemap_loc, 0);

    glGenTextures(1, &e->ext_tex);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, e->ext_tex);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenTextures(1, &e->fbo_tex);
    glBindTexture(GL_TEXTURE_2D, e->fbo_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, out_w, out_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    glGenFramebuffers(1, &e->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, e->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, e->fbo_tex, 0);
    GLenum fb_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
        log_msg("EGL", "FBO incomplete (status=0x%x)", fb_status);
        destroy_egl(e);
        return -1;
    }

    const char *renderer = (const char *)glGetString(GL_RENDERER);
    log_msg("EGL", "EGL/GLES2 downscaler ready (%s)", renderer ? renderer : "unknown");
    e->ready = 1;
    return 0;
}

int init_egl(struct egl_ctx *e, int32_t out_w, int32_t out_h) {
    return init_egl_for_drm_node(e, out_w, out_h, NULL);
}

#if HYPERLED_ENABLE_PIPEWIRE
/*
 * Translate SPA pixel formats (named in memory byte order: B,G,R,x) to DRM
 * FourCC codes (named in little-endian 32-bit word order: MSB..LSB, so
 * memory bytes [B, G, R, x] equal little-endian 0xXXRRGGBB -> XRGB8888).
 */
uint32_t spa_format_to_drm_fourcc(enum spa_video_format fmt) {
    switch (fmt) {
    case SPA_VIDEO_FORMAT_BGRx:
        return DRM_FORMAT_XRGB8888;
    case SPA_VIDEO_FORMAT_BGRA:
        return DRM_FORMAT_ARGB8888;
    case SPA_VIDEO_FORMAT_RGBx:
        return DRM_FORMAT_XBGR8888;
    case SPA_VIDEO_FORMAT_RGBA:
        return DRM_FORMAT_ABGR8888;
#if HYPERLED_PW_HAS_10BIT
#ifdef DRM_FORMAT_XRGB2101010
    case SPA_VIDEO_FORMAT_xRGB_210LE:
        return DRM_FORMAT_XRGB2101010;
#endif
#ifdef DRM_FORMAT_ARGB2101010
    case SPA_VIDEO_FORMAT_ARGB_210LE:
        return DRM_FORMAT_ARGB2101010;
#endif
#ifdef DRM_FORMAT_XBGR2101010
    case SPA_VIDEO_FORMAT_xBGR_210LE:
        return DRM_FORMAT_XBGR2101010;
#endif
#ifdef DRM_FORMAT_ABGR2101010
    case SPA_VIDEO_FORMAT_ABGR_210LE:
        return DRM_FORMAT_ABGR2101010;
#endif
#ifdef DRM_FORMAT_RGBX1010102
    case SPA_VIDEO_FORMAT_RGBx_102LE:
        return DRM_FORMAT_RGBX1010102;
#endif
#ifdef DRM_FORMAT_RGBA1010102
    case SPA_VIDEO_FORMAT_RGBA_102LE:
        return DRM_FORMAT_RGBA1010102;
#endif
#ifdef DRM_FORMAT_BGRX1010102
    case SPA_VIDEO_FORMAT_BGRx_102LE:
        return DRM_FORMAT_BGRX1010102;
#endif
#ifdef DRM_FORMAT_BGRA1010102
    case SPA_VIDEO_FORMAT_BGRA_102LE:
        return DRM_FORMAT_BGRA1010102;
#endif
#endif /* HYPERLED_PW_HAS_10BIT */
#if HYPERLED_PW_HAS_F16 && defined(DRM_FORMAT_ABGR16161616F)
    case SPA_VIDEO_FORMAT_RGBA_F16:
        return DRM_FORMAT_ABGR16161616F;
#endif
    default:
        return DRM_FORMAT_INVALID;
    }
}

uint32_t spa_format_bytes_per_pixel(enum spa_video_format fmt) {
#if HYPERLED_PW_HAS_F16
    if (fmt == SPA_VIDEO_FORMAT_RGBA_F16)
        return 8U;
#endif
    return spa_format_to_drm_fourcc(fmt) != DRM_FORMAT_INVALID ? 4U : 0U;
}
#endif /* HYPERLED_ENABLE_PIPEWIRE */

/*
 * Check whether the EGL driver advertises support for importing `fourcc` with
 * DRM format modifier `mod`. Returns 1 optimistically if the extension is
 * unavailable so DMA-BUF import can still be attempted.
 */
int egl_supports_dmabuf_modifier(const struct egl_ctx *e, uint32_t fourcc, uint64_t mod) {
#ifdef EGL_EXT_image_dma_buf_import_modifiers
    if (!e->ready || !e->query_dmabuf_modifiers || fourcc == DRM_FORMAT_INVALID)
        return 1;

    EGLint count = 0;
    if (!e->query_dmabuf_modifiers(e->dpy, (EGLint)fourcc, 0, NULL, NULL, &count) || count <= 0)
        return 1;

    if (count > 128)
        count = 128;

    EGLuint64KHR mods[128];
    EGLBoolean ext_only[128];
    EGLint got = 0;
    if (!e->query_dmabuf_modifiers(e->dpy, (EGLint)fourcc, count, mods, ext_only, &got))
        return 1;

    for (EGLint i = 0; i < got; i++) {
        if ((uint64_t)mods[i] == mod)
            return 1;
    }
    return 0;
#else
    (void)e;
    (void)fourcc;
    (void)mod;
    return 1;
#endif
}

/*
 * Map an output normalized screen coordinate (out_x, out_y) in [0, 1]^2
 * backwards through the inverse DRM rotation/reflection and scale into the
 * normalized source crop sub-rectangle inside the imported DMA-BUF.
 */
static void map_quad_uv(const struct egl_quad_transform *xf,
                        float out_x, float out_y,
                        float *tex_u, float *tex_v) {
    float u = out_x;
    float v = out_y;
    int rot = xf ? ((xf->rotation_ccw % 360) + 360) % 360 : 0;
    if (rot == 90) {
        u = 1.0f - out_y;
        v = out_x;
    } else if (rot == 180) {
        u = 1.0f - out_x;
        v = 1.0f - out_y;
    } else if (rot == 270) {
        u = out_y;
        v = 1.0f - out_x;
    }
    if (xf && xf->reflect_x)
        u = 1.0f - u;
    if (xf && xf->reflect_y)
        v = 1.0f - v;

    float cx = xf ? xf->crop_x : 0.0f;
    float cy = xf ? xf->crop_y : 0.0f;
    float cw = (xf && xf->crop_w > 0.0f) ? xf->crop_w : 1.0f;
    float ch = (xf && xf->crop_h > 0.0f) ? xf->crop_h : 1.0f;
    *tex_u = cx + u * cw;
    *tex_v = cy + v * ch;
}

/*
 * Shared GPU downscale + readback helper used by both PipeWire DMA-BUF and
 * DRM/KMS scanout capture:
 *   1. Imports `attrs` as an EGLImageKHR on `ctx->egl.dpy`
 *   2. Renders a transformed fullscreen quad into `ctx->egl.fbo`
 *   3. Reads back `out_w x out_h` GL_RGBA pixels into `ctx->rgba_tmp`
 *   4. Packs tightly interleaved RGB24 into `ctx->packet + 88`
 * Returns 0 on success, -1 if `eglMakeCurrent` failed, or -2 if
 * `eglCreateImageKHR` failed (storing `eglGetError()` in `*egl_err_out`).
 */
int egl_import_draw_and_readback(struct bridge_ctx *ctx, const EGLint *attrs,
                                 const struct egl_quad_transform *xf,
                                 EGLint *egl_err_out) {
    if (egl_err_out)
        *egl_err_out = EGL_SUCCESS;
    if (!ctx || !ctx->egl.ready || !attrs)
        return -1;

    if (!eglMakeCurrent(ctx->egl.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx->egl.ctx)) {
        if (egl_err_out)
            *egl_err_out = eglGetError();
        return -1;
    }

    EGLImageKHR img =
        ctx->egl.create_image(ctx->egl.dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (img == EGL_NO_IMAGE_KHR) {
        if (egl_err_out)
            *egl_err_out = eglGetError();
        return -2;
    }

    GLfloat verts[16];
    static const float corners[4][4] = {
        { -1.0f, -1.0f, 0.0f, 0.0f },
        {  1.0f, -1.0f, 1.0f, 0.0f },
        { -1.0f,  1.0f, 0.0f, 1.0f },
        {  1.0f,  1.0f, 1.0f, 1.0f },
    };
    for (int i = 0; i < 4; i++) {
        verts[i * 4 + 0] = corners[i][0];
        verts[i * 4 + 1] = corners[i][1];
        map_quad_uv(xf, corners[i][2], corners[i][3],
                    &verts[i * 4 + 2], &verts[i * 4 + 3]);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, ctx->egl.fbo);
    glViewport(0, 0, ctx->out_w, ctx->out_h);
    glUseProgram(ctx->egl.prog);
    if (ctx->egl.u_tonemap_loc >= 0)
        glUniform1i(ctx->egl.u_tonemap_loc, bridge_effective_shader_tonemap(ctx));

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, ctx->egl.ext_tex);
    ctx->egl.image_target_tex2d(GL_TEXTURE_EXTERNAL_OES, img);

    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), &verts[0]);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), &verts[2]);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(1);

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, ctx->out_w, ctx->out_h, GL_RGBA, GL_UNSIGNED_BYTE, ctx->rgba_tmp);

    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    ctx->egl.destroy_image(ctx->egl.dpy, img);

    /* Strip alpha channel from GL_RGBA readback into tightly packed RGB24. */
    size_t px_count = (size_t)ctx->out_w * (size_t)ctx->out_h;
    const uint8_t *src = ctx->rgba_tmp;
    uint8_t *dst = ctx->packet + 88;
    for (size_t i = 0; i < px_count; i++) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        src += 4;
        dst += 3;
    }
    ctx->render_path = RENDER_PATH_EGL;
    return 0;
}

#if HYPERLED_ENABLE_PIPEWIRE
/*
 * Import a PipeWire DMA-BUF spa_buffer into EGL, downscale it on the GPU via
 * the external OES texture shader into the small RGBA FBO, read it back with
 * glReadPixels(), and pack RGB24 directly into ctx->packet + 88.
 */
int process_dmabuf(struct bridge_ctx *ctx, struct spa_buffer *sbuf, uint64_t now) {
    if (!ctx->egl.ready || !sbuf || sbuf->n_datas == 0 || !sbuf->datas)
        return -1;

    if (ctx->format.size.width == 0 || ctx->format.size.height == 0 ||
        ctx->format.size.width > 16384 || ctx->format.size.height > 16384) {
        if (should_log_err(ctx, now)) {
            log_msg("DMABUF", "Invalid source dimensions %ux%u",
                    ctx->format.size.width, ctx->format.size.height);
        }
        return -1;
    }

    uint32_t fourcc = spa_format_to_drm_fourcc(ctx->format.format);
    if (fourcc == DRM_FORMAT_INVALID) {
        if (should_log_err(ctx, now)) {
            log_msg("DMABUF", "Unsupported SPA format %u (%s)",
                    ctx->format.format, spa_video_fmt_str(ctx->format.format));
        }
        return -1;
    }

    static const EGLint fd_attrs[4] = {
        EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
        EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT
    };
    static const EGLint off_attrs[4] = {
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
        EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT
    };
    static const EGLint pitch_attrs[4] = {
        EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
        EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT
    };
    static const EGLint mod_lo_attrs[4] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT
    };
    static const EGLint mod_hi_attrs[4] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT
    };

    /*
     * Build the EGL_LINUX_DMA_BUF_EXT attribute list for up to 4 planes.
     * Each plane supplies FD, byte offset, row pitch (stride), and—when a
     * valid DRM modifier was negotiated—the 64-bit modifier split across
     * LO/HI 32-bit EGLint attributes (required by EGL_EXT_image_dma_buf_import_modifiers).
     */
    EGLint attrs[64];
    int n = 0;
    attrs[n++] = EGL_WIDTH;
    attrs[n++] = (EGLint)ctx->format.size.width;
    attrs[n++] = EGL_HEIGHT;
    attrs[n++] = (EGLint)ctx->format.size.height;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
    attrs[n++] = (EGLint)fourcc;

    int has_mod = (ctx->format.flags & SPA_VIDEO_FLAG_MODIFIER) &&
                  (ctx->format.modifier != DRM_FORMAT_MOD_INVALID);

    uint32_t planes = sbuf->n_datas < 4 ? sbuf->n_datas : 4;
    uint32_t valid_planes = 0;
    for (uint32_t i = 0; i < planes; i++) {
        struct spa_data *d = &sbuf->datas[i];
        if (d->type != SPA_DATA_DmaBuf || d->fd < 0 || !d->chunk)
            break;
#ifdef SPA_CHUNK_FLAG_CORRUPTED
        if (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)
            break;
#endif
        if (d->chunk->stride < 0 || (i > 0 && d->chunk->stride == 0))
            break;
        if (n + 11 >= (int)(sizeof(attrs) / sizeof(attrs[0])))
            break;
        int32_t bpp = (int32_t)spa_format_bytes_per_pixel(ctx->format.format);
        if (bpp <= 0)
            bpp = 4;
        int32_t stride = d->chunk->stride > 0
                             ? d->chunk->stride
                             : (int32_t)(ctx->format.size.width * (uint32_t)bpp);
        attrs[n++] = fd_attrs[i];
        attrs[n++] = (EGLint)d->fd;
        attrs[n++] = off_attrs[i];
        attrs[n++] = (EGLint)d->chunk->offset;
        attrs[n++] = pitch_attrs[i];
        attrs[n++] = stride;
        if (has_mod) {
            attrs[n++] = mod_lo_attrs[i];
            attrs[n++] = (EGLint)(ctx->format.modifier & 0xffffffffULL);
            attrs[n++] = mod_hi_attrs[i];
            attrs[n++] = (EGLint)(ctx->format.modifier >> 32);
        }
        valid_planes++;
    }
    attrs[n++] = EGL_NONE;

    if (valid_planes == 0) {
        if (should_log_err(ctx, now)) {
            log_msg("DMABUF", "Buffer has no valid DMA-BUF plane FDs (n_datas=%u, fd0=%" PRId64 ")",
                    sbuf->n_datas, sbuf->n_datas > 0 ? (int64_t)sbuf->datas[0].fd : -1);
        }
        return -1;
    }

    EGLint egl_err = EGL_SUCCESS;
    int draw_rc = egl_import_draw_and_readback(ctx, attrs, NULL, &egl_err);
    if (draw_rc == -2 && ctx->egl.bound_drm_node[0] != '\0') {
        /*
         * If KMS previously rebound EGL to a secondary dGPU and the user
         * returned to Gamescope/PipeWire on the primary GPU, re-initialize
         * the default primary-GPU EGL context and retry immediately.
         */
        log_msg("EGL",
                "DMA-BUF import failed on pinned KMS GPU %s (err=0x%x); re-initializing default primary EGL",
                ctx->egl.bound_drm_node, egl_err);
        destroy_egl(&ctx->egl);
        if (init_egl(&ctx->egl, ctx->out_w, ctx->out_h) == 0)
            draw_rc = egl_import_draw_and_readback(ctx, attrs, NULL, &egl_err);
    }
    if (draw_rc == -1) {
        if (should_log_err(ctx, now))
            log_msg("EGL", "eglMakeCurrent failed in process_dmabuf (err=0x%x)", egl_err);
        return -1;
    }
    if (draw_rc < 0) {
        if (should_log_err(ctx, now)) {
            log_msg("DMABUF",
                    "eglCreateImageKHR failed (err=0x%x, %ux%u, fourcc=0x%x, planes=%u, mod=0x%" PRIx64 ")",
                    egl_err, ctx->format.size.width, ctx->format.size.height,
                    fourcc, valid_planes, (uint64_t)ctx->format.modifier);
        }
        return -1;
    }

    return 0;
}
#endif /* HYPERLED_ENABLE_PIPEWIRE */

/*
 * Nearest-neighbor CPU downscaler for 32bpp MemFd/MemPtr and X11 fallback
 * buffers, converting BGRx/BGRA (is_bgr=1) or RGBx/RGBA (is_bgr=0) to RGB24.
 */
void downscale_cpu_to_rgb24(const uint8_t *src, uint32_t src_w, uint32_t src_h,
                                   int32_t stride, int is_bgr,
                                   uint8_t *dst, int32_t out_w, int32_t out_h) {
    for (int32_t y = 0; y < out_h; y++) {
        uint32_t sy = ((uint32_t)y * src_h) / (uint32_t)out_h;
        const uint8_t *row = src + (size_t)sy * (size_t)stride;
        for (int32_t x = 0; x < out_w; x++) {
            uint32_t sx = ((uint32_t)x * src_w) / (uint32_t)out_w;
            const uint8_t *px = row + sx * 4;
            if (is_bgr) {
                *dst++ = px[2];
                *dst++ = px[1];
                *dst++ = px[0];
            } else {
                *dst++ = px[0];
                *dst++ = px[1];
                *dst++ = px[2];
            }
        }
    }
}

#if HYPERLED_ENABLE_PIPEWIRE
/*
 * Downscale a 32bpp 8-bit or 10-bit PipeWire CPU buffer (MemFd/MemPtr) to RGB24.
 * Supports BGRx/BGRA, RGBx/RGBA, 2-10-10-10 LE (xRGB_210LE/ARGB_210LE/xBGR_210LE/
 * ABGR_210LE), and 10-10-10-2 LE (RGBx_102LE/RGBA_102LE/BGRx_102LE/BGRA_102LE).
 */
int process_cpu_video_buffer(struct bridge_ctx *ctx, const uint8_t *src,
                             uint32_t src_w, uint32_t src_h, int32_t stride) {
    uint8_t *dst = ctx->packet + 88;
    int32_t out_w = ctx->out_w;
    int32_t out_h = ctx->out_h;
    enum spa_video_format fmt = ctx->format.format;

    if (fmt == SPA_VIDEO_FORMAT_BGRx || fmt == SPA_VIDEO_FORMAT_BGRA) {
        downscale_cpu_to_rgb24(src, src_w, src_h, stride, 1, dst, out_w, out_h);
        ctx->render_path = RENDER_PATH_CPU;
        return 0;
    }
    if (fmt == SPA_VIDEO_FORMAT_RGBx || fmt == SPA_VIDEO_FORMAT_RGBA) {
        downscale_cpu_to_rgb24(src, src_w, src_h, stride, 0, dst, out_w, out_h);
        ctx->render_path = RENDER_PATH_CPU;
        return 0;
    }

    int mode_10 = 0; /* 1=xRGB_210, 2=xBGR_210, 3=RGBx_102, 4=BGRx_102 */
#if HYPERLED_PW_HAS_10BIT
    if (fmt == SPA_VIDEO_FORMAT_xRGB_210LE || fmt == SPA_VIDEO_FORMAT_ARGB_210LE)
        mode_10 = 1;
    else if (fmt == SPA_VIDEO_FORMAT_xBGR_210LE || fmt == SPA_VIDEO_FORMAT_ABGR_210LE)
        mode_10 = 2;
    else if (fmt == SPA_VIDEO_FORMAT_RGBx_102LE || fmt == SPA_VIDEO_FORMAT_RGBA_102LE)
        mode_10 = 3;
    else if (fmt == SPA_VIDEO_FORMAT_BGRx_102LE || fmt == SPA_VIDEO_FORMAT_BGRA_102LE)
        mode_10 = 4;
#endif

    if (mode_10 == 0)
        return -1;

    for (int32_t y = 0; y < out_h; y++) {
        uint32_t sy = ((uint32_t)y * src_h) / (uint32_t)out_h;
        const uint8_t *row = src + (size_t)sy * (size_t)stride;
        for (int32_t x = 0; x < out_w; x++) {
            uint32_t sx = ((uint32_t)x * src_w) / (uint32_t)out_w;
            uint32_t w32 = 0;
            memcpy(&w32, row + (size_t)sx * 4, sizeof(w32));
            if (mode_10 == 1) {
                /* [31:30]=X/A, [29:20]=R, [19:10]=G, [9:0]=B */
                *dst++ = (uint8_t)((w32 >> 22) & 0xffU);
                *dst++ = (uint8_t)((w32 >> 12) & 0xffU);
                *dst++ = (uint8_t)((w32 >> 2) & 0xffU);
            } else if (mode_10 == 2) {
                /* [31:30]=X/A, [29:20]=B, [19:10]=G, [9:0]=R */
                *dst++ = (uint8_t)((w32 >> 2) & 0xffU);
                *dst++ = (uint8_t)((w32 >> 12) & 0xffU);
                *dst++ = (uint8_t)((w32 >> 22) & 0xffU);
            } else if (mode_10 == 3) {
                /* [31:22]=R, [21:12]=G, [11:2]=B, [1:0]=X/A */
                *dst++ = (uint8_t)((w32 >> 24) & 0xffU);
                *dst++ = (uint8_t)((w32 >> 14) & 0xffU);
                *dst++ = (uint8_t)((w32 >> 4) & 0xffU);
            } else {
                /* [31:22]=B, [21:12]=G, [11:2]=R, [1:0]=X/A */
                *dst++ = (uint8_t)((w32 >> 4) & 0xffU);
                *dst++ = (uint8_t)((w32 >> 14) & 0xffU);
                *dst++ = (uint8_t)((w32 >> 24) & 0xffU);
            }
        }
    }
    ctx->render_path = RENDER_PATH_CPU;
    return 0;
}
#endif /* HYPERLED_ENABLE_PIPEWIRE */

