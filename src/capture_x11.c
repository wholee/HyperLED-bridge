/*
 * capture_x11.c - X11 root-window capture (MIT-SHM fast path with XGetImage fallback).
 */

#define _GNU_SOURCE
#include "bridge.h"

#if HYPERLED_ENABLE_X11

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <unistd.h>
#include <X11/Xutil.h>

/* --- X11 Capture (for Xorg Desktop Mode, e.g. SteamOS KDE Plasma X11) --- */

/*
 * Xlib's default IO error handler calls exit() when the X server disconnects
 * (e.g. when switching from Desktop Mode back to SteamOS Game Mode).
 * We arm x11_io_jmp via sigsetjmp() around Xlib calls so x11_io_error_handler()
 * can unwind cleanly via siglongjmp() and let the bridge switch backends
 * instead of crashing the daemon.
 */
static sigjmp_buf x11_io_jmp;
static volatile sig_atomic_t x11_io_jmp_active = 0;
static volatile sig_atomic_t x11_had_error = 0;

/* Non-fatal X11 protocol error handler (e.g. BadMatch during resolution change). */
static int x11_error_handler(Display *dpy, XErrorEvent *ev) {
    (void)dpy;
    (void)ev;
    x11_had_error = 1;
    return 0;
}

static int x11_io_error_handler(Display *dpy) {
    (void)dpy;
    if (x11_io_jmp_active) {
        x11_io_jmp_active = 0;
        siglongjmp(x11_io_jmp, 1);
    }
    return 0;
}

/*
 * Locate the newest `xauth_*` cookie file in a directory (typically
 * $XDG_RUNTIME_DIR, where SDDM / KDE Plasma places Xorg authority files).
 */
static int find_latest_xauth_in_dir(const char *dir_path, char *out, size_t out_len) {
    if (!dir_path || !*dir_path)
        return 0;
    DIR *dir = opendir(dir_path);
    if (!dir)
        return 0;

    time_t best_mtime = 0;
    int found = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "xauth_", 6) != 0)
            continue;
        char full[PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(full))
            continue;
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && access(full, R_OK) == 0) {
            if (!found || st.st_mtime >= best_mtime) {
                best_mtime = st.st_mtime;
                snprintf(out, out_len, "%s", full);
                found = 1;
            }
        }
    }
    closedir(dir);
    return found;
}

/*
 * Attempt to open a real Xorg display across candidate DISPLAY values ($DISPLAY,
 * :0, :1) and XAUTHORITY files ($XAUTHORITY, newest $XDG_RUNTIME_DIR/xauth_*,
 * ~/.Xauthority, or none). Explicitly rejects XWayland displays because
 * XWayland's root window does not expose Wayland desktop surfaces.
 */
static Display *try_open_x11_display(char *used_display, size_t used_len) {
    const char *displays[4];
    int n_disp = 0;
    const char *env_disp = getenv("DISPLAY");
    if (env_disp && *env_disp)
        displays[n_disp++] = env_disp;
    if (unix_socket_listening("/tmp/.X11-unix/X0"))
        displays[n_disp++] = ":0";
    if (unix_socket_listening("/tmp/.X11-unix/X1"))
        displays[n_disp++] = ":1";

    if (n_disp == 0)
        return NULL;

    char runtime_xauth[PATH_MAX] = {0};
    char home_xauth[PATH_MAX] = {0};
    const char *xauth_list[4];
    int n_xauth = 0;

    const char *env_xauth = getenv("XAUTHORITY");
    if (env_xauth && *env_xauth && access(env_xauth, R_OK) == 0)
        xauth_list[n_xauth++] = env_xauth;

    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    if (find_latest_xauth_in_dir(runtime_dir, runtime_xauth, sizeof(runtime_xauth)))
        xauth_list[n_xauth++] = runtime_xauth;

    const char *home = getenv("HOME");
    if (home && *home) {
        int n = snprintf(home_xauth, sizeof(home_xauth), "%s/.Xauthority", home);
        if (n > 0 && (size_t)n < sizeof(home_xauth) && access(home_xauth, R_OK) == 0)
            xauth_list[n_xauth++] = home_xauth;
    }
    xauth_list[n_xauth++] = NULL; /* fallback without XAUTHORITY */

    for (int d = 0; d < n_disp; d++) {
        int dup_disp = 0;
        for (int prev = 0; prev < d; prev++) {
            if (strcmp(displays[prev], displays[d]) == 0) {
                dup_disp = 1;
                break;
            }
        }
        if (dup_disp)
            continue;

        for (int a = 0; a < n_xauth; a++) {
            if (xauth_list[a])
                setenv("XAUTHORITY", xauth_list[a], 1);
            else
                unsetenv("XAUTHORITY");

            Display *dpy = XOpenDisplay(displays[d]);
            if (dpy) {
                int op = 0, ev = 0, err = 0;
                if (XQueryExtension(dpy, "XWAYLAND", &op, &ev, &err)) {
                    XCloseDisplay(dpy);
                    return NULL; /* XWayland detected; use Wayland portal instead */
                }
                if (used_display && used_len > 0)
                    snprintf(used_display, used_len, "%s", displays[d]);
                return dpy;
            }
        }
    }

    return NULL;
}

