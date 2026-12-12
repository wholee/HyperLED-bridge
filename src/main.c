/*
 * main.c - CLI parsing, signal handling, core utilities, and daemon lifecycle loop.
 */

#define _GNU_SOURCE
#include "bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t running = 1;

static void handle_sig(int sig) {
    (void)sig;
    running = 0;
}

uint64_t now_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int should_log_err(struct bridge_ctx *ctx, uint64_t now) {
    if (ctx->verbose || ctx->last_err_ns == 0 || (now - ctx->last_err_ns) >= 5000000000ULL) {
        ctx->last_err_ns = now;
        return 1;
    }
    return 0;
}

void log_msg(const char *level, const char *fmt, ...) {
    struct timespec ts;
    struct tm tm_now;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm_now);

    fprintf(stderr, "[%02d:%02d:%02d.%03ld] [%s] ",
            tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec,
            ts.tv_nsec / 1000000L, level);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}


void bridge_request_loop_exit(struct bridge_ctx *ctx) {
#if HYPERLED_ENABLE_PIPEWIRE
    if (ctx && ctx->loop)
        pw_main_loop_quit(ctx->loop);
#else
    (void)ctx;
#endif
}

int bridge_has_active_pw_stream(const struct bridge_ctx *ctx) {
#if HYPERLED_ENABLE_PIPEWIRE
    return ctx && ctx->stream != NULL;
#else
    (void)ctx;
    return 0;
#endif
}

static void bridge_pw_init(int *argc, char ***argv) {
#if HYPERLED_ENABLE_PIPEWIRE
    pw_init(argc, argv);
#else
    (void)argc;
    (void)argv;
#endif
}

static void bridge_pw_deinit(void) {
#if HYPERLED_ENABLE_PIPEWIRE
    pw_deinit();
#endif
}

#if HYPERLED_ENABLE_PIPEWIRE
static void on_pw_signal(void *data, int signal_number) {
    struct bridge_ctx *ctx = data;
    log_msg("INIT", "Received signal %d; stopping gracefully...", signal_number);
    running = 0;
    bridge_request_loop_exit(ctx);
}
#endif

const char *capture_source_str(enum capture_source src) {
    switch (src) {
    case CAPTURE_GAMESCOPE:
        return "gamescope";
    case CAPTURE_KMS:
        return "kms";
    case CAPTURE_X11:
        return "x11";
    case CAPTURE_PORTAL:
        return "portal";
    default:
        return "none";
    }
}

const char *hdr_mode_str(enum hdr_mode mode) {
    switch (mode) {
    case HDR_MODE_PASSTHROUGH:
        return "passthrough";
    case HDR_MODE_ON:
        return "on";
    case HDR_MODE_OFF:
        return "off";
    case HDR_MODE_AUTO:
    default:
        return "auto";
    }
}

int parse_hdr_mode(const char *str, enum hdr_mode *out) {
    if (!str || !*str || !out)
        return -1;
    if (strcasecmp(str, "passthrough") == 0 || strcasecmp(str, "pass") == 0) {
        *out = HDR_MODE_PASSTHROUGH;
        return 0;
    }
    if (strcasecmp(str, "auto") == 0) {
        *out = HDR_MODE_AUTO;
        return 0;
    }
    if (strcasecmp(str, "on") == 0 || strcasecmp(str, "tonemap") == 0 || strcmp(str, "1") == 0) {
        *out = HDR_MODE_ON;
        return 0;
    }
    if (strcasecmp(str, "off") == 0 || strcmp(str, "0") == 0) {
        *out = HDR_MODE_OFF;
        return 0;
    }
    return -1;
}

int bridge_effective_hdr_active(const struct bridge_ctx *ctx) {
    if (!ctx || ctx->active_source == CAPTURE_NONE)
        return 0;
    return ctx->detected_hdr != HDR_TRANSFER_SDR ? 1 : 0;
}

int bridge_effective_shader_tonemap(const struct bridge_ctx *ctx) {
    if (!ctx)
        return 0;
    if (ctx->hdr_mode == HDR_MODE_ON)
        return ctx->detected_hdr == HDR_TRANSFER_HLG ? 2 : 1;
    if (ctx->hdr_mode == HDR_MODE_AUTO) {
        if (ctx->detected_hdr == HDR_TRANSFER_PQ)
            return 1;
        if (ctx->detected_hdr == HDR_TRANSFER_HLG)
            return 2;
    }
    return 0;
}

const char *dedup_mode_str(enum dedup_mode mode) {
    switch (mode) {
    case DEDUP_OFF:
        return "off";
    case DEDUP_ON:
        return "on";
    case DEDUP_AUTO:
    default:
        return "auto";
    }
}

const char *render_path_str(enum render_path path) {
    switch (path) {
    case RENDER_PATH_EGL:
        return "egl";
    case RENDER_PATH_CPU:
        return "cpu";
    case RENDER_PATH_NONE:
    default:
        return "none";
    }
}

int parse_dedup_mode(const char *str, enum dedup_mode *out) {
    if (!str || !*str || !out)
        return -1;
    if (strcasecmp(str, "auto") == 0) {
        *out = DEDUP_AUTO;
        return 0;
    }
    if (strcasecmp(str, "off") == 0 || strcmp(str, "0") == 0 || strcasecmp(str, "false") == 0) {
        *out = DEDUP_OFF;
        return 0;
    }
    if (strcasecmp(str, "on") == 0 || strcmp(str, "1") == 0 || strcasecmp(str, "true") == 0) {
        *out = DEDUP_ON;
        return 0;
    }
    return -1;
}


/*
 * Test whether a Unix stream socket path has an active listener (as opposed to
 * a stale socket file left behind on disk) using a non-blocking connect().
 */
int unix_socket_listening(const char *path) {
    struct sockaddr_un addr;
    if (!path || !*path || strlen(path) >= sizeof(addr.sun_path))
        return 0;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return 0;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    int err = errno;
    close(fd);
    return (rc == 0 || err == EAGAIN || err == EINPROGRESS) ? 1 : 0;
}

