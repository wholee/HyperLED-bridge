/*
 * bridge.h - Low-overhead screen-capture bridge to HyperHDR/Hyperion.
 *
 * Architecture & Data Flow
 * ========================
 * This daemon captures the active SteamOS display (both Game Mode and Desktop
 * Mode), downscales each frame to a small RGB24 image (default 128x72), wraps
 * it in a pre-built HyperHDR FlatBuffers Request->Image->RawImage packet, and
 * streams it over TCP or a local Unix domain socket.
 *
 *   [Capture Source] ---> [GPU EGL/GLES2 or CPU Downscale] ---> [88B FlatBuf
 *      |                   to out_w x out_h RGB24                Header + RGB24]
 *      |                                                               |
 *      +--- Priority 1: Gamescope PipeWire (Game Mode, DMA-BUF/SHM)    v
 *      +--- Priority 2: DRM/KMS scanout FB2 (silent Desktop Mode)   [TCP / UNIX]
 *      +--- Priority 3: X11 XShm / XGetImage (Xorg Desktop Mode)       |
 *      +--- Priority 4: xdg-desktop-portal ScreenCast (Wayland)        v
 *                                                                 [HyperHDR]
 *
 * Capture Source Selection & Automatic Switching
 * ----------------------------------------------
 * The outer loop in main() connects to the PipeWire core, watches the registry
 * for the "gamescope" video node, and arms a desktop probe timer once the
 * initial registry sync finishes without finding Gamescope:
 *   1. Gamescope (CAPTURE_GAMESCOPE): Always preferred. While in KMS or X11
 *      capture, the PipeWire registry remains attached so Gamescope appearing
 *      immediately triggers a switch back. In Portal capture, the 1 Hz
 *      keepalive timer polls for the gamescope-0 socket to switch back.
 *   2. DRM/KMS (CAPTURE_KMS): Zero-copy scanout capture via /dev/dri/card*
 *      and drmModeGetFB2 -> PRIME DMA-BUF -> EGL. Silent (no consent dialog)
 *      but requires CAP_SYS_ADMIN / DRM permissions to export FB2 handles.
 *   3. X11 (CAPTURE_X11): Captures the Xorg root window via MIT-SHM with
 *      XGetImage fallback. Explicitly rejects XWayland so Wayland desktops
 *      fall through to Portal.
 *   4. Wayland Portal (CAPTURE_PORTAL): Uses org.freedesktop.portal.ScreenCast
 *      over sd-bus (with a persisted restore token to avoid repeat dialogs)
 *      to obtain a PipeWire remote FD and node ID.
 *
 * Control Plane (IPC)
 * -------------------
 * A local Unix domain socket (default $XDG_RUNTIME_DIR/hyperled-bridge.sock)
 * enforces single-instance operation and accepts line-based commands:
 *   - STATUS: reports connection, pause state, target, and active capture source.
 *   - PAUSE:  stops transmitting and closes the FlatBuffers socket while keeping
 *             the PipeWire stream attached (avoids Gamescope reconnect churn).
 *   - RESUME [host port w h fps unix_sock ...]: hot-reloads configuration and
 *             resumes streaming (reconnecting the stream only if required).
 *   - QUIT / STOP: triggers graceful shutdown and replies "OK" only after cleanup.
 * Running this binary with -S, -P, -R, or -q acts as a thin IPC client.
 */

#ifndef HYPERLED_BRIDGE_H
#define HYPERLED_BRIDGE_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/un.h>

#ifndef HYPERLED_ENABLE_PIPEWIRE
#define HYPERLED_ENABLE_PIPEWIRE 1
#endif

#ifndef HYPERLED_ENABLE_PORTAL
#define HYPERLED_ENABLE_PORTAL HYPERLED_ENABLE_PIPEWIRE
#endif
#if !HYPERLED_ENABLE_PIPEWIRE && HYPERLED_ENABLE_PORTAL
#undef HYPERLED_ENABLE_PORTAL
#define HYPERLED_ENABLE_PORTAL 0
#endif

#ifndef HYPERLED_ENABLE_X11
#define HYPERLED_ENABLE_X11 1
#endif

#ifndef HYPERLED_ENABLE_KMS
#define HYPERLED_ENABLE_KMS 1
#endif

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#if HYPERLED_ENABLE_X11
#include <X11/Xlib.h>
#include <X11/extensions/XShm.h>
#endif