int x11_probe_available(void) {
    XSetErrorHandler(x11_error_handler);
    XSetIOErrorHandler(x11_io_error_handler);

    if (sigsetjmp(x11_io_jmp, 1) != 0) {
        x11_io_jmp_active = 0;
        return 0;
    }
    x11_io_jmp_active = 1;
    Display *dpy = try_open_x11_display(NULL, 0);
    if (dpy) {
        XCloseDisplay(dpy);
        x11_io_jmp_active = 0;
        return 1;
    }
    x11_io_jmp_active = 0;
    return 0;
}

static void x11_destroy_shm(struct x11_ctx *x) {
    if (x->shm_attached && x->dpy && !x->io_broken)
        XShmDetach(x->dpy, &x->shm_info);
    x->shm_attached = 0;

    if (x->shm_img) {
        x->shm_img->data = NULL;
        XDestroyImage(x->shm_img);
        x->shm_img = NULL;
    }
    if (x->shm_info.shmaddr && x->shm_info.shmaddr != (char *)-1) {
        shmdt(x->shm_info.shmaddr);
        x->shm_info.shmaddr = NULL;
    }
    if (x->shm_info.shmid >= 0) {
        shmctl(x->shm_info.shmid, IPC_RMID, NULL);
        x->shm_info.shmid = -1;
    }
}

/*
 * Allocate and attach a SysV shared-memory segment for zero-copy XShmGetImage().
 * Marks the segment IPC_RMID immediately after shmat() so the kernel reclaims
 * it automatically even if the bridge is killed abruptly.
 */
static int x11_setup_shm(struct x11_ctx *x, int width, int height) {
    x11_destroy_shm(x);
    if (!x->use_shm || !x->dpy || width <= 0 || height <= 0)
        return -1;

    memset(&x->shm_info, 0, sizeof(x->shm_info));
    x->shm_info.shmid = -1;

    Visual *vis = DefaultVisual(x->dpy, x->screen);
    int depth = DefaultDepth(x->dpy, x->screen);
    x->shm_img = XShmCreateImage(x->dpy, vis, (unsigned int)depth, ZPixmap, NULL,
                                 &x->shm_info, (unsigned int)width, (unsigned int)height);
    if (!x->shm_img)
        return -1;

    size_t sz = (size_t)x->shm_img->bytes_per_line * (size_t)x->shm_img->height;
    x->shm_info.shmid = shmget(IPC_PRIVATE, sz, IPC_CREAT | 0600);
    if (x->shm_info.shmid < 0) {
        x11_destroy_shm(x);
        return -1;
    }

    x->shm_info.shmaddr = (char *)shmat(x->shm_info.shmid, NULL, 0);
    if (x->shm_info.shmaddr == (char *)-1) {
        x->shm_info.shmaddr = NULL;
        x11_destroy_shm(x);
        return -1;
    }

    x->shm_img->data = x->shm_info.shmaddr;
    x->shm_info.readOnly = False;

    x11_had_error = 0;
    Status st = XShmAttach(x->dpy, &x->shm_info);
    XSync(x->dpy, False);
    if (!st || x11_had_error) {
        x11_destroy_shm(x);
        return -1;
    }

    /* Mark segment for auto-removal once both client and X server detach */
    shmctl(x->shm_info.shmid, IPC_RMID, NULL);
    x->shm_info.shmid = -1;
    x->shm_attached = 1;
    x->width = width;
    x->height = height;
    return 0;
}