int gamescope_socket_exists(void) {
    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    if (!runtime_dir || !*runtime_dir)
        return 0;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int n = snprintf(path, sizeof(path), "%s/gamescope-0", runtime_dir);
    if (n < 0 || (size_t)n >= sizeof(path))
        return 0;
    return unix_socket_listening(path);
}

int wayland_desktop_socket_exists(void) {
    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    if (!runtime_dir || !*runtime_dir)
        return 0;

    static const char *const candidates[] = { "wayland-0", "wayland-1" };
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        int n = snprintf(path, sizeof(path), "%s/%s", runtime_dir, candidates[i]);
        if (n > 0 && (size_t)n < sizeof(path) && unix_socket_listening(path))
            return 1;
    }

    const char *wd = getenv("WAYLAND_DISPLAY");
    if (wd && *wd && strncmp(wd, "gamescope", 9) != 0) {
        if (wd[0] == '/')
            return unix_socket_listening(wd);
        int n = snprintf(path, sizeof(path), "%s/%s", runtime_dir, wd);
        if (n > 0 && (size_t)n < sizeof(path) && unix_socket_listening(path))
            return 1;
    }
    return 0;
}


#if HYPERLED_ENABLE_PIPEWIRE
/*
 * Fired periodically while waiting for the "gamescope" PipeWire node.
 * Probes Desktop Mode backends in priority order:
 *   1. DRM/KMS (silent, zero-copy GPU; requires CAP_SYS_ADMIN)
 *   2. X11     (Xorg root window via MIT-SHM / XGetImage)
 *   3. Portal  (Wayland xdg-desktop-portal ScreenCast, unless disabled/declined)
 * Sets ctx->pending_source and quits the discovery loop when a backend is ready.
 */
static void on_desktop_probe_timer(void *data, uint64_t expirations) {
    (void)expirations;
    struct bridge_ctx *ctx = data;
    if (!running || !ctx->waiting_for_node || ctx->target_id != SPA_ID_INVALID)
        return;
    if (ctx->paused || !ctx->desktop_capture)
        return;

    if (kms_probe_available(ctx)) {
        log_msg("INIT", "Desktop Mode (DRM/KMS) detected while 'gamescope' is absent; switching to silent KMS capture");
        ctx->pending_source = CAPTURE_KMS;
        bridge_request_loop_exit(ctx);
        return;
    }

    if (x11_probe_available()) {
        log_msg("INIT", "Desktop Mode (X11) detected while 'gamescope' is absent; switching to X11 capture");
        ctx->pending_source = CAPTURE_X11;
        bridge_request_loop_exit(ctx);
        return;
    }

    if (ctx->portal_capture && !ctx->portal_declined && portal_probe_available()) {
        log_msg("INIT", "Desktop Mode (Wayland) detected while 'gamescope' is absent; switching to ScreenCast portal");
        ctx->pending_source = CAPTURE_PORTAL;
        bridge_request_loop_exit(ctx);
        return;
    }
}
#else /* !HYPERLED_ENABLE_PIPEWIRE */
/*
 * Standalone poll()-driven supervisory loop used when PipeWire is disabled at
 * compile time (-DHYPERLED_ENABLE_PIPEWIRE=0, e.g. KMS-only appliance builds).
 * Multiplexes control-socket IPC, periodic KMS/X11 frame grabs, and 1 Hz
 * FlatBuffers keepalives with zero PipeWire or libsystemd dependency.
 */
static void run_poll_capture_loop(struct bridge_ctx *ctx) {
    while (running) {
        ctx->reconnect_stream = 0;
        ctx->active_source = CAPTURE_NONE;
        ctx->pending_source = CAPTURE_NONE;
        ctx->detected_hdr = HDR_TRANSFER_SDR;
        ctx->render_path = RENDER_PATH_NONE;
        ctx->next_frame_ns = 0;
        ctx->last_stats_ns = 0;
        ctx->last_err_ns = 0;
        ctx->last_reconnect_ns = 0;
        ctx->stat_rx = 0;
        ctx->stat_skipped = 0;
        ctx->stat_ok = 0;
        ctx->stat_fail = 0;
        ctx->stat_sent = 0;
        ctx->stat_dedup = 0;
        ctx->stat_keepalive = 0;
        ctx->stat_replies = 0;
        ctx->logged_first_buf = 0;
        ctx->logged_first_tx = 0;
        if (ctx->capture_inactive_since_ns == 0)
            ctx->capture_inactive_since_ns = now_monotonic_ns();

        if (ctx->paused) {
            drop_flatbuf_sock(ctx);
            sleep_interruptible(ctx, 500);
            continue;
        }

        if (ctx->desktop_capture) {
            if (ctx->egl.ready && kms_open(&ctx->kms, ctx->monitor_policy) == 0) {
                ctx->active_source = CAPTURE_KMS;
                ctx->detected_hdr = ctx->kms.hdr_eotf;
            } else if (x11_open(&ctx->x11) == 0) {
                ctx->active_source = CAPTURE_X11;
            }
        }

        if (ctx->active_source == CAPTURE_NONE) {
            process_keepalive_tick(ctx, now_monotonic_ns());
            log_msg("INIT", "No active KMS/X11 capture source found; retrying in 2s...");
            sleep_interruptible(ctx, 2000);
            continue;
        }

        ctx->capture_inactive_since_ns = 0;
        if (!ctx->paused && ctx->sock < 0) {
            ctx->sock = connect_flatbuf_startup(ctx);
            if (ctx->sock >= 0)
                ctx->last_tx_ns = 0;
        }

        uint64_t now = now_monotonic_ns();
        uint64_t next_grab_ns = now;
        uint64_t next_ka_ns = now + 1000000000ULL;

        while (running && !ctx->reconnect_stream) {
            int eff_fps = ctx->fps > 0 ? ctx->fps : 60;
            uint64_t grab_iv_ns = 1000000000ULL / (uint64_t)eff_fps;
            if (grab_iv_ns < 1000000ULL)
                grab_iv_ns = 1000000ULL;

            now = now_monotonic_ns();
            if (!ctx->paused && now >= next_grab_ns) {
                int tick_rc = (ctx->active_source == CAPTURE_KMS)
                    ? kms_grab_and_send_tick(ctx)
                    : x11_grab_and_send_tick(ctx);
                if (tick_rc < 0)
                    break;
                if (now > next_grab_ns + grab_iv_ns)
                    next_grab_ns = now + grab_iv_ns;
                else
                    next_grab_ns += grab_iv_ns;
            }

            now = now_monotonic_ns();
            if (now >= next_ka_ns) {
                process_keepalive_tick(ctx, now);
                next_ka_ns = now + 1000000000ULL;
            }

            now = now_monotonic_ns();
            uint64_t target_ns = ctx->paused ? next_ka_ns :
                (next_grab_ns < next_ka_ns ? next_grab_ns : next_ka_ns);
            int wait_ms = 0;
            if (target_ns > now) {
                uint64_t diff_ms = (target_ns - now + 999999ULL) / 1000000ULL;
                wait_ms = diff_ms > 250 ? 250 : (int)diff_ms;
            }

            struct pollfd pfd = { .fd = ctx->ctl_fd, .events = POLLIN };
            int nfds = ctx->ctl_fd >= 0 ? 1 : 0;
            int prc = poll(nfds ? &pfd : NULL, (nfds_t)nfds, wait_ms);
            if (prc > 0 && (pfd.revents & POLLIN)) {
                int was_paused = ctx->paused;
                int prev_fps = ctx->fps;
                accept_ctl_command(ctx);
                if ((was_paused && !ctx->paused) || ctx->fps != prev_fps)
                    next_grab_ns = now_monotonic_ns();
            }
        }

        int had_frames = (ctx->stat_ok > 0);
        int reconnect_now = ctx->reconnect_stream;
        kms_close(&ctx->kms);
        x11_close(&ctx->x11);
        ctx->active_source = CAPTURE_NONE;
        ctx->capture_inactive_since_ns = now_monotonic_ns();

        if (!running || ctx->paused)
            drop_flatbuf_sock(ctx);
        else if (ctx->sock >= 0)
            process_keepalive_tick(ctx, now_monotonic_ns());

        if (running)
            sleep_interruptible(ctx, reconnect_now ? 20 : (had_frames ? 150 : 2000));
    }
}
#endif /* HYPERLED_ENABLE_PIPEWIRE */

