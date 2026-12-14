/*
 * ctl.c - Unix domain control socket (STATUS / PAUSE / RESUME / QUIT) and runtime config.
 */

#define _GNU_SOURCE
#include "bridge.h"

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

void resolve_ctl_path(const char *override, char *buf, size_t len) {
    if (override && *override) {
        snprintf(buf, len, "%s", override);
        return;
    }
    const char *env_sock = getenv("FLATBUF_CTL_SOCK");
    if (env_sock && *env_sock) {
        snprintf(buf, len, "%s", env_sock);
        return;
    }
    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    if (runtime_dir && *runtime_dir)
        snprintf(buf, len, "%s/%s", runtime_dir, DEFAULT_SOCK_NAME);
    else
        snprintf(buf, len, "/tmp/%s", DEFAULT_SOCK_NAME);
}

/*
 * Create and bind the non-blocking AF_UNIX control socket.
 * Probes first with connect() so a live instance is never clobbered; only a
 * stale socket file left by a crashed process is unlinked.
 */
int create_ctl_socket(const char *path) {
    struct sockaddr_un addr;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        log_msg("CTL", "Control socket path too long: %s", path);
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (probe >= 0) {
        if (connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            close(probe);
            log_msg("CTL", "Another instance is already listening on %s", path);
            return -EADDRINUSE;
        }
        close(probe);
    }

    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            log_msg("CTL", "Refusing to unlink non-socket path: %s", path);
            return -1;
        }
        unlink(path);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        log_msg("CTL", "socket(AF_UNIX) failed: %s", strerror(errno));
        return -1;
    }

    mode_t old_umask = umask(0077);
    int bind_rc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    umask(old_umask);
    if (bind_rc < 0) {
        log_msg("CTL", "bind(%s) failed: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    (void)chmod(path, 0600);

    if (listen(fd, 4) < 0) {
        log_msg("CTL", "listen(%s) failed: %s", path, strerror(errno));
        close(fd);
        unlink(path);
        return -1;
    }

    return fd;
}

/*
 * Client helper used by -S / -P / -R / -q modes: connects to the running
 * daemon's control socket, sends a single command line, and waits up to 5s
 * for an "OK..." reply.
 */
int send_ctl_command(const char *path, const char *cmd_str, const char *ok_log) {
    struct sockaddr_un addr;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "Control socket path too long: %s\n", path);
        return 1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }

    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "Bridge not running at %s: %s\n", path, strerror(errno));
        close(fd);
        return 1;
    }

    size_t cmd_len = strlen(cmd_str);
    if (send(fd, cmd_str, cmd_len, MSG_NOSIGNAL) < 0) {
        perror("send");
        close(fd);
        return 1;
    }

    char reply[1024] = {0};
    ssize_t n = recv(fd, reply, sizeof(reply) - 1, 0);
    close(fd);

    if (n > 0 && strncasecmp(reply, "OK", 2) == 0) {
        if (ok_log) {
            log_msg("CTL", "%s", ok_log);
        } else {
            printf("%s", reply);
            fflush(stdout);
        }
        return 0;
    }

    fprintf(stderr, "Unexpected reply from bridge: %s\n",
            n > 0 ? reply : (n == 0 ? "EOF" : strerror(errno)));
    return 1;
}

/*
 * Validate and hot-apply runtime configuration received via RESUME.
 * If output dimensions change, reallocates the FlatBuffers packet buffer,
 * RGBA readback buffer, and EGL FBO texture, and nearest-neighbor resamples
 * the last valid frame so keepalive packets remain valid across the resize.
 */