void x11_close(struct x11_ctx *x) {
    if (!x)
        return;

    if (sigsetjmp(x11_io_jmp, 1) != 0) {
        x11_io_jmp_active = 0;
        x->io_broken = 1;
        x11_destroy_shm(x);
        x->dpy = NULL;
        return;
    }

    x11_io_jmp_active = 1;
    x11_destroy_shm(x);
    if (x->dpy && !x->io_broken)
        XCloseDisplay(x->dpy);
    x11_io_jmp_active = 0;

    x->dpy = NULL;
    x->width = 0;
    x->height = 0;
    x->use_shm = 0;
    x->io_broken = 0;
    x->display_name[0] = '\0';
}

int x11_open(struct x11_ctx *x) {
    memset(x, 0, sizeof(*x));
    x->shm_info.shmid = -1;

    XSetErrorHandler(x11_error_handler);
    XSetIOErrorHandler(x11_io_error_handler);

    if (sigsetjmp(x11_io_jmp, 1) != 0) {
        x11_io_jmp_active = 0;
        x->io_broken = 1;
        x11_close(x);
        return -1;
    }

    x11_io_jmp_active = 1;
    x->dpy = try_open_x11_display(x->display_name, sizeof(x->display_name));
    if (!x->dpy) {
        x11_io_jmp_active = 0;
        return -1;
    }

    x->screen = DefaultScreen(x->dpy);
    x->root = RootWindow(x->dpy, x->screen);
    XWindowAttributes wa;
    if (!XGetWindowAttributes(x->dpy, x->root, &wa) || wa.width <= 0 || wa.height <= 0) {
        x11_io_jmp_active = 0;
        x11_close(x);
        return -1;
    }

    x->width = wa.width;
    x->height = wa.height;
    x->use_shm = XShmQueryExtension(x->dpy) ? 1 : 0;
    if (x->use_shm && x11_setup_shm(x, x->width, x->height) < 0) {
        log_msg("X11", "MIT-SHM unavailable; falling back to XGetImage");
        x->use_shm = 0;
    }

    x11_io_jmp_active = 0;
    log_msg("X11", "Opened X11 desktop display '%s' (%dx%d, shm=%d)",
            x->display_name, x->width, x->height, x->use_shm);
    return 0;
}

static unsigned int mask_shift(unsigned long mask) {
    unsigned int shift = 0;
    if (mask == 0)
        return 0;
    while ((mask & 1UL) == 0) {
        mask >>= 1;
        shift++;
    }
    return shift;
}

static unsigned int mask_max(unsigned long mask) {
    if (mask == 0)
        return 1;
    while ((mask & 1UL) == 0)
        mask >>= 1;
    return (unsigned int)mask;
}

/*
 * Downscale an XImage to RGB24. Uses the fast 32bpp LSBFirst BGRx/RGBx path
 * when channel masks match standard TrueColor layouts; otherwise falls back to
 * generic XGetPixel() bit-mask extraction and scaling to 8-bit channels.
 */