int parse_int_range(const char *str, int min_val, int max_val, int *out) {
    if (!str || !*str)
        return -1;
    char *end = NULL;
    errno = 0;
    long val = strtol(str, &end, 10);
    if (errno != 0 || *end != '\0' || val < min_val || val > max_val)
        return -1;
    *out = (int)val;
    return 0;
}

int parse_u64_range(const char *str, uint64_t min_val, uint64_t max_val, uint64_t *out) {
    if (!str || !*str || *str == '-')
        return -1;
    char *end = NULL;
    errno = 0;
    unsigned long long val = strtoull(str, &end, 10);
    if (errno != 0 || *end != '\0' || (uint64_t)val < min_val || (uint64_t)val > max_val)
        return -1;
    *out = (uint64_t)val;
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [-u unix_sock] [-i host] [-p port] [-t ms] [-T ms] [-w width] [-h height] [-f fps] [-a appid] [-D] [-N] [-m policy] [-H mode] [-O origin] [-y prio] [-s ctl_sock] [-P|-R|-S|-q] [-v]\n"
            "  -u  FlatBuffers server UNIX socket (takes precedence over -i, env: FLATBUF_UNIX_SOCK)\n"
            "  -i  FlatBuffers server host        (default: %s, env: FLATBUF_HOST)\n"
            "  -p  FlatBuffers TCP port             (default: %d, env: FLATBUF_PORT)\n"
            "  -t  Startup TCP connect timeout ms   (default: %d, env: FLATBUF_STARTUP_TIMEOUT_MS)\n"
            "  -T  Runtime TCP connect timeout ms   (default: %d, env: FLATBUF_RUNTIME_TIMEOUT_MS)\n"
            "  -w  Output width in pixels           (default: %d, env: FLATBUF_WIDTH)\n"
            "  -h  Output height in pixels          (default: %d, env: FLATBUF_HEIGHT)\n"
            "  -f  Max frame rate, 0=none           (default: %d, env: FLATBUF_FPS)\n"
            "  -a  Gamescope focus AppID: 0=composite with overlay, >0=game only (default: %" PRIu64 ", env: FLATBUF_APPID)\n"
            "  -D  Disable Desktop Mode capture   (env: FLATBUF_DESKTOP_CAPTURE=0)\n"
            "  -N  Never request Wayland ScreenCast portal sharing (env: FLATBUF_PORTAL_CAPTURE=0)\n"
            "  -m  KMS monitor policy: auto|external|internal|<connector> (default: auto, env: FLATBUF_MONITOR)\n"
            "  -H  HDR handling mode: auto|passthrough|on|off (default: auto, env: FLATBUF_HDR_MODE)\n"
            "  -O  FlatBuffers Register origin name (default: %s, env: FLATBUF_ORIGIN)\n"
            "  -y  FlatBuffers Register priority 100..199 (default: %d, env: FLATBUF_PRIORITY)\n"
            "  -s  Control UNIX socket path, or '-' to disable (env: FLATBUF_CTL_SOCK)\n"
            "  -P  Pause active instance (keeps PipeWire stream attached)\n"
            "  -R  Resume active instance (updates only explicitly passed CLI flags)\n"
            "  -S  Query active instance status\n"
            "  -q  Gracefully stop running instance and wait for exit\n"
            "  -v  Verbose per-frame logging        (env: FLATBUF_VERBOSE=1)\n",
            prog, DEFAULT_HOST, DEFAULT_PORT,
            DEFAULT_STARTUP_TIMEOUT_MS, DEFAULT_RUNTIME_TIMEOUT_MS,
            DEFAULT_W, DEFAULT_H, DEFAULT_FPS, DEFAULT_APPID,
            DEFAULT_ORIGIN, DEFAULT_PRIORITY);
}