static int apply_runtime_config(struct bridge_ctx *ctx, const char *host,
                                int port, int width, int height, int fps,
                                const char *unix_sock,
                                int startup_timeout_ms, int runtime_timeout_ms,
                                uint64_t focus_appid, int desktop_capture,
                                int portal_capture, int *appid_changed_out) {
    if (port < 1 || port > 65535 || width < 1 || width > 3840 ||
        height < 1 || height > 2160 || fps < 0 || fps > 240 ||
        startup_timeout_ms < 1 || startup_timeout_ms > 60000 ||
        runtime_timeout_ms < 1 || runtime_timeout_ms > 60000 ||
        focus_appid > (uint64_t)INT64_MAX ||
        (desktop_capture != 0 && desktop_capture != 1) ||
        (portal_capture != 0 && portal_capture != 1)) {
        return -1;
    }

    if (unix_sock && strlen(unix_sock) >= sizeof(ctx->unix_sock))
        return -1;

    int size_changed = (width != ctx->out_w || height != ctx->out_h);
    if (size_changed) {
        size_t out_bytes = (size_t)width * (size_t)height * 3;
        uint8_t *new_pkt = calloc(1, 88 + out_bytes);
        uint8_t *new_rgba = malloc((size_t)width * (size_t)height * 4);
        uint8_t *new_prev = malloc(out_bytes);
        if (!new_pkt || !new_rgba || !new_prev) {
            free(new_pkt);
            free(new_rgba);
            free(new_prev);
            return -1;
        }
        if (ctx->egl.ready && resize_egl_fbo(&ctx->egl, width, height) < 0) {
            free(new_pkt);
            free(new_rgba);
            free(new_prev);
            return -1;
        }
        init_flatbuf_header(new_pkt, (int32_t)width, (int32_t)height, (uint32_t)out_bytes);
        if (ctx->has_valid_frame && ctx->packet && ctx->out_w > 0 && ctx->out_h > 0) {
            const uint8_t *old_rgb = ctx->packet + 88;
            uint8_t *dst_rgb = new_pkt + 88;
            for (int y = 0; y < height; y++) {
                int sy = (int)(((int64_t)y * ctx->out_h) / height);
                const uint8_t *src_row = old_rgb + (size_t)sy * (size_t)ctx->out_w * 3;
                for (int x = 0; x < width; x++) {
                    int sx = (int)(((int64_t)x * ctx->out_w) / width);
                    const uint8_t *px = src_row + (size_t)sx * 3;
                    *dst_rgb++ = px[0];
                    *dst_rgb++ = px[1];
                    *dst_rgb++ = px[2];
                }
            }
        }
        free(ctx->packet);
        free(ctx->rgba_tmp);
        free(ctx->prev_rgb);
        ctx->packet = new_pkt;
        ctx->rgba_tmp = new_rgba;
        ctx->prev_rgb = new_prev;
        ctx->has_prev_rgb = 0;
        ctx->packet_size = 88 + out_bytes;
        ctx->out_w = (int32_t)width;
        ctx->out_h = (int32_t)height;
    }

    if (host && *host)
        snprintf(ctx->host, sizeof(ctx->host), "%s", host);
    if (unix_sock)
        snprintf(ctx->unix_sock, sizeof(ctx->unix_sock), "%s", unix_sock);
    ctx->port = port;
    ctx->startup_connect_timeout_ms = startup_timeout_ms;
    ctx->runtime_connect_timeout_ms = runtime_timeout_ms;
    ctx->fps = fps;
    update_effective_min_interval(ctx, 0);

    if (appid_changed_out)
        *appid_changed_out = (focus_appid != ctx->focus_appid);
    ctx->focus_appid = focus_appid;
    ctx->desktop_capture = desktop_capture;
    ctx->portal_capture = portal_capture;
    return 0;
}