#if HYPERLED_ENABLE_PORTAL
#include <systemd/sd-bus.h>
#endif

#if HYPERLED_ENABLE_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#endif

struct addrinfo;

#define DEFAULT_HOST "127.0.0.1"
#define DEFAULT_PORT 19400
#define DEFAULT_W 128
#define DEFAULT_H 72
#define DEFAULT_FPS 30
#define DEFAULT_APPID UINT64_C(0)
#define DEFAULT_ORIGIN "HyperLED"
#define DEFAULT_PRIORITY 150
#define DEFAULT_STARTUP_TIMEOUT_MS 2000
#define DEFAULT_RUNTIME_TIMEOUT_MS 500
#define DEFAULT_SOCK_NAME "hyperled-bridge.sock"

/*
 * Surfaceless EGL platform token (EGL_MESA_platform_surfaceless) allowing an
 * offscreen GLES2 context without any X11 or Wayland windowing surface.
 */
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

/* SPA video format / colorimetry enum constants cannot be tested with #ifdef;
 * gate 10-bit RGB (added in PipeWire 0.3.26) and RGBA_F16 (added in 0.3.41)
 * via PW_CHECK_VERSION when building against libpipewire headers. */
#ifdef PW_CHECK_VERSION
#if PW_CHECK_VERSION(0, 3, 26)
#define HYPERLED_PW_HAS_10BIT 1
#else
#define HYPERLED_PW_HAS_10BIT 0
#endif
#if PW_CHECK_VERSION(0, 3, 41)
#define HYPERLED_PW_HAS_F16 1
#else
#define HYPERLED_PW_HAS_F16 0
#endif
#else
#define HYPERLED_PW_HAS_10BIT 1
#define HYPERLED_PW_HAS_F16 1
#endif

/* SMPTE ST 2084 (PQ = 14) and ARIB STD-B67 (HLG = 15) in enum spa_video_transfer_function
 * (added to <spa/param/video/color.h> in PipeWire 1.0+; numeric POD IDs are ABI-fixed). */
#define HYPERLED_SPA_TRANSFER_SMPTE2084    14
#define HYPERLED_SPA_TRANSFER_ARIB_STD_B67 15

#ifndef EGL_PLATFORM_DEVICE_EXT
#define EGL_PLATFORM_DEVICE_EXT 0x313F
#endif

#ifndef EGL_DRM_DEVICE_FILE_EXT
#define EGL_DRM_DEVICE_FILE_EXT 0x3233
#endif

/*
 * Gamescope-specific PipeWire/SPA video format property ID.
 * When negotiated with value > 0, Gamescope streams only the focused game
 * surface (excluding Steam UI / Quick Access overlay). Omitting it (focus_appid
 * == 0) captures the full composited output including overlays.
 */
#ifndef SPA_FORMAT_VIDEO_gamescope_focus_appid
#define SPA_FORMAT_VIDEO_gamescope_focus_appid 0x70001
#endif

/* CLI operating mode: run as daemon (CTL_RUN) or send a one-shot IPC command. */
enum ctl_mode {
    CTL_RUN = 0,
    CTL_QUIT,
    CTL_STATUS,
    CTL_PAUSE,
    CTL_RESUME,
};

/* Active or pending screen capture backend. */
enum capture_source {
    CAPTURE_NONE = 0,
    CAPTURE_GAMESCOPE,
    CAPTURE_KMS,
    CAPTURE_X11,
    CAPTURE_PORTAL,
};

/* Detected source Electro-Optical Transfer Function (EOTF). */
enum hdr_transfer {
    HDR_TRANSFER_SDR = 0,
    HDR_TRANSFER_PQ  = 1, /* SMPTE ST 2084 (HDR10) */
    HDR_TRANSFER_HLG = 2, /* ARIB STD-B67 (HLG) */
};

/* Bridge HDR processing & signaling policy (-H / HDR IPC command). */
enum hdr_mode {
    HDR_MODE_PASSTHROUGH = 0, /* Report hdr=0|1 in STATUS; leave pixels raw for HyperHDR LUT */
    HDR_MODE_AUTO        = 1, /* Report hdr=0|1 and tone-map in GLES2 shader when HDR detected */
    HDR_MODE_ON          = 2, /* Force GLES2 PQ tone-mapping on and report hdr=1 */
    HDR_MODE_OFF         = 3, /* Force SDR (no shader tone-mapping) and report hdr=0 */
};