static void downscale_ximage_to_rgb24(XImage *img, uint8_t *dst, int32_t out_w, int32_t out_h) {
    if (img->bits_per_pixel == 32 && img->byte_order == LSBFirst &&
        img->bytes_per_line >= img->width * 4) {
        if (img->red_mask == 0x00ff0000UL && img->green_mask == 0x0000ff00UL &&
            img->blue_mask == 0x000000ffUL) {
            downscale_cpu_to_rgb24((const uint8_t *)img->data,
                                   (uint32_t)img->width, (uint32_t)img->height,
                                   img->bytes_per_line, 1, dst, out_w, out_h);
            return;
        }
        if (img->red_mask == 0x000000ffUL && img->green_mask == 0x0000ff00UL &&
            img->blue_mask == 0x00ff0000UL) {
            downscale_cpu_to_rgb24((const uint8_t *)img->data,
                                   (uint32_t)img->width, (uint32_t)img->height,
                                   img->bytes_per_line, 0, dst, out_w, out_h);
            return;
        }
    }

    unsigned int rs = mask_shift(img->red_mask);
    unsigned int gs = mask_shift(img->green_mask);
    unsigned int bs = mask_shift(img->blue_mask);
    unsigned int rm = mask_max(img->red_mask);
    unsigned int gm = mask_max(img->green_mask);
    unsigned int bm = mask_max(img->blue_mask);

    for (int32_t y = 0; y < out_h; y++) {
        int sy = (int)(((uint64_t)y * (uint64_t)img->height) / (uint64_t)out_h);
        for (int32_t x = 0; x < out_w; x++) {
            int sx = (int)(((uint64_t)x * (uint64_t)img->width) / (uint64_t)out_w);
            unsigned long px = XGetPixel(img, sx, sy);
            unsigned int r = (unsigned int)((px & img->red_mask) >> rs);
            unsigned int g = (unsigned int)((px & img->green_mask) >> gs);
            unsigned int b = (unsigned int)((px & img->blue_mask) >> bs);
            *dst++ = (uint8_t)(rm == 255 ? r : (r * 255U) / rm);
            *dst++ = (uint8_t)(gm == 255 ? g : (g * 255U) / gm);
            *dst++ = (uint8_t)(bm == 255 ? b : (b * 255U) / bm);
        }
    }
}

void x11_update_timer_interval(struct bridge_ctx *ctx) {
#if HYPERLED_ENABLE_PIPEWIRE
    if (!ctx || !ctx->x11_timer || !ctx->loop)
        return;
    struct pw_loop *pw_loop = pw_main_loop_get_loop(ctx->loop);
    if (!pw_loop)
        return;
    int eff_fps = ctx->fps > 0 ? ctx->fps : 60;
    uint64_t ns = 1000000000ULL / (uint64_t)eff_fps;
    if (ns < 1000000ULL)
        ns = 1000000ULL;
    struct timespec ts = {
        .tv_sec = (time_t)(ns / 1000000000ULL),
        .tv_nsec = (long)(ns % 1000000000ULL),
    };
    pw_loop_update_timer(pw_loop, ctx->x11_timer, &ts, &ts, false);
#else
    (void)ctx;
#endif
}