static int parse_bool_flag(const char *str, int *out) {
    if (!str || !*str || !out)
        return -1;
    if (strcmp(str, "1") == 0 || strcasecmp(str, "on") == 0 ||
        strcasecmp(str, "true") == 0 || strcasecmp(str, "yes") == 0) {
        *out = 1;
        return 0;
    }
    if (strcmp(str, "0") == 0 || strcasecmp(str, "off") == 0 ||
        strcasecmp(str, "false") == 0 || strcasecmp(str, "no") == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

static void finish_live_config_update(struct bridge_ctx *ctx,
                                      const char *prev_host,
                                      const char *prev_unix,
                                      int prev_port,
                                      int prev_runtime_ms,
                                      int reg_changed,
                                      int do_unpause,
                                      int appid_changed,
                                      int *quit_loop_out) {
    if (quit_loop_out)
        *quit_loop_out = 0;

    int prev_is_unix = (prev_unix[0] != '\0');
    int new_is_unix = (ctx->unix_sock[0] != '\0');
    int target_changed = (prev_is_unix != new_is_unix) ||
        (new_is_unix
             ? (strcmp(prev_unix, ctx->unix_sock) != 0)
             : (strcmp(prev_host, ctx->host) != 0 || prev_port != ctx->port));

    if (target_changed) {
        drop_flatbuf_sock(ctx);
    } else if (ctx->sock >= 0) {
        if (check_flatbuf_rx(ctx) < 0) {
            drop_flatbuf_sock(ctx);
        } else {
            if (!new_is_unix && ctx->runtime_connect_timeout_ms != prev_runtime_ms)
                configure_connected_tcp_sock(ctx->sock, ctx->runtime_connect_timeout_ms);
            if (reg_changed && send_flatbuf_register(ctx, ctx->sock) < 0)
                drop_flatbuf_sock(ctx);
        }
    }

    if (do_unpause) {
        ctx->paused = 0;
        ctx->portal_declined = 0;
        ctx->logged_first_tx = 0;
    }
    ctx->last_reconnect_ns = 0;
    ctx->next_frame_ns = 0;
    if (ctx->sock < 0)
        ctx->last_tx_ns = 0;
    kms_update_timer_interval(ctx);
    x11_update_timer_interval(ctx);

    if ((appid_changed && ctx->active_source == CAPTURE_GAMESCOPE && bridge_has_active_pw_stream(ctx)) ||
        (!ctx->desktop_capture &&
         (ctx->active_source == CAPTURE_KMS ||
          ctx->active_source == CAPTURE_X11 ||
          ctx->active_source == CAPTURE_PORTAL)) ||
        (!ctx->portal_capture && ctx->active_source == CAPTURE_PORTAL)) {
        ctx->reconnect_stream = 1;
        if (!ctx->draining_stream)
            bridge_request_loop_exit(ctx);
        if (quit_loop_out)
            *quit_loop_out = 1;
        return;
    }

    if (!ctx->paused && ctx->sock < 0 && ctx->active_source != CAPTURE_NONE)
        ensure_flatbuf_connected(ctx, now_monotonic_ns());
}

/*
 * Drain all pending connections on the non-blocking control socket and handle
 * QUIT/STOP, STATUS, PAUSE, RESUME, SET, VERBOSE, HDR, MONITORS, and MONITOR.
 */
void accept_ctl_command(struct bridge_ctx *ctx) {
    if (ctx->ctl_fd < 0)
        return;

    for (;;) {
        int client = accept4(ctx->ctl_fd, NULL, NULL, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                break;
            log_msg("CTL", "accept4 failed: %s", strerror(errno));
            break;
        }

        struct pollfd pfd = { .fd = client, .events = POLLIN };
        char cmd[768] = {0};
        if (poll(&pfd, 1, 50) > 0 && (pfd.revents & POLLIN)) {
            ssize_t n = recv(client, cmd, sizeof(cmd) - 1, 0);
            if (n > 0) {
                while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r'))
                    cmd[--n] = '\0';

                if (strncasecmp(cmd, "QUIT", 4) == 0 || strncasecmp(cmd, "STOP", 4) == 0) {
                    /*
                     * Hold the client socket open in ctx->ctl_client_fd instead
                     * of replying immediately; main() sends "OK\n" only after
                     * PipeWire, EGL, and capture resources have torn down so
                     * `hyperled-bridge -q` waits synchronously for clean exit.
                     */
                    log_msg("CTL", "Received graceful shutdown request");
                    if (ctx->ctl_client_fd >= 0)
                        close(ctx->ctl_client_fd);
                    ctx->ctl_client_fd = client;
                    running = 0;
                    bridge_request_loop_exit(ctx);
                    return;
                }

                if (strncasecmp(cmd, "STATUS", 6) == 0 &&
                    (cmd[6] == '\0' || cmd[6] == ' ' || cmd[6] == '\t')) {
                    char status_buf[768];
                    uint64_t now = now_monotonic_ns();
                    const char *mon = (ctx->active_source == CAPTURE_KMS && ctx->kms.connector_name[0])
                        ? ctx->kms.connector_name : "-";
                    int hdr_active = bridge_effective_hdr_active(ctx);
                    const char *hmode = hdr_mode_str(ctx->hdr_mode);
                    const char *rpath = (ctx->active_source == CAPTURE_NONE || ctx->paused)
                        ? "none" : render_path_str(ctx->render_path);
                    double sfps = current_sent_fps(ctx, now);
                    if (ctx->unix_sock[0] != '\0') {
                        snprintf(status_buf, sizeof(status_buf),
                                 "OK connected=%d paused=%d target=unix:%s source=%s monitor=%s res=%dx%d fps=%d sent_fps=%.1f path=%s hdr=%d hdr_mode=%s verbose=%d\n",
                                 ctx->sock >= 0 ? 1 : 0,
                                 ctx->paused ? 1 : 0,
                                 ctx->unix_sock,
                                 capture_source_str(ctx->active_source),
                                 mon,
                                 ctx->out_w, ctx->out_h, ctx->fps, sfps,
                                 rpath, hdr_active, hmode, ctx->verbose ? 1 : 0);
                    } else {
                        snprintf(status_buf, sizeof(status_buf),
                                 "OK connected=%d paused=%d target=%s:%d source=%s monitor=%s res=%dx%d fps=%d sent_fps=%.1f path=%s hdr=%d hdr_mode=%s verbose=%d\n",
                                 ctx->sock >= 0 ? 1 : 0,
                                 ctx->paused ? 1 : 0,
                                 ctx->host,
                                 ctx->port,
                                 capture_source_str(ctx->active_source),
                                 mon,
                                 ctx->out_w, ctx->out_h, ctx->fps, sfps,
                                 rpath, hdr_active, hmode, ctx->verbose ? 1 : 0);
                    }
                    (void)send(client, status_buf, strlen(status_buf), MSG_NOSIGNAL);
                    close(client);
                    continue;
                }

                if (strncasecmp(cmd, "VERBOSE", 7) == 0 &&
                    (cmd[7] == '\0' || cmd[7] == ' ' || cmd[7] == '\t')) {
                    const char *arg = cmd + 7;
                    while (*arg == ' ' || *arg == '\t')
                        arg++;
                    char reply_buf[128];
                    int vflag = ctx->verbose;
                    if (*arg == '\0') {
                        snprintf(reply_buf, sizeof(reply_buf), "OK verbose=%d\n", ctx->verbose ? 1 : 0);
                    } else if (parse_bool_flag(arg, &vflag) == 0) {
                        ctx->verbose = vflag;
                        log_msg("CTL", "Verbose logging %s", ctx->verbose ? "enabled" : "disabled");
                        snprintf(reply_buf, sizeof(reply_buf), "OK verbose=%d\n", ctx->verbose ? 1 : 0);
                    } else {
                        snprintf(reply_buf, sizeof(reply_buf), "ERR invalid verbose value (expected 0|1)\n");
                    }
                    (void)send(client, reply_buf, strlen(reply_buf), MSG_NOSIGNAL);
                    close(client);
                    continue;
                }

                if (strncasecmp(cmd, "SET ", 4) == 0) {
                    char prev_host[sizeof(ctx->host)];
                    char prev_unix[sizeof(ctx->unix_sock)];
                    int prev_port = ctx->port;
                    int prev_runtime_ms = ctx->runtime_connect_timeout_ms;
                    snprintf(prev_host, sizeof(prev_host), "%s", ctx->host);
                    snprintf(prev_unix, sizeof(prev_unix), "%s", ctx->unix_sock);

                    char new_host[sizeof(ctx->host)];
                    char new_unix[sizeof(ctx->unix_sock)];
                    char new_origin[sizeof(ctx->origin)];
                    char new_monitor[sizeof(ctx->monitor_policy)] = {0};
                    snprintf(new_host, sizeof(new_host), "%s", ctx->host);
                    snprintf(new_unix, sizeof(new_unix), "%s", ctx->unix_sock);
                    snprintf(new_origin, sizeof(new_origin), "%s", ctx->origin);

                    int new_port = ctx->port;
                    int new_w = ctx->out_w;
                    int new_h = ctx->out_h;
                    int new_fps = ctx->fps;
                    int new_startup_ms = ctx->startup_connect_timeout_ms;
                    int new_runtime_ms = ctx->runtime_connect_timeout_ms;
                    uint64_t new_appid = ctx->focus_appid;
                    int new_desktop_cap = ctx->desktop_capture;
                    int new_portal_cap = ctx->portal_capture;
                    enum hdr_mode new_hdr = ctx->hdr_mode;
                    enum dedup_mode new_dedup = ctx->dedup_mode;
                    int new_prio = ctx->priority;
                    int new_verbose = ctx->verbose;
                    int has_host_kv = 0, has_unix_kv = 0, has_mon_kv = 0, do_resume = 0;
                    int parse_ok = 1;
                    int token_count = 0;
                    char err_reply[192] = {0};

                    char work[768];
                    snprintf(work, sizeof(work), "%s", cmd + 4);
                    char *saveptr = NULL;
                    for (char *tok = strtok_r(work, " \t", &saveptr);
                         tok != NULL;
                         tok = strtok_r(NULL, " \t", &saveptr)) {
                        char *eq = strchr(tok, '=');
                        if (!eq || eq == tok || eq[1] == '\0') {
                            snprintf(err_reply, sizeof(err_reply), "ERR invalid SET token '%s'\n", tok);
                            parse_ok = 0;
                            break;
                        }
                        *eq = '\0';
                        const char *k = tok;
                        const char *v = eq + 1;
                        token_count++;

                        if (strcasecmp(k, "host") == 0) {
                            if (strlen(v) >= sizeof(new_host)) {
                                parse_ok = 0;
                            } else {
                                snprintf(new_host, sizeof(new_host), "%s", v);
                                has_host_kv = 1;
                            }
                        } else if (strcasecmp(k, "unix_sock") == 0 || strcasecmp(k, "unix") == 0) {
                            if (strcmp(v, "-") == 0) {
                                new_unix[0] = '\0';
                                has_unix_kv = 1;
                            } else if (strlen(v) >= sizeof(new_unix)) {
                                parse_ok = 0;
                            } else {
                                snprintf(new_unix, sizeof(new_unix), "%s", v);
                                has_unix_kv = 1;
                            }
                        } else if (strcasecmp(k, "port") == 0) {
                            if (parse_int_range(v, 1, 65535, &new_port) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "width") == 0 || strcasecmp(k, "w") == 0) {
                            if (parse_int_range(v, 1, 3840, &new_w) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "height") == 0 || strcasecmp(k, "h") == 0) {
                            if (parse_int_range(v, 1, 2160, &new_h) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "fps") == 0) {
                            if (parse_int_range(v, 0, 240, &new_fps) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "startup_timeout_ms") == 0) {
                            if (parse_int_range(v, 1, 60000, &new_startup_ms) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "runtime_timeout_ms") == 0) {
                            if (parse_int_range(v, 1, 60000, &new_runtime_ms) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "appid") == 0) {
                            if (parse_u64_range(v, 0, (uint64_t)INT64_MAX, &new_appid) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "desktop_capture") == 0) {
                            if (parse_bool_flag(v, &new_desktop_cap) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "portal_capture") == 0) {
                            if (parse_bool_flag(v, &new_portal_cap) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "monitor") == 0) {
                            if (strlen(v) >= sizeof(new_monitor))
                                parse_ok = 0;
                            else {
                                snprintf(new_monitor, sizeof(new_monitor), "%s", v);
                                has_mon_kv = 1;
                            }
                        } else if (strcasecmp(k, "hdr_mode") == 0 || strcasecmp(k, "hdr") == 0) {
                            if (parse_hdr_mode(v, &new_hdr) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "origin") == 0) {
                            if (strlen(v) == 0 || strlen(v) >= sizeof(new_origin))
                                parse_ok = 0;
                            else
                                snprintf(new_origin, sizeof(new_origin), "%s", v);
                        } else if (strcasecmp(k, "priority") == 0) {
                            if (parse_int_range(v, 100, 199, &new_prio) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "dedup") == 0) {
                            if (parse_dedup_mode(v, &new_dedup) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "verbose") == 0) {
                            if (parse_bool_flag(v, &new_verbose) < 0)
                                parse_ok = 0;
                        } else if (strcasecmp(k, "resume") == 0) {
                            if (parse_bool_flag(v, &do_resume) < 0)
                                parse_ok = 0;
                        } else {
                            snprintf(err_reply, sizeof(err_reply), "ERR unknown SET key '%s'\n", k);
                            parse_ok = 0;
                        }

                        if (!parse_ok) {
                            if (err_reply[0] == '\0')
                                snprintf(err_reply, sizeof(err_reply), "ERR invalid value for '%s'\n", k);
                            break;
                        }
                    }

                    if (!parse_ok || token_count == 0) {
                        const char *msg = err_reply[0] ? err_reply : "ERR missing SET key=value arguments\n";
                        (void)send(client, msg, strlen(msg), MSG_NOSIGNAL);
                        close(client);
                        continue;
                    }

                    if (has_host_kv && !has_unix_kv)
                        new_unix[0] = '\0';

                    int appid_changed = 0;
                    if (apply_runtime_config(ctx, new_host, new_port, new_w, new_h, new_fps,
                                             new_unix, new_startup_ms, new_runtime_ms,
                                             new_appid, new_desktop_cap, new_portal_cap,
                                             &appid_changed) < 0) {
                        const char err[] = "ERR invalid config\n";
                        (void)send(client, err, sizeof(err) - 1, MSG_NOSIGNAL);
                        close(client);
                        continue;
                    }

                    int reg_changed = (strcmp(ctx->origin, new_origin) != 0) || (ctx->priority != new_prio);
                    snprintf(ctx->origin, sizeof(ctx->origin), "%s", new_origin);
                    ctx->priority = new_prio;
                    ctx->hdr_mode = new_hdr;
                    ctx->dedup_mode = new_dedup;
                    ctx->verbose = new_verbose;

                    if (has_mon_kv) {
                        if (ctx->active_source == CAPTURE_KMS) {
                            if (kms_open(&ctx->kms, new_monitor) == 0) {
                                snprintf(ctx->monitor_policy, sizeof(ctx->monitor_policy), "%s",
                                         strcasecmp(new_monitor, "next") == 0
                                             ? ctx->kms.connector_name
                                             : new_monitor);
                            }
                        } else {
                            char resolved[64] = {0};
                            if (kms_resolve_monitor_policy(&ctx->kms, ctx->monitor_policy,
                                                           new_monitor, resolved, sizeof(resolved)) == 0) {
                                snprintf(ctx->monitor_policy, sizeof(ctx->monitor_policy), "%s", resolved);
                            }
                        }
                    }

                    const char ok[] = "OK\n";
                    (void)send(client, ok, sizeof(ok) - 1, MSG_NOSIGNAL);
                    close(client);

                    int quit_loop = 0;
                    finish_live_config_update(ctx, prev_host, prev_unix, prev_port,
                                              prev_runtime_ms, reg_changed, do_resume,
                                              appid_changed, &quit_loop);
                    if (quit_loop)
                        return;
                    continue;
                }

                if (strncasecmp(cmd, "HDR", 3) == 0 &&
                    (cmd[3] == '\0' || cmd[3] == ' ' || cmd[3] == '\t')) {
                    const char *arg = cmd + 3;
                    while (*arg == ' ' || *arg == '\t')
                        arg++;
                    char reply_buf[160];
                    enum hdr_mode parsed_mode = ctx->hdr_mode;
                    if (*arg == '\0') {
                        snprintf(reply_buf, sizeof(reply_buf), "OK hdr=%d hdr_mode=%s\n",
                                 bridge_effective_hdr_active(ctx), hdr_mode_str(ctx->hdr_mode));
                    } else if (parse_hdr_mode(arg, &parsed_mode) == 0) {
                        ctx->hdr_mode = parsed_mode;
                        log_msg("CTL", "Updated HDR mode -> %s (effective_hdr=%d)",
                                hdr_mode_str(ctx->hdr_mode), bridge_effective_hdr_active(ctx));
                        snprintf(reply_buf, sizeof(reply_buf), "OK hdr=%d hdr_mode=%s\n",
                                 bridge_effective_hdr_active(ctx), hdr_mode_str(ctx->hdr_mode));
                    } else {
                        snprintf(reply_buf, sizeof(reply_buf),
                                 "ERR invalid hdr mode (expected passthrough|auto|on|off)\n");
                    }
                    (void)send(client, reply_buf, strlen(reply_buf), MSG_NOSIGNAL);
                    close(client);
                    continue;
                }

                if (strncasecmp(cmd, "MONITORS", 8) == 0 &&
                    (cmd[8] == '\0' || cmd[8] == ' ' || cmd[8] == '\t')) {
                    char list_buf[512] = {0};
                    char reply_buf[560];
                    (void)kms_list_monitors(list_buf, sizeof(list_buf));
                    snprintf(reply_buf, sizeof(reply_buf), "OK %s\n", list_buf);
                    (void)send(client, reply_buf, strlen(reply_buf), MSG_NOSIGNAL);
                    close(client);
                    continue;
                }

                if (strncasecmp(cmd, "MONITOR ", 8) == 0) {
                    const char *arg = cmd + 8;
                    while (*arg == ' ' || *arg == '\t')
                        arg++;
                    char reply_buf[160];
                    if (*arg == '\0') {
                        snprintf(reply_buf, sizeof(reply_buf), "ERR missing monitor\n");
                    } else if (strlen(arg) >= sizeof(ctx->monitor_policy)) {
                        snprintf(reply_buf, sizeof(reply_buf), "ERR monitor name too long\n");
                    } else if (ctx->active_source == CAPTURE_KMS) {
                        if (kms_open(&ctx->kms, arg) == 0) {
                            if (strcasecmp(arg, "next") == 0)
                                snprintf(ctx->monitor_policy, sizeof(ctx->monitor_policy),
                                         "%s", ctx->kms.connector_name);
                            else
                                snprintf(ctx->monitor_policy, sizeof(ctx->monitor_policy),
                                         "%.*s", (int)(sizeof(ctx->monitor_policy) - 1), arg);
                            snprintf(reply_buf, sizeof(reply_buf), "OK monitor=%s\n",
                                     ctx->kms.connector_name);
                        } else {
                            snprintf(reply_buf, sizeof(reply_buf), "ERR monitor switch failed\n");
                        }
                    } else {
                        char resolved[64] = {0};
                        if (kms_resolve_monitor_policy(&ctx->kms, ctx->monitor_policy,
                                                       arg, resolved, sizeof(resolved)) == 0) {
                            snprintf(ctx->monitor_policy, sizeof(ctx->monitor_policy),
                                     "%s", resolved);
                            snprintf(reply_buf, sizeof(reply_buf), "OK monitor=%s\n",
                                     ctx->monitor_policy);
                        } else {
                            snprintf(reply_buf, sizeof(reply_buf), "ERR no active KMS outputs\n");
                        }
                    }
                    (void)send(client, reply_buf, strlen(reply_buf), MSG_NOSIGNAL);
                    close(client);
                    continue;
                }

                if (strncasecmp(cmd, "PAUSE", 5) == 0 &&
                    (cmd[5] == '\0' || cmd[5] == ' ' || cmd[5] == '\t')) {
                    if (!ctx->paused) {
                        log_msg("CTL", "Pausing capture (keeping PipeWire stream attached)");
                        ctx->paused = 1;
                        drop_flatbuf_sock(ctx);
                    }
                    const char ok[] = "OK\n";
                    (void)send(client, ok, sizeof(ok) - 1, MSG_NOSIGNAL);
                    close(client);
                    continue;
                }

                if (strncasecmp(cmd, "RESUME", 6) == 0 &&
                    (cmd[6] == '\0' || cmd[6] == ' ' || cmd[6] == '\t')) {
                    const char *res_arg = cmd + 6;
                    while (*res_arg == ' ' || *res_arg == '\t')
                        res_arg++;
                    char prev_host[sizeof(ctx->host)];
                    char prev_unix[sizeof(ctx->unix_sock)];
                    int prev_port = ctx->port;
                    int prev_runtime_ms = ctx->runtime_connect_timeout_ms;
                    snprintf(prev_host, sizeof(prev_host), "%s", ctx->host);
                    snprintf(prev_unix, sizeof(prev_unix), "%s", ctx->unix_sock);

                    char new_host[256] = {0};
                    char new_unix[sizeof(ctx->unix_sock)] = {0};
                    int new_port = ctx->port;
                    int new_w = ctx->out_w;
                    int new_h = ctx->out_h;
                    int new_fps = ctx->fps;
                    int new_startup_ms = ctx->startup_connect_timeout_ms;
                    int new_runtime_ms = ctx->runtime_connect_timeout_ms;
                    unsigned long long new_appid = (unsigned long long)ctx->focus_appid;
                    int new_desktop_capture = ctx->desktop_capture;
                    int new_portal_capture = ctx->portal_capture;
                    char new_monitor[64] = {0};
                    char new_hdr_str[32] = {0};
                    int appid_changed = 0;

                    int parsed = 0;
                    if (*res_arg != '\0') {
                        parsed = sscanf(res_arg, "%255s %d %d %d %d %107s %d %d %llu %d %d %63s %31s",
                                        new_host, &new_port, &new_w, &new_h, &new_fps,
                                        new_unix, &new_startup_ms, &new_runtime_ms,
                                        &new_appid, &new_desktop_capture, &new_portal_capture,
                                        new_monitor, new_hdr_str);
                        if (parsed < 5) {
                            const char err[] = "ERR invalid RESUME arguments\n";
                            (void)send(client, err, sizeof(err) - 1, MSG_NOSIGNAL);
                            close(client);
                            continue;
                        }
                    }
                    if (parsed >= 5) {
                        enum hdr_mode next_hdr_mode = ctx->hdr_mode;
                        if (parsed >= 13 && new_hdr_str[0] != '\0' && strcmp(new_hdr_str, "-") != 0) {
                            if (parse_hdr_mode(new_hdr_str, &next_hdr_mode) < 0) {
                                const char err[] = "ERR invalid hdr mode\n";
                                (void)send(client, err, sizeof(err) - 1, MSG_NOSIGNAL);
                                close(client);
                                continue;
                            }
                        }
                        const char *unix_arg = NULL;
                        if (parsed >= 6)
                            unix_arg = (strcmp(new_unix, "-") == 0) ? "" : new_unix;

                        if (apply_runtime_config(ctx, new_host, new_port, new_w, new_h, new_fps,
                                                 unix_arg, new_startup_ms, new_runtime_ms,
                                                 (uint64_t)new_appid, new_desktop_capture,
                                                 new_portal_capture, &appid_changed) < 0) {
                            const char err[] = "ERR invalid config\n";
                            (void)send(client, err, sizeof(err) - 1, MSG_NOSIGNAL);
                            close(client);
                            continue;
                        }
                        ctx->hdr_mode = next_hdr_mode;
                        if (parsed >= 12 && new_monitor[0] != '\0' && strcmp(new_monitor, "-") != 0 &&
                            strcasecmp(new_monitor, "next") != 0 &&
                            strcmp(new_monitor, ctx->monitor_policy) != 0) {
                            snprintf(ctx->monitor_policy, sizeof(ctx->monitor_policy), "%s", new_monitor);
                            if (ctx->active_source == CAPTURE_KMS)
                                (void)kms_open(&ctx->kms, ctx->monitor_policy);
                        }
                    }

                    if (ctx->unix_sock[0] != '\0') {
                        log_msg("CTL", "Resumed capture: target=unix:%s res=%dx%d fps=%d focus_appid=%" PRIu64 " (%s)%s",
                                ctx->unix_sock, ctx->out_w, ctx->out_h, ctx->fps, ctx->focus_appid,
                                ctx->focus_appid == 0 ? "composite" : "game-only",
                                ctx->sock >= 0 ? " [keeping FlatBuffers socket open]" : "");
                    } else {
                        log_msg("CTL", "Resumed capture: target=%s:%d res=%dx%d fps=%d focus_appid=%" PRIu64 " (%s) tcp_timeout(startup=%dms, runtime=%dms)%s",
                                ctx->host, ctx->port, ctx->out_w, ctx->out_h, ctx->fps, ctx->focus_appid,
                                ctx->focus_appid == 0 ? "composite" : "game-only",
                                ctx->startup_connect_timeout_ms, ctx->runtime_connect_timeout_ms,
                                ctx->sock >= 0 ? " [keeping FlatBuffers socket open]" : "");
                    }

                    const char ok[] = "OK\n";
                    (void)send(client, ok, sizeof(ok) - 1, MSG_NOSIGNAL);
                    close(client);

                    int quit_loop = 0;
                    finish_live_config_update(ctx, prev_host, prev_unix, prev_port,
                                              prev_runtime_ms, 0, 1,
                                              appid_changed, &quit_loop);
                    if (quit_loop)
                        return;
                    continue;
                }
            }
        }

        const char err[] = "ERR\n";
        (void)send(client, err, sizeof(err) - 1, MSG_NOSIGNAL);
        close(client);
    }
}

void on_ctl_io(void *data, int fd, uint32_t mask) {
    (void)fd;
    (void)mask;
    accept_ctl_command((struct bridge_ctx *)data);
}

/*
 * Sleep up to timeout_ms between outer-loop retries while remaining responsive
 * to signals, control-socket IPC (e.g. QUIT or RESUME), and 1s keepalives.
 */
void sleep_interruptible(struct bridge_ctx *ctx, int timeout_ms) {
    if (!running || timeout_ms <= 0)
        return;

    uint64_t deadline_ns = now_monotonic_ns() + (uint64_t)timeout_ms * 1000000ULL;
    while (running) {
        uint64_t now = now_monotonic_ns();
        if (now >= deadline_ns)
            break;

        uint64_t rem_ms = (deadline_ns - now + 999999ULL) / 1000000ULL;
        int step_ms = rem_ms > 250 ? 250 : (int)rem_ms;

        struct pollfd pfd = {
            .fd = ctx->ctl_fd,
            .events = POLLIN,
        };
        int nfds = ctx->ctl_fd >= 0 ? 1 : 0;
        int rc = poll(nfds ? &pfd : NULL, nfds, step_ms);
        if (rc > 0 && (pfd.revents & POLLIN)) {
            int was_paused = ctx->paused;
            uint64_t prev_appid = ctx->focus_appid;
            accept_ctl_command(ctx);
            if (!running || (was_paused && !ctx->paused) || ctx->focus_appid != prev_appid)
                break;
        }

        if (running && !ctx->paused && ctx->sock >= 0)
            process_keepalive_tick(ctx, now_monotonic_ns());
    }
}