/* Static-frame deduplication policy (FLATBUF_DEDUP / SET dedup=...). */
enum dedup_mode {
    DEDUP_AUTO = 0, /* Deduplicate identical frames over TCP; stream every frame over UNIX */
    DEDUP_OFF  = 1, /* Disable static-frame deduplication */
    DEDUP_ON   = 2, /* Deduplicate identical frames on both TCP and UNIX transports */
};

/* Active downscaling/readback execution path reported in STATUS. */
enum render_path {
    RENDER_PATH_NONE = 0,
    RENDER_PATH_EGL  = 1,
    RENDER_PATH_CPU  = 2,
};

/* State for silent DRM/KMS scanout framebuffer capture (/dev/dri/card*). */
struct kms_ctx {
    int fd;
    uint32_t crtc_id;          /* Currently tracked active CRTC */
    uint32_t connector_id;     /* Active DRM connector ID (0 if unknown) */
    uint32_t primary_plane_id; /* Cached DRM primary plane ID for crtc_id */
    uint32_t overlay_plane_ids[8]; /* Cached DRM overlay planes usable by crtc_id (Kodi DRM Prime) */
    int overlay_plane_count;
    uint32_t prop_fb_id;       /* Cached plane property IDs to avoid per-frame string lookups */
    uint32_t prop_crtc_id;
    uint32_t prop_crtc_w;
    uint32_t prop_crtc_h;
    uint32_t prop_src_x;
    uint32_t prop_src_y;
    uint32_t prop_src_w;
    uint32_t prop_src_h;
    uint32_t prop_rotation;
    uint32_t prop_hdr_metadata; /* Cached connector HDR_OUTPUT_METADATA property ID */
    int panel_rotation_ccw;    /* Physical panel mount orientation (0/90/180/270 CCW) */
    enum hdr_transfer hdr_eotf;/* Latest EOTF read from connector HDR_OUTPUT_METADATA */
    uint64_t last_hdr_check_ns;/* Rate-limits DRM HDR blob reads to 1 Hz */
    uint32_t last_w;           /* Last logged scanout geometry/format for change detection */
    uint32_t last_h;
    uint32_t last_fourcc;
    uint64_t last_mod;
    int last_rot_ccw;
    int last_reflect;
    uint32_t last_crop_x;
    uint32_t last_crop_y;
    uint32_t last_crop_w;
    uint32_t last_crop_h;
    int consecutive_misses;    /* Consecutive failed grabs; triggers source re-probe at 90 */
    int egl_reinit_tried;      /* One-shot guard for cross-GPU EGL re-init on this card */
    char card_path[64];
    char connector_name[64];
};

/* State for X11 root-window capture (MIT-SHM fast path + XGetImage fallback). */
struct x11_ctx {
#if HYPERLED_ENABLE_X11
    Display *dpy;
    int screen;
    Window root;
    int width;
    int height;
    int use_shm;
    XShmSegmentInfo shm_info;
    XImage *shm_img;
    int shm_attached;       /* Non-zero once XShmAttach succeeded on the X server */
    int io_broken;          /* Set if X11 IO error / disconnect occurred (skip Xlib calls) */
    char display_name[64];
#else
    int unused;
#endif
};

/* State for an active xdg-desktop-portal ScreenCast D-Bus session. */
struct portal_ctx {
#if HYPERLED_ENABLE_PORTAL
    sd_bus *bus;
    char session_handle[256]; /* D-Bus object path closed on teardown */
#endif
    uint32_t node_id;         /* PipeWire video node ID returned by ScreenCast.Start */
    int pw_fd;                /* PipeWire remote FD from OpenPipeWireRemote (-1 once handed off) */
};

/* Normalized [0..1] source crop sub-rectangle and DRM orientation transform. */
struct egl_quad_transform {
    float crop_x;
    float crop_y;
    float crop_w;
    float crop_h;
    int rotation_ccw; /* 0, 90, 180, 270 degrees counter-clockwise */
    int reflect_x;    /* 1 = mirror horizontally before rotation */
    int reflect_y;    /* 1 = mirror vertically before rotation */
};

/*
 * Surfaceless EGL + GLES2 state used for zero-copy DMA-BUF downscaling.
 * Incoming DMA-BUFs (from PipeWire or DRM/KMS PRIME export) are imported as
 * EGLImageKHR, bound to ext_tex (GL_TEXTURE_EXTERNAL_OES), drawn as a
 * fullscreen quad into fbo/fbo_tex (out_w x out_h RGBA), and read back via
 * glReadPixels.
 */