int main(int argc, char *argv[]) {
    setvbuf(stderr, NULL, _IONBF, 0);
    bridge_pw_init(&argc, &argv);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    const char *host = getenv("FLATBUF_HOST");
    if (!host || !*host)
        host = DEFAULT_HOST;

    const char *unix_sock = getenv("FLATBUF_UNIX_SOCK");
    if (!unix_sock)
        unix_sock = "";

    const char *ctl_override = NULL;
    const char *monitor_policy = getenv("FLATBUF_MONITOR");
    if (!monitor_policy || !*monitor_policy || strcasecmp(monitor_policy, "next") == 0)
        monitor_policy = "auto";
    enum hdr_mode hdr_mode = HDR_MODE_AUTO;
    const char *env_hdr_mode = getenv("FLATBUF_HDR_MODE");
    if (env_hdr_mode && *env_hdr_mode && parse_hdr_mode(env_hdr_mode, &hdr_mode) < 0) {
        fprintf(stderr, "Invalid FLATBUF_HDR_MODE: %s (expected passthrough|auto|on|off)\n", env_hdr_mode);
        return 1;
    }
    const char *origin = getenv("FLATBUF_ORIGIN");
    if (!origin || !*origin)
        origin = DEFAULT_ORIGIN;
    int priority = DEFAULT_PRIORITY;
    enum dedup_mode dedup_mode = DEDUP_AUTO;
    const char *env_dedup = getenv("FLATBUF_DEDUP");
    if (env_dedup && *env_dedup && parse_dedup_mode(env_dedup, &dedup_mode) < 0) {
        fprintf(stderr, "Invalid FLATBUF_DEDUP: %s (expected auto|on|off|1|0)\n", env_dedup);
        return 1;
    }
    int port = DEFAULT_PORT;
    int startup_timeout_ms = DEFAULT_STARTUP_TIMEOUT_MS;
    int runtime_timeout_ms = DEFAULT_RUNTIME_TIMEOUT_MS;
    int width = DEFAULT_W;
    int height = DEFAULT_H;
    int fps = DEFAULT_FPS;
    uint64_t focus_appid = DEFAULT_APPID;
    int desktop_capture = 1;
    int portal_capture = 1;
    int verbose = 0;
    bool cli_has_host = false;
    bool cli_has_unix_sock = false;
    bool cli_has_port = false;
    bool cli_has_startup_ms = false;
    bool cli_has_runtime_ms = false;
    bool cli_has_width = false;
    bool cli_has_height = false;
    bool cli_has_fps = false;
    bool cli_has_appid = false;
    bool cli_has_desktop = false;
    bool cli_has_portal = false;
    bool cli_has_monitor = false;
    bool cli_has_hdr = false;
    bool cli_has_origin = false;
    bool cli_has_priority = false;
    bool cli_has_verbose = false;
    enum ctl_mode mode = CTL_RUN;

    const char *env_val;
    if ((env_val = getenv("FLATBUF_PORT")) && parse_int_range(env_val, 1, 65535, &port) < 0) {
        fprintf(stderr, "Invalid FLATBUF_PORT: %s\n", env_val);
        return 1;
    }
    if ((env_val = getenv("FLATBUF_STARTUP_TIMEOUT_MS")) &&
        parse_int_range(env_val, 1, 60000, &startup_timeout_ms) < 0) {
        fprintf(stderr, "Invalid FLATBUF_STARTUP_TIMEOUT_MS: %s\n", env_val);
        return 1;
    }
    if ((env_val = getenv("FLATBUF_RUNTIME_TIMEOUT_MS")) &&
        parse_int_range(env_val, 1, 60000, &runtime_timeout_ms) < 0) {
        fprintf(stderr, "Invalid FLATBUF_RUNTIME_TIMEOUT_MS: %s\n", env_val);
        return 1;
    }
    if ((env_val = getenv("FLATBUF_WIDTH")) && parse_int_range(env_val, 1, 3840, &width) < 0) {
        fprintf(stderr, "Invalid FLATBUF_WIDTH: %s\n", env_val);
        return 1;
    }
    if ((env_val = getenv("FLATBUF_HEIGHT")) && parse_int_range(env_val, 1, 2160, &height) < 0) {
        fprintf(stderr, "Invalid FLATBUF_HEIGHT: %s\n", env_val);
        return 1;
    }
    if ((env_val = getenv("FLATBUF_FPS")) && parse_int_range(env_val, 0, 240, &fps) < 0) {
        fprintf(stderr, "Invalid FLATBUF_FPS: %s\n", env_val);
        return 1;
    }
    if ((env_val = getenv("FLATBUF_APPID")) &&
        parse_u64_range(env_val, 0, (uint64_t)INT64_MAX, &focus_appid) < 0) {
        fprintf(stderr, "Invalid FLATBUF_APPID: %s\n", env_val);
        return 1;
    }
    if ((env_val = getenv("FLATBUF_PRIORITY")) &&
        parse_int_range(env_val, 100, 199, &priority) < 0) {
        fprintf(stderr, "Invalid FLATBUF_PRIORITY: %s (expected 100..199)\n", env_val);
        return 1;
    }
    if ((env_val = getenv("FLATBUF_DESKTOP_CAPTURE")) && strcmp(env_val, "0") == 0)
        desktop_capture = 0;
    if ((env_val = getenv("FLATBUF_PORTAL_CAPTURE")) && strcmp(env_val, "0") == 0)
        portal_capture = 0;
    if ((env_val = getenv("FLATBUF_VERBOSE")) && strcmp(env_val, "1") == 0)
        verbose = 1;

    int opt;
    while ((opt = getopt(argc, argv, "u:i:p:t:T:w:h:f:a:DNm:H:O:y:s:PRSqv")) != -1) {
        switch (opt) {
        case 'u':
            unix_sock = optarg;
            cli_has_unix_sock = true;
            break;
        case 'i':
            host = optarg;
            cli_has_host = true;
            break;
        case 'p':
            if (parse_int_range(optarg, 1, 65535, &port) < 0) {
                fprintf(stderr, "Invalid port: %s\n", optarg);
                return 1;
            }
            cli_has_port = true;
            break;
        case 't':
            if (parse_int_range(optarg, 1, 60000, &startup_timeout_ms) < 0) {
                fprintf(stderr, "Invalid startup connect timeout: %s\n", optarg);
                return 1;
            }
            cli_has_startup_ms = true;
            break;
        case 'T':
            if (parse_int_range(optarg, 1, 60000, &runtime_timeout_ms) < 0) {
                fprintf(stderr, "Invalid runtime connect timeout: %s\n", optarg);
                return 1;
            }
            cli_has_runtime_ms = true;
            break;
        case 'w':
            if (parse_int_range(optarg, 1, 3840, &width) < 0) {
                fprintf(stderr, "Invalid width: %s\n", optarg);
                return 1;
            }
            cli_has_width = true;
            break;
        case 'h':
            if (parse_int_range(optarg, 1, 2160, &height) < 0) {
                fprintf(stderr, "Invalid height: %s\n", optarg);
                return 1;
            }
            cli_has_height = true;
            break;
        case 'f':
            if (parse_int_range(optarg, 0, 240, &fps) < 0) {
                fprintf(stderr, "Invalid fps: %s\n", optarg);
                return 1;
            }
            cli_has_fps = true;
            break;
        case 'a':
            if (parse_u64_range(optarg, 0, (uint64_t)INT64_MAX, &focus_appid) < 0) {
                fprintf(stderr, "Invalid focus AppID: %s\n", optarg);
                return 1;
            }
            cli_has_appid = true;
            break;
        case 'D':
            desktop_capture = 0;
            cli_has_desktop = true;
            break;
        case 'N':
            portal_capture = 0;
            cli_has_portal = true;
            break;
        case 'm':
            monitor_policy = optarg;
            cli_has_monitor = true;
            break;
        case 'H':
            if (parse_hdr_mode(optarg, &hdr_mode) < 0) {
                fprintf(stderr, "Invalid HDR mode: %s (expected passthrough|auto|on|off)\n", optarg);
                return 1;
            }
            cli_has_hdr = true;
            break;
        case 'O':
            if (!*optarg || strlen(optarg) > 63) {
                fprintf(stderr, "Invalid origin (must be 1..63 chars): %s\n", optarg);
                return 1;
            }
            origin = optarg;
            cli_has_origin = true;
            break;
        case 'y':
            if (parse_int_range(optarg, 100, 199, &priority) < 0) {
                fprintf(stderr, "Invalid priority (expected 100..199): %s\n", optarg);
                return 1;
            }
            cli_has_priority = true;
            break;
        case 's':
            ctl_override = optarg;
            break;
        case 'P':
            mode = CTL_PAUSE;
            break;
        case 'R':
            mode = CTL_RESUME;
            break;
        case 'S':
            mode = CTL_STATUS;
            break;
        case 'q':
            mode = CTL_QUIT;
            break;
        case 'v':
            verbose = 1;
            cli_has_verbose = true;
            break;
        default:
            print_usage(argv[0]);
            return 1;
        }
    }

    if (cli_has_host && !cli_has_unix_sock)
        unix_sock = "";

    if (strlen(unix_sock) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        fprintf(stderr, "FlatBuffers UNIX socket path too long: %s\n", unix_sock);
        return 1;
    }

    char ctl_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    resolve_ctl_path(ctl_override, ctl_path, sizeof(ctl_path));
    int ctl_disabled = (strcmp(ctl_path, "-") == 0);

    if (mode != CTL_RUN) {
        if (ctl_disabled) {
            fprintf(stderr, "Cannot send control command when control socket is disabled (-s -)\n");
            bridge_pw_deinit();
            return 1;
        }
        int rc = 1;
        if (mode == CTL_QUIT) {
            rc = send_ctl_command(ctl_path, "QUIT\n", "Bridge stopped gracefully");
        } else if (mode == CTL_PAUSE) {
            rc = send_ctl_command(ctl_path, "PAUSE\n", "Bridge paused");
        } else if (mode == CTL_STATUS) {
            rc = send_ctl_command(ctl_path, "STATUS\n", NULL);
        } else if (mode == CTL_RESUME) {
            bool any_partial = cli_has_unix_sock || cli_has_host || cli_has_port ||
                               cli_has_startup_ms || cli_has_runtime_ms ||
                               cli_has_width || cli_has_height || cli_has_fps ||
                               cli_has_appid || cli_has_desktop || cli_has_portal ||
                               cli_has_monitor || cli_has_hdr || cli_has_origin ||
                               cli_has_priority || cli_has_verbose;
            if (!any_partial) {
                rc = send_ctl_command(ctl_path, "RESUME\n", "Bridge resumed");
            } else {
                char set_cmd[768];
                size_t pos = (size_t)snprintf(set_cmd, sizeof(set_cmd), "SET resume=1");
                if (cli_has_unix_sock && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " unix_sock=%s", unix_sock[0] ? unix_sock : "-");
                if (cli_has_host && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos, " host=%s", host);
                if (cli_has_port && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos, " port=%d", port);
                if (cli_has_startup_ms && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " startup_timeout_ms=%d", startup_timeout_ms);
                if (cli_has_runtime_ms && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " runtime_timeout_ms=%d", runtime_timeout_ms);
                if (cli_has_width && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos, " width=%d", width);
                if (cli_has_height && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos, " height=%d", height);
                if (cli_has_fps && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos, " fps=%d", fps);
                if (cli_has_appid && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " appid=%" PRIu64, focus_appid);
                if (cli_has_desktop && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " desktop_capture=%d", desktop_capture);
                if (cli_has_portal && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " portal_capture=%d", portal_capture);
                if (cli_has_monitor && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " monitor=%s", monitor_policy);
                if (cli_has_hdr && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " hdr_mode=%s", hdr_mode_str(hdr_mode));
                if (cli_has_origin && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " origin=%s", origin);
                if (cli_has_priority && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " priority=%d", priority);
                if (cli_has_verbose && pos < sizeof(set_cmd))
                    pos += (size_t)snprintf(set_cmd + pos, sizeof(set_cmd) - pos,
                                            " verbose=%d", verbose);
                if (pos + 2 >= sizeof(set_cmd)) {
                    fprintf(stderr, "SET command too long\n");
                    bridge_pw_deinit();
                    return 1;
                }
                set_cmd[pos++] = '\n';
                set_cmd[pos] = '\0';
                rc = send_ctl_command(ctl_path, set_cmd, "Bridge resumed");
            }
        }
        bridge_pw_deinit();
        return rc;
    }

    size_t out_bytes = (size_t)width * (size_t)height * 3;
    struct bridge_ctx ctx = {
        .port = port,
        .startup_connect_timeout_ms = startup_timeout_ms,
        .runtime_connect_timeout_ms = runtime_timeout_ms,
        .out_w = (int32_t)width,
        .out_h = (int32_t)height,
        .fps = fps,
        .focus_appid = focus_appid,
        .desktop_capture = desktop_capture,
        .portal_capture = portal_capture,
        .hdr_mode = hdr_mode,
        .priority = priority,
        .dedup_mode = dedup_mode,
        .verbose = verbose,
        .min_interval_ns = fps > 0 ? (1000000000ULL / (uint64_t)fps) : 0,
        .packet_size = 88 + out_bytes,
        .packet = calloc(1, 88 + out_bytes),
        .rgba_tmp = malloc((size_t)width * (size_t)height * 4),
        .prev_rgb = malloc(out_bytes),
        .sock = -1,
        .sock_connecting = -1,
        .ctl_fd = -1,
        .ctl_client_fd = -1,
        .kms = { .fd = -1 },
        .portal = { .pw_fd = -1 },
    };
    snprintf(ctx.host, sizeof(ctx.host), "%s", host);
    snprintf(ctx.unix_sock, sizeof(ctx.unix_sock), "%s", unix_sock);
    snprintf(ctx.origin, sizeof(ctx.origin), "%s", origin);
    snprintf(ctx.monitor_policy, sizeof(ctx.monitor_policy), "%s",
             strcasecmp(monitor_policy, "next") == 0 ? "auto" : monitor_policy);

    if (!ctx.packet || !ctx.rgba_tmp || !ctx.prev_rgb) {
        perror("malloc");
        free(ctx.packet);
        free(ctx.rgba_tmp);
        free(ctx.prev_rgb);
        return 1;
    }

    if (!ctl_disabled) {
        int ctl_rc = create_ctl_socket(ctl_path);
        if (ctl_rc < 0) {
            log_msg("INIT",
                    ctl_rc == -EADDRINUSE
                        ? "Exiting: another hyperled-bridge instance is already running on '%s' (pass -s <path> or -s - to run multiple instances)"
                        : "Exiting: failed to bind control socket '%s' (pass -s - to run without a control socket)",
                    ctl_path);
            free(ctx.packet);
            free(ctx.rgba_tmp);
            free(ctx.prev_rgb);
            bridge_pw_deinit();
            return 1;
        }
        ctx.ctl_fd = ctl_rc;
    }

    if (ctx.unix_sock[0] != '\0') {
        log_msg("INIT", "Starting bridge: target=unix:%s res=%dx%d fps=%d focus_appid=%" PRIu64 " (%s) packet=%zuB ctl='%s' XDG_RUNTIME_DIR='%s'",
                ctx.unix_sock, ctx.out_w, ctx.out_h, ctx.fps, ctx.focus_appid,
                ctx.focus_appid == 0 ? "composite" : "game-only",
                ctx.packet_size,
                ctx.ctl_fd >= 0 ? ctl_path : "(disabled)",
                getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "(unset)");
    } else {
        log_msg("INIT", "Starting bridge: target=%s:%d tcp_timeout(startup=%dms, runtime=%dms) res=%dx%d fps=%d focus_appid=%" PRIu64 " (%s) packet=%zuB ctl='%s' XDG_RUNTIME_DIR='%s'",
                ctx.host, ctx.port, ctx.startup_connect_timeout_ms, ctx.runtime_connect_timeout_ms,
                ctx.out_w, ctx.out_h, ctx.fps, ctx.focus_appid,
                ctx.focus_appid == 0 ? "composite" : "game-only",
                ctx.packet_size,
                ctx.ctl_fd >= 0 ? ctl_path : "(disabled)",
                getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "(unset)");
    }

    init_flatbuf_header(ctx.packet, ctx.out_w, ctx.out_h, (uint32_t)out_bytes);

    if (init_egl(&ctx.egl, ctx.out_w, ctx.out_h) < 0) {
        destroy_egl(&ctx.egl);
        log_msg("EGL", "EGL unavailable; falling back to CPU buffers only");
    }

#if HYPERLED_ENABLE_PIPEWIRE
    /*
     * Main supervisory loop: each iteration establishes a fresh PipeWire main
     * loop and core connection, runs the discovery phase (waiting for Gamescope
     * or a Desktop Mode backend), executes the selected capture backend until
     * it exits or is preempted, tears down PipeWire resources cleanly, and
     * sleeps briefly (20ms on explicit switch/reconnect, 150ms after a healthy
     * session, 2000ms on idle/error) before re-probing.
     */
    while (running) {
        ctx.target_id = SPA_ID_INVALID;
        ctx.has_format = 0;
        ctx.fixating_mod = 0;
        ctx.waiting_for_node = 0;
        ctx.core_error = 0;
        ctx.reconnect_stream = 0;
        ctx.draining_stream = 0;
        ctx.drain_sync_seq = 0;
        ctx.drain_sync_done = 0;
        ctx.active_source = CAPTURE_NONE;
        ctx.pending_source = CAPTURE_NONE;
        ctx.detected_hdr = HDR_TRANSFER_SDR;
        ctx.render_path = RENDER_PATH_NONE;
        ctx.pw_has_explicit_transfer = 0;
        ctx.next_frame_ns = 0;
        ctx.last_stats_ns = 0;
        ctx.last_err_ns = 0;
        ctx.last_reconnect_ns = 0;
        ctx.stat_rx = 0;
        ctx.stat_skipped = 0;
        ctx.stat_ok = 0;
        ctx.stat_fail = 0;
        ctx.stat_sent = 0;
        ctx.stat_dedup = 0;
        ctx.stat_keepalive = 0;
        ctx.stat_replies = 0;
        ctx.logged_first_buf = 0;
        ctx.logged_first_tx = 0;
        if (ctx.capture_inactive_since_ns == 0)
            ctx.capture_inactive_since_ns = now_monotonic_ns();

        if (ctx.paused) {
            drop_flatbuf_sock(&ctx);
        } else if (ctx.sock >= 0) {
            process_keepalive_tick(&ctx, now_monotonic_ns());
        }

        ctx.loop = pw_main_loop_new(NULL);
        struct pw_loop *pw_loop = pw_main_loop_get_loop(ctx.loop);
        struct spa_source *sigint_src = pw_loop_add_signal(pw_loop, SIGINT, on_pw_signal, &ctx);
        struct spa_source *sigterm_src = pw_loop_add_signal(pw_loop, SIGTERM, on_pw_signal, &ctx);
        struct spa_source *ctl_src = ctx.ctl_fd >= 0
            ? pw_loop_add_io(pw_loop, ctx.ctl_fd, SPA_IO_IN, false, on_ctl_io, &ctx)
            : NULL;
        struct spa_source *keepalive_timer =
            pw_loop_add_timer(pw_loop, on_keepalive_timer, &ctx);
        if (keepalive_timer) {
            struct timespec ts = { .tv_sec = 1, .tv_nsec = 0 };
            pw_loop_update_timer(pw_loop, keepalive_timer, &ts, &ts, false);
        }
        ctx.desktop_probe_timer = pw_loop_add_timer(pw_loop, on_desktop_probe_timer, &ctx);

        struct pw_context *pw_ctx = pw_context_new(pw_loop, NULL, 0);
        ctx.core = pw_context_connect(pw_ctx, NULL, 0);
        if (!ctx.core) {
            log_msg("PW", "pw_context_connect failed: %s (check XDG_RUNTIME_DIR)", strerror(errno));
            pw_context_destroy(pw_ctx);
            if (ctx.desktop_probe_timer) {
                pw_loop_destroy_source(pw_loop, ctx.desktop_probe_timer);
                ctx.desktop_probe_timer = NULL;
            }
            if (keepalive_timer)
                pw_loop_destroy_source(pw_loop, keepalive_timer);
            if (ctl_src)
                pw_loop_destroy_source(pw_loop, ctl_src);
            if (sigint_src)
                pw_loop_destroy_source(pw_loop, sigint_src);
            if (sigterm_src)
                pw_loop_destroy_source(pw_loop, sigterm_src);
            pw_main_loop_destroy(ctx.loop);
            ctx.loop = NULL;
            if (!running || ctx.paused)
                drop_flatbuf_sock(&ctx);
            sleep_interruptible(&ctx, 2000);
            continue;
        }

        log_msg("PW", "Connected to PipeWire core; scanning registry for 'gamescope' node...");
        pw_core_add_listener(ctx.core, &ctx.core_listener, &core_events, &ctx);
        ctx.registry = pw_core_get_registry(ctx.core, PW_VERSION_REGISTRY, 0);
        pw_registry_add_listener(ctx.registry, &ctx.registry_listener, &registry_events, &ctx);
        ctx.sync_seq = pw_core_sync(ctx.core, PW_ID_CORE, 0);
        pw_main_loop_run(ctx.loop);

        /* Disarm desktop probe timer once discovery phase ends */
        if (ctx.desktop_probe_timer) {
            struct timespec zero_ts = { .tv_sec = 0, .tv_nsec = 0 };
            pw_loop_update_timer(pw_loop, ctx.desktop_probe_timer, &zero_ts, &zero_ts, false);
        }
        ctx.waiting_for_node = 0;

        int switch_immediately = 0;

        if (running && !ctx.core_error && !ctx.reconnect_stream && ctx.target_id != SPA_ID_INVALID) {
            /* Priority 1: Gamescope (Game Mode). Keep registry attached to detect node removal. */
            ctx.portal_declined = 0;
            ctx.active_source = CAPTURE_GAMESCOPE;
            ctx.capture_inactive_since_ns = 0;

            if (!ctx.paused && ctx.sock < 0) {
                ctx.sock = connect_flatbuf_startup(&ctx);
                if (ctx.sock >= 0)
                    ctx.last_tx_ns = 0;
            }

            log_msg("PW", "Connecting stream to 'gamescope' node id=%u (focus_appid=%" PRIu64 ")...",
                    ctx.target_id, ctx.focus_appid);
            run_pipewire_stream(&ctx, pw_loop, ctx.target_id, ctx.focus_appid);
            gamescope_x11_close_hdr_probe();
            ctx.active_source = CAPTURE_NONE;
            ctx.capture_inactive_since_ns = now_monotonic_ns();
        } else if (running && !ctx.core_error && !ctx.reconnect_stream &&
                   ctx.pending_source == CAPTURE_KMS) {
            /* Priority 2: Silent DRM/KMS Desktop Mode (keep PipeWire registry attached to detect Gamescope return) */
            if (kms_open(&ctx.kms, ctx.monitor_policy) == 0) {
                ctx.active_source = CAPTURE_KMS;
                ctx.capture_inactive_since_ns = 0;

                if (!ctx.paused && ctx.sock < 0) {
                    ctx.sock = connect_flatbuf_startup(&ctx);
                    if (ctx.sock >= 0)
                        ctx.last_tx_ns = 0;
                }

                ctx.kms_timer = pw_loop_add_timer(pw_loop, on_kms_frame_timer, &ctx);
                ctx.detected_hdr = ctx.kms.hdr_eotf;
                if (ctx.kms_timer) {
                    kms_update_timer_interval(&ctx);
                    pw_main_loop_run(ctx.loop);
                    pw_loop_destroy_source(pw_loop, ctx.kms_timer);
                    ctx.kms_timer = NULL;
                }
                kms_close(&ctx.kms);
                ctx.active_source = CAPTURE_NONE;
                ctx.capture_inactive_since_ns = now_monotonic_ns();
                if (ctx.target_id != SPA_ID_INVALID) {
                    log_msg("INIT", "Gamescope appeared while in KMS capture; switching to Gamescope");
                    switch_immediately = 1;
                }
            } else {
                log_msg("KMS", "Failed to open DRM/KMS device for desktop capture");
            }
        } else if (running && !ctx.core_error && !ctx.reconnect_stream &&
                   ctx.pending_source == CAPTURE_X11) {
            /* Priority 2: X11 Desktop Mode (keep PipeWire registry attached to detect Gamescope return) */
            if (x11_open(&ctx.x11) == 0) {
                ctx.active_source = CAPTURE_X11;
                ctx.capture_inactive_since_ns = 0;

                if (!ctx.paused && ctx.sock < 0) {
                    ctx.sock = connect_flatbuf_startup(&ctx);
                    if (ctx.sock >= 0)
                        ctx.last_tx_ns = 0;
                }

                ctx.x11_timer = pw_loop_add_timer(pw_loop, on_x11_frame_timer, &ctx);
                if (ctx.x11_timer) {
                    x11_update_timer_interval(&ctx);
                    pw_main_loop_run(ctx.loop);
                    pw_loop_destroy_source(pw_loop, ctx.x11_timer);
                    ctx.x11_timer = NULL;
                }
                x11_close(&ctx.x11);
                ctx.active_source = CAPTURE_NONE;
                ctx.capture_inactive_since_ns = now_monotonic_ns();
                if (ctx.target_id != SPA_ID_INVALID) {
                    log_msg("INIT", "Gamescope appeared while in X11 capture; switching to Gamescope");
                    switch_immediately = 1;
                }
            } else {
                log_msg("X11", "Failed to open X11 display for desktop capture");
            }
        } else if (running && !ctx.core_error && !ctx.reconnect_stream &&
                   ctx.pending_source == CAPTURE_PORTAL) {
            /* Priority 3: Wayland Desktop Mode (xdg-desktop-portal ScreenCast -> PipeWire) */
            spa_hook_remove(&ctx.registry_listener);
            pw_proxy_destroy((struct pw_proxy *)ctx.registry);
            ctx.registry = NULL;
            spa_hook_remove(&ctx.core_listener);
            pw_core_disconnect(ctx.core);
            ctx.core = NULL;
            pw_context_destroy(pw_ctx);
            pw_ctx = NULL;

            int prc = portal_start_session(&ctx);
            if (prc == 1) {
                ctx.portal_declined = 1;
            } else if (prc == 0 && running && !ctx.paused) {
                pw_ctx = pw_context_new(pw_loop, NULL, 0);
                ctx.core = pw_context_connect_fd(pw_ctx, ctx.portal.pw_fd, NULL, 0);
                if (!ctx.core) {
                    log_msg("PORTAL", "pw_context_connect_fd failed: %s", strerror(errno));
                    portal_close_session(&ctx.portal);
                } else {
                    ctx.portal.pw_fd = -1; /* owned by PipeWire core now */
                    pw_core_add_listener(ctx.core, &ctx.core_listener, &core_events, &ctx);
                    ctx.active_source = CAPTURE_PORTAL;
                    ctx.capture_inactive_since_ns = 0;

                    if (!ctx.paused && ctx.sock < 0) {
                        ctx.sock = connect_flatbuf_startup(&ctx);
                        if (ctx.sock >= 0)
                            ctx.last_tx_ns = 0;
                    }

                    log_msg("PORTAL", "Connecting PipeWire stream to portal node id=%u...",
                            ctx.portal.node_id);
                    run_pipewire_stream(&ctx, pw_loop, ctx.portal.node_id, 0);
                    ctx.active_source = CAPTURE_NONE;
                    ctx.capture_inactive_since_ns = now_monotonic_ns();
                    portal_close_session(&ctx.portal);
                    if (gamescope_socket_exists())
                        switch_immediately = 1;
                }
            }
        } else if (running && !ctx.core_error && !ctx.reconnect_stream) {
            log_msg("PW", "No capture source found; retrying in 2s...");
        }

        if (ctx.registry) {
            spa_hook_remove(&ctx.registry_listener);
            pw_proxy_destroy((struct pw_proxy *)ctx.registry);
            ctx.registry = NULL;
        }

        int reconnect_now = ctx.reconnect_stream || switch_immediately;
        int had_frames = (ctx.stat_ok > 0);

        if (ctx.core) {
            spa_hook_remove(&ctx.core_listener);
            pw_core_disconnect(ctx.core);
            ctx.core = NULL;
        }
        if (pw_ctx) {
            pw_context_destroy(pw_ctx);
            pw_ctx = NULL;
        }
        if (ctx.desktop_probe_timer) {
            pw_loop_destroy_source(pw_loop, ctx.desktop_probe_timer);
            ctx.desktop_probe_timer = NULL;
        }
        if (keepalive_timer)
            pw_loop_destroy_source(pw_loop, keepalive_timer);
        if (ctl_src)
            pw_loop_destroy_source(pw_loop, ctl_src);
        if (sigint_src)
            pw_loop_destroy_source(pw_loop, sigint_src);
        if (sigterm_src)
            pw_loop_destroy_source(pw_loop, sigterm_src);
        pw_main_loop_destroy(ctx.loop);
        ctx.loop = NULL;

        if (!running || ctx.paused) {
            drop_flatbuf_sock(&ctx);
        } else if (ctx.sock >= 0) {
            process_keepalive_tick(&ctx, now_monotonic_ns());
        }

        if (running) {
            int delay_ms = reconnect_now ? 20 : (had_frames ? 150 : 2000);
            sleep_interruptible(&ctx, delay_ms);
        }
    }
#else
    run_poll_capture_loop(&ctx);
#endif

    log_msg("INIT", "Shutting down");
    portal_close_session(&ctx.portal);
    kms_close(&ctx.kms);
    x11_close(&ctx.x11);
    drop_flatbuf_sock(&ctx);
    destroy_egl(&ctx.egl);
    free(ctx.packet);
    free(ctx.rgba_tmp);
    free(ctx.prev_rgb);
    bridge_pw_deinit();

    if (ctx.ctl_client_fd >= 0) {
        const char ok[] = "OK\n";
        (void)send(ctx.ctl_client_fd, ok, sizeof(ok) - 1, MSG_NOSIGNAL);
        close(ctx.ctl_client_fd);
    }
    if (ctx.ctl_fd >= 0) {
        close(ctx.ctl_fd);
        unlink(ctl_path);
    }

    return 0;
}