int x11_grab_and_send_tick(struct bridge_ctx *ctx) {
    if (!running || !ctx->x11.dpy || ctx->x11.io_broken)
        return -1;

    if (ctx->paused)
        return 0;

    struct pollfd xpfd = {
        .fd = ConnectionNumber(ctx->x11.dpy),
        .events = POLLIN,
    };
    if (poll(&xpfd, 1, 0) > 0 && (xpfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        log_msg("X11", "X11 display connection closed");
        ctx->x11.io_broken = 1;
        return -1;
    }

    uint64_t now = now_monotonic_ns();
    ensure_flatbuf_connected(ctx, now);
    if (ctx->sock < 0)
        return 0;

    ctx->stat_rx++;

    if (sigsetjmp(x11_io_jmp, 1) != 0) {
        x11_io_jmp_active = 0;
        ctx->x11.io_broken = 1;
        log_msg("X11", "X11 server disconnected during capture");
        return -1;
    }

    x11_io_jmp_active = 1;

    while (XPending(ctx->x11.dpy) > 0) {
        XEvent ev;
        XNextEvent(ctx->x11.dpy, &ev);
    }

    XWindowAttributes wa;
    x11_had_error = 0;
    if (!XGetWindowAttributes(ctx->x11.dpy, ctx->x11.root, &wa) || x11_had_error ||
        wa.width <= 0 || wa.height <= 0) {
        x11_io_jmp_active = 0;
        ctx->stat_fail++;
        maybe_log_stats(ctx, now);
        return 0;
    }

    if (wa.width != ctx->x11.width || wa.height != ctx->x11.height) {
        log_msg("X11", "Desktop resolution changed: %dx%d -> %dx%d",
                ctx->x11.width, ctx->x11.height, wa.width, wa.height);
        ctx->x11.width = wa.width;
        ctx->x11.height = wa.height;
        if (ctx->x11.use_shm && x11_setup_shm(&ctx->x11, wa.width, wa.height) < 0) {
            log_msg("X11", "Failed resizing SHM buffer; falling back to XGetImage");
            ctx->x11.use_shm = 0;
        }
    }

    XImage *img = NULL;
    int free_img = 0;
    x11_had_error = 0;
    if (ctx->x11.use_shm && ctx->x11.shm_attached && ctx->x11.shm_img) {
        if (XShmGetImage(ctx->x11.dpy, ctx->x11.root, ctx->x11.shm_img, 0, 0, AllPlanes) &&
            !x11_had_error) {
            img = ctx->x11.shm_img;
        }
    } else {
        img = XGetImage(ctx->x11.dpy, ctx->x11.root, 0, 0,
                        (unsigned int)wa.width, (unsigned int)wa.height,
                        AllPlanes, ZPixmap);
        if (img && !x11_had_error)
            free_img = 1;
        else if (img) {
            XDestroyImage(img);
            img = NULL;
        }
    }

    if (!img) {
        x11_io_jmp_active = 0;
        ctx->stat_fail++;
        if (should_log_err(ctx, now))
            log_msg("X11", "Failed to grab X11 root window image (%dx%d)", wa.width, wa.height);
        maybe_log_stats(ctx, now);
        return 0;
    }

    downscale_ximage_to_rgb24(img, ctx->packet + 88, ctx->out_w, ctx->out_h);
    if (free_img)
        XDestroyImage(img);
    x11_io_jmp_active = 0;
    ctx->render_path = RENDER_PATH_CPU;

    send_captured_frame(ctx, now);
    maybe_log_stats(ctx, now);
    return 0;
}

/*
 * Periodic PipeWire timer callback driving X11 root-window capture at ctx->fps.
 */
void on_x11_frame_timer(void *data, uint64_t expirations) {
    (void)expirations;
    struct bridge_ctx *ctx = data;
    if (x11_grab_and_send_tick(ctx) < 0)
        bridge_request_loop_exit(ctx);
}

/*
 * Gamescope XWayland root-window HDR feedback probe (Game Mode).
 *
 * When SteamOS Display HDR is enabled on an HDR panel/TV, Gamescope keeps the
 * physical DRM connector permanently in an HDR10 PQ output container
 * (DRM HDR_OUTPUT_METADATA eotf=2, GAMESCOPE_HDR_OUTPUT_FEEDBACK=1) even for
 * the Steam UI and SDR apps/games, while streaming BGRx over PipeWire without
 * SPA_FORMAT_VIDEO_transferFunction. Probing DRM HDR_OUTPUT_METADATA directly
 * during Gamescope capture would therefore falsely classify SDR apps (such as
 * DeckTube or Steam menus) as HDR.
 *
 * Like Steam's Performance Overlay (MangoHud), we query Gamescope's control
 * XWayland server (GAMESCOPE_XWAYLAND_SERVER_ID == 0, typically :0) for:
 *   - GAMESCOPE_HDR_OUTPUT_FEEDBACK: display HDR output active (1 vs 0)
 *   - GAMESCOPE_COLOR_APP_WANTS_HDR_FEEDBACK: focused app submitting HDR (1 vs 0)
 *   - GAMESCOPE_COLOR_APP_HDR_METADATA_FEEDBACK: per-app HDR metadata blob
 *
 * Returns 0 when Gamescope's control XWayland root window answered
 * authoritatively (writing HDR_TRANSFER_PQ or HDR_TRANSFER_SDR to *out_hdr),
 * or -1 if Gamescope's XWayland display is unavailable.
 */
static Display *gs_hdr_dpy = NULL;
static Window gs_hdr_root = 0;
static Atom gs_atom_pid = None;
static Atom gs_atom_srv_id = None;
static Atom gs_atom_hdr_out = None;
static Atom gs_atom_app_wants_hdr = None;
static Atom gs_atom_app_hdr_meta = None;

static int read_x11_cardinal_prop(Display *dpy, Window win, Atom prop, unsigned long *val_out) {
    if (!dpy || prop == None)
        return 0;
    Atom actual_type = None;
    int actual_fmt = 0;
    unsigned long nitems = 0, bytes_after = 0;
    unsigned char *data = NULL;
    x11_had_error = 0;
    int rc = XGetWindowProperty(dpy, win, prop, 0, 1, False, AnyPropertyType,
                                &actual_type, &actual_fmt, &nitems, &bytes_after, &data);
    int ok = 0;
    if (rc == Success && !x11_had_error && data) {
        if (actual_type != None && actual_fmt == 32 && nitems >= 1) {
            if (val_out)
                *val_out = *(const unsigned long *)data;
            ok = 1;
        }
        XFree(data);
    }
    return ok;
}

static int x11_prop_has_data(Display *dpy, Window win, Atom prop) {
    if (!dpy || prop == None)
        return 0;
    Atom actual_type = None;
    int actual_fmt = 0;
    unsigned long nitems = 0, bytes_after = 0;
    unsigned char *data = NULL;
    x11_had_error = 0;
    int rc = XGetWindowProperty(dpy, win, prop, 0, 1, False, AnyPropertyType,
                                &actual_type, &actual_fmt, &nitems, &bytes_after, &data);
    int has = 0;
    if (rc == Success && !x11_had_error && data) {
        has = (actual_type != None && nitems > 0) ? 1 : 0;
        XFree(data);
    }
    return has;
}

void gamescope_x11_close_hdr_probe(void) {
    if (!gs_hdr_dpy)
        return;
    XSetErrorHandler(x11_error_handler);
    XSetIOErrorHandler(x11_io_error_handler);
    if (sigsetjmp(x11_io_jmp, 1) == 0) {
        x11_io_jmp_active = 1;
        XCloseDisplay(gs_hdr_dpy);
    }
    x11_io_jmp_active = 0;
    gs_hdr_dpy = NULL;
    gs_hdr_root = 0;
    gs_atom_pid = None;
    gs_atom_srv_id = None;
    gs_atom_hdr_out = None;
    gs_atom_app_wants_hdr = None;
    gs_atom_app_hdr_meta = None;
}

static int gamescope_x11_open_hdr_probe(void) {
    const char *displays[4];
    int n_disp = 0;
    if (unix_socket_listening("/tmp/.X11-unix/X0"))
        displays[n_disp++] = ":0";
    if (unix_socket_listening("/tmp/.X11-unix/X1"))
        displays[n_disp++] = ":1";
    const char *env_disp = getenv("DISPLAY");
    if (env_disp && *env_disp)
        displays[n_disp++] = env_disp;

    if (n_disp == 0)
        return -1;

    char runtime_xauth[PATH_MAX] = {0};
    char home_xauth[PATH_MAX] = {0};
    const char *xauth_list[4];
    int n_xauth = 0;

    const char *env_xauth = getenv("XAUTHORITY");
    if (env_xauth && *env_xauth && access(env_xauth, R_OK) == 0)
        xauth_list[n_xauth++] = env_xauth;

    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    if (find_latest_xauth_in_dir(runtime_dir, runtime_xauth, sizeof(runtime_xauth)))
        xauth_list[n_xauth++] = runtime_xauth;

    const char *home = getenv("HOME");
    if (home && *home) {
        int n = snprintf(home_xauth, sizeof(home_xauth), "%s/.Xauthority", home);
        if (n > 0 && (size_t)n < sizeof(home_xauth) && access(home_xauth, R_OK) == 0)
            xauth_list[n_xauth++] = home_xauth;
    }
    xauth_list[n_xauth++] = NULL;

    for (int d = 0; d < n_disp; d++) {
        int dup_disp = 0;
        for (int prev = 0; prev < d; prev++) {
            if (strcmp(displays[prev], displays[d]) == 0) {
                dup_disp = 1;
                break;
            }
        }
        if (dup_disp)
            continue;

        for (int a = 0; a < n_xauth; a++) {
            if (xauth_list[a])
                setenv("XAUTHORITY", xauth_list[a], 1);
            else
                unsetenv("XAUTHORITY");

            Display *dpy = XOpenDisplay(displays[d]);
            if (!dpy)
                continue;

            Window root = DefaultRootWindow(dpy);
            Atom pid_atom = XInternAtom(dpy, "GAMESCOPE_PID", False);
            Atom srv_atom = XInternAtom(dpy, "GAMESCOPE_XWAYLAND_SERVER_ID", False);
            unsigned long gs_pid = 0, srv_id = 0;

            /* Gamescope publishes per-app HDR feedback atoms on its primary
             * control XWayland server (GAMESCOPE_XWAYLAND_SERVER_ID == 0). */
            if (!read_x11_cardinal_prop(dpy, root, pid_atom, &gs_pid) || gs_pid == 0 ||
                (read_x11_cardinal_prop(dpy, root, srv_atom, &srv_id) && srv_id != 0)) {
                XCloseDisplay(dpy);
                continue;
            }

            gs_hdr_dpy = dpy;
            gs_hdr_root = root;
            gs_atom_pid = pid_atom;
            gs_atom_srv_id = srv_atom;
            gs_atom_hdr_out = XInternAtom(dpy, "GAMESCOPE_HDR_OUTPUT_FEEDBACK", False);
            gs_atom_app_wants_hdr =
                XInternAtom(dpy, "GAMESCOPE_COLOR_APP_WANTS_HDR_FEEDBACK", False);
            gs_atom_app_hdr_meta =
                XInternAtom(dpy, "GAMESCOPE_COLOR_APP_HDR_METADATA_FEEDBACK", False);
            return 0;
        }
    }
    return -1;
}

int gamescope_x11_probe_app_hdr(enum hdr_transfer *out_hdr) {
    if (!out_hdr)
        return -1;

    XSetErrorHandler(x11_error_handler);
    XSetIOErrorHandler(x11_io_error_handler);

    if (sigsetjmp(x11_io_jmp, 1) != 0) {
        x11_io_jmp_active = 0;
        gs_hdr_dpy = NULL;
        gs_hdr_root = 0;
        return -1;
    }
    x11_io_jmp_active = 1;

    if (!gs_hdr_dpy && gamescope_x11_open_hdr_probe() < 0) {
        x11_io_jmp_active = 0;
        return -1;
    }

    unsigned long gs_pid = 0;
    if (!read_x11_cardinal_prop(gs_hdr_dpy, gs_hdr_root, gs_atom_pid, &gs_pid) || gs_pid == 0) {
        XCloseDisplay(gs_hdr_dpy);
        gs_hdr_dpy = NULL;
        gs_hdr_root = 0;
        x11_io_jmp_active = 0;
        return -1;
    }

    unsigned long hdr_out = 0;
    if (!read_x11_cardinal_prop(gs_hdr_dpy, gs_hdr_root, gs_atom_hdr_out, &hdr_out)) {
        x11_io_jmp_active = 0;
        return -1;
    }
    if (hdr_out == 0) {
        *out_hdr = HDR_TRANSFER_SDR;
        x11_io_jmp_active = 0;
        return 0;
    }

    unsigned long app_wants_hdr = 0;
    (void)read_x11_cardinal_prop(gs_hdr_dpy, gs_hdr_root, gs_atom_app_wants_hdr, &app_wants_hdr);
    int has_hdr_meta = x11_prop_has_data(gs_hdr_dpy, gs_hdr_root, gs_atom_app_hdr_meta);

    *out_hdr = (app_wants_hdr != 0 || has_hdr_meta) ? HDR_TRANSFER_PQ : HDR_TRANSFER_SDR;
    x11_io_jmp_active = 0;
    return 0;
}

#else /* !HYPERLED_ENABLE_X11 */

int x11_probe_available(void) {
    return 0;
}

void x11_close(struct x11_ctx *x) {
    (void)x;
}

int x11_open(struct x11_ctx *x) {
    (void)x;
    return -1;
}

void x11_update_timer_interval(struct bridge_ctx *ctx) {
    (void)ctx;
}

int x11_grab_and_send_tick(struct bridge_ctx *ctx) {
    (void)ctx;
    return -1;
}

void on_x11_frame_timer(void *data, uint64_t expirations) {
    (void)expirations;
    bridge_request_loop_exit((struct bridge_ctx *)data);
}

int gamescope_x11_probe_app_hdr(enum hdr_transfer *out_hdr) {
    (void)out_hdr;
    return -1;
}

void gamescope_x11_close_hdr_probe(void) {
}

#endif /* HYPERLED_ENABLE_X11 */

enum hdr_transfer pipewire_probe_fallback_hdr_transfer(const struct bridge_ctx *ctx) {
    if (ctx && ctx->active_source == CAPTURE_GAMESCOPE) {
        enum hdr_transfer gs_hdr = HDR_TRANSFER_SDR;
        if (gamescope_x11_probe_app_hdr(&gs_hdr) == 0)
            return gs_hdr;
    }
    return kms_probe_any_hdr_transfer();
}