struct egl_ctx {
    int ready;
    EGLDisplay dpy;
    EGLContext ctx;
    GLuint prog;
    GLuint fbo;
    GLuint fbo_tex;
    GLuint ext_tex;
    GLint u_tex_loc;
    GLint u_tonemap_loc;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_tex2d;
#ifdef EGL_EXT_image_dma_buf_import_modifiers
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_dmabuf_modifiers;
#endif
    char bound_drm_node[64]; /* Non-empty when pinned to a specific /dev/dri/cardN */
};

/* Central daemon context shared across PipeWire, timers, EGL, and IPC callbacks. */
struct bridge_ctx {
#if HYPERLED_ENABLE_PIPEWIRE
    struct pw_main_loop *loop;
    struct pw_core *core;
    struct pw_registry *registry;
    struct pw_stream *stream;
    struct spa_hook core_listener;
    struct spa_hook registry_listener;
    struct spa_hook stream_listener;
    struct spa_video_info_raw format;
#endif
    struct egl_ctx egl;
    struct kms_ctx kms;
    struct x11_ctx x11;
    struct portal_ctx portal;
#if HYPERLED_ENABLE_PIPEWIRE
    struct spa_source *kms_timer;           /* Periodic grab timer during CAPTURE_KMS */
    struct spa_source *x11_timer;           /* Periodic grab timer during CAPTURE_X11 */
    struct spa_source *desktop_probe_timer; /* Probes KMS/X11/Portal while Gamescope is absent */
#endif
    enum capture_source active_source;
    enum capture_source pending_source;     /* Chosen by on_desktop_probe_timer to start after discovery */
    int desktop_capture;                    /* 1 = allow Desktop Mode fallback (-D disables) */
    int portal_capture;                     /* 1 = allow Wayland ScreenCast portal (-N disables) */
    char monitor_policy[64];                /* KMS monitor policy: auto|external|internal|<connector> */
    enum hdr_mode hdr_mode;                 /* Bridge HDR handling policy (-H / HDR IPC) */
    enum hdr_transfer detected_hdr;         /* Active source HDR EOTF (PipeWire or DRM) */
    enum render_path render_path;           /* Active frame downscaling path (egl|cpu|none) */
    int pw_has_explicit_transfer;           /* 1 if PipeWire format specified a non-unknown transfer */
    int portal_declined;                    /* Suppresses repeat portal prompts after user cancels */
    uint32_t portal_token_seq;              /* Monotonic suffix for unique D-Bus request handles */
    char host[256];
    char unix_sock[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char origin[64];                        /* FlatBuffers Register origin name (default "HyperLED") */
    int priority;                           /* FlatBuffers Register priority channel (100..199) */
    enum dedup_mode dedup_mode;             /* Static-frame deduplication mode */
    int port;
    int startup_connect_timeout_ms;
    int runtime_connect_timeout_ms;
    int32_t out_w;
    int32_t out_h;
    int fps;
    uint64_t focus_appid;                   /* 0 = Gamescope composite; >0 = game-only capture */
    int verbose;
    int paused;
    int waiting_for_node;                   /* True after initial PW sync found no Gamescope node */
    int core_error;                         /* Fatal PipeWire core error; forces full reconnect */
    int reconnect_stream;                   /* Set by RESUME when stream params/source must reset */
    int draining_stream;                    /* True during quiesce_and_disconnect_stream() */
    int drain_sync_seq;
    int drain_sync_done;
    uint64_t min_interval_ns;               /* Effective minimum ns between sent frames (0 = uncapped) */
    uint64_t next_frame_ns;                 /* Monotonic deadline for next accepted PipeWire frame */
    uint64_t last_stats_ns;
    uint64_t last_err_ns;                   /* Rate-limits repetitive error logs to once per 5s */
    uint64_t last_tx_ns;                    /* Last FlatBuffers send (used for 1s keepalive) */
    uint64_t last_frame_ns;
    uint64_t capture_inactive_since_ns;     /* Tracks 3s grace period before releasing FlatBuf conn */
    uint64_t last_reconnect_ns;             /* Enforces 2s backoff between FlatBuf reconnect attempts */
    uint64_t connect_start_ns;              /* Start time of in-flight non-blocking TCP connect */
    uint64_t stat_rx;
    uint64_t stat_skipped;
    uint64_t stat_ok;
    uint64_t stat_fail;
    uint64_t stat_sent;
    uint64_t stat_dedup;
    uint64_t stat_keepalive;
    uint64_t stat_replies;
    uint64_t rate_window_start_ns;          /* Sliding window start for STATUS sent_fps */
    uint64_t rate_window_sent;              /* Frames sent within current rate window */
    double measured_sent_fps;               /* Rolling transmitted FPS reported in STATUS */
    int logged_first_buf;
    int logged_first_tx;
    int has_valid_frame;                    /* True once ctx->packet holds a real captured RGB24 frame */
    int has_prev_rgb;                       /* True once ctx->prev_rgb holds the last transmitted frame */
    size_t packet_size;                     /* 88-byte FlatBuffers header + (out_w * out_h * 3) */
    uint8_t *packet;                        /* Reusable TX buffer; RGB24 pixels start at packet + 88 */
    uint8_t *rgba_tmp;                      /* Staging buffer for GL_RGBA glReadPixels() readback */
    uint8_t *prev_rgb;                      /* Last sent RGB24 buffer for static-frame deduplication */
    uint32_t target_id;                     /* PipeWire registry ID of the "gamescope" node */
    int sync_seq;                           /* Initial pw_core_sync() sequence number */
    int has_format;                         /* True once on_param_changed() parsed a final format */
    int fixating_mod;                       /* Guards against infinite DRM modifier negotiation loops */
    int sock;                               /* Connected FlatBuffers TCP or UNIX socket (-1 if closed) */
    int sock_connecting;                    /* Non-blocking TCP socket awaiting POLLOUT (-1 if idle) */
    struct addrinfo *connect_res;           /* Remaining getaddrinfo() list for async TCP reconnect */
    struct addrinfo *connect_rp;            /* Cursor into connect_res */
    int ctl_fd;                             /* Listening AF_UNIX control socket */
    int ctl_client_fd;                      /* Held QUIT client FD; receives "OK\n" after full cleanup */
};

/* Global shutdown flag (defined in main.c) */
extern volatile sig_atomic_t running;

/* Core utilities & session probes (main.c) */
uint64_t now_monotonic_ns(void);
int should_log_err(struct bridge_ctx *ctx, uint64_t now);
void log_msg(const char *level, const char *fmt, ...);
const char *capture_source_str(enum capture_source src);
const char *hdr_mode_str(enum hdr_mode mode);
int parse_hdr_mode(const char *str, enum hdr_mode *out);
int bridge_effective_hdr_active(const struct bridge_ctx *ctx);
int bridge_effective_shader_tonemap(const struct bridge_ctx *ctx);
const char *dedup_mode_str(enum dedup_mode mode);
int parse_dedup_mode(const char *str, enum dedup_mode *out);
const char *render_path_str(enum render_path path);
int parse_int_range(const char *str, int min_val, int max_val, int *out);
int parse_u64_range(const char *str, uint64_t min_val, uint64_t max_val, uint64_t *out);
void bridge_request_loop_exit(struct bridge_ctx *ctx);
int bridge_has_active_pw_stream(const struct bridge_ctx *ctx);
int unix_socket_listening(const char *path);
int gamescope_socket_exists(void);
int wayland_desktop_socket_exists(void);

/* Control socket IPC & runtime configuration (ctl.c) */
void resolve_ctl_path(const char *override, char *buf, size_t len);
int create_ctl_socket(const char *path);
int send_ctl_command(const char *path, const char *cmd_str, const char *ok_log);
void accept_ctl_command(struct bridge_ctx *ctx);
void on_ctl_io(void *data, int fd, uint32_t mask);
void sleep_interruptible(struct bridge_ctx *ctx, int timeout_ms);

/* EGL/GLES2 DMA-BUF & CPU downscaling (egl.c) */
int init_egl(struct egl_ctx *e, int32_t out_w, int32_t out_h);
int init_egl_for_drm_node(struct egl_ctx *e, int32_t out_w, int32_t out_h,
                          const char *drm_node_path);
void destroy_egl(struct egl_ctx *e);
int resize_egl_fbo(struct egl_ctx *e, int32_t out_w, int32_t out_h);
int egl_import_draw_and_readback(struct bridge_ctx *ctx, const EGLint *attrs,
                                 const struct egl_quad_transform *xf,
                                 EGLint *egl_err_out);
int egl_supports_dmabuf_modifier(const struct egl_ctx *e, uint32_t fourcc, uint64_t mod);
void downscale_cpu_to_rgb24(const uint8_t *src, uint32_t src_w, uint32_t src_h,
                            int32_t stride, int is_bgr,
                            uint8_t *dst, int32_t out_w, int32_t out_h);
#if HYPERLED_ENABLE_PIPEWIRE
const char *spa_video_fmt_str(enum spa_video_format fmt);
uint32_t spa_format_to_drm_fourcc(enum spa_video_format fmt);
uint32_t spa_format_bytes_per_pixel(enum spa_video_format fmt);
int process_dmabuf(struct bridge_ctx *ctx, struct spa_buffer *sbuf, uint64_t now);
int process_cpu_video_buffer(struct bridge_ctx *ctx, const uint8_t *src,
                             uint32_t src_w, uint32_t src_h, int32_t stride);
#endif

/* FlatBuffers framing, transport & keepalive (flatbuf.c) */
void init_flatbuf_header(uint8_t *buf, int32_t width, int32_t height, uint32_t data_len);
size_t build_flatbuf_register_packet(uint8_t *buf, size_t buf_cap,
                                     const char *origin, int32_t priority);
int send_flatbuf_register(struct bridge_ctx *ctx, int fd);
void configure_connected_tcp_sock(int fd, int timeout_ms);
int connect_flatbuf_startup(struct bridge_ctx *ctx);
int check_flatbuf_rx(struct bridge_ctx *ctx);
int send_all(int fd, const uint8_t *buf, size_t len);
void send_captured_frame(struct bridge_ctx *ctx, uint64_t now);
double current_sent_fps(const struct bridge_ctx *ctx, uint64_t now);
void drop_flatbuf_sock(struct bridge_ctx *ctx);
void log_first_tx_frame(struct bridge_ctx *ctx);
void maybe_log_stats(struct bridge_ctx *ctx, uint64_t now);
void ensure_flatbuf_connected(struct bridge_ctx *ctx, uint64_t now);
void process_keepalive_tick(struct bridge_ctx *ctx, uint64_t now);
void on_keepalive_timer(void *data, uint64_t expirations);

/* DRM/KMS capture backend (capture_kms.c) */
void kms_close(struct kms_ctx *k);
int kms_open(struct kms_ctx *k, const char *policy);
int kms_list_monitors(char *buf, size_t buf_sz);
int kms_resolve_monitor_policy(const struct kms_ctx *k, const char *cur_policy,
                               const char *req_policy, char *out, size_t out_sz);
enum hdr_transfer kms_probe_any_hdr_transfer(void);
int kms_probe_available(const struct bridge_ctx *ctx);
void kms_update_timer_interval(struct bridge_ctx *ctx);
int kms_grab_and_send_tick(struct bridge_ctx *ctx);
void on_kms_frame_timer(void *data, uint64_t expirations);

/* X11 capture backend & Gamescope XWayland HDR feedback probe (capture_x11.c) */
int x11_probe_available(void);
void x11_close(struct x11_ctx *x);
int x11_open(struct x11_ctx *x);
void x11_update_timer_interval(struct bridge_ctx *ctx);
int x11_grab_and_send_tick(struct bridge_ctx *ctx);
void on_x11_frame_timer(void *data, uint64_t expirations);
int gamescope_x11_probe_app_hdr(enum hdr_transfer *out_hdr);
void gamescope_x11_close_hdr_probe(void);
enum hdr_transfer pipewire_probe_fallback_hdr_transfer(const struct bridge_ctx *ctx);

/* Wayland xdg-desktop-portal ScreenCast backend (capture_portal.c) */
void portal_close_session(struct portal_ctx *p);
int portal_probe_available(void);
int portal_start_session(struct bridge_ctx *ctx);

/* PipeWire registry, core & stream backend (capture_pw.c) */
void update_effective_min_interval(struct bridge_ctx *ctx, int log_clamp);
#if HYPERLED_ENABLE_PIPEWIRE
extern const struct pw_registry_events registry_events;
extern const struct pw_core_events core_events;
void run_pipewire_stream(struct bridge_ctx *ctx, struct pw_loop *pw_loop,
                         uint32_t node_id, uint64_t appid);
#endif

#endif /* HYPERLED_BRIDGE_H */
