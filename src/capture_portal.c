/*
 * capture_portal.c - Wayland xdg-desktop-portal ScreenCast D-Bus session management.
 */

#define _GNU_SOURCE
#include "bridge.h"

#if HYPERLED_ENABLE_PORTAL

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* --- Wayland Desktop Capture (xdg-desktop-portal ScreenCast -> PipeWire) --- */

static void resolve_portal_token_path(char *buf, size_t len) {
    const char *state_home = getenv("XDG_STATE_HOME");
    if (state_home && *state_home) {
        snprintf(buf, len, "%s/hyperled/portal-restore-token", state_home);
        return;
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(buf, len, "%s/.local/state/hyperled/portal-restore-token", home);
        return;
    }
    snprintf(buf, len, "/tmp/hyperled-portal-restore-token");
}

static void ensure_parent_dirs(const char *file_path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", file_path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0700);
            *p = '/';
        }
    }
}

static void load_portal_restore_token(char *buf, size_t len) {
    buf[0] = '\0';
    char path[PATH_MAX];
    resolve_portal_token_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    if (fgets(buf, (int)len, f)) {
        size_t n = strlen(buf);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
            buf[--n] = '\0';
    }
    fclose(f);
}

static void save_portal_restore_token(const char *token) {
    if (!token || !*token)
        return;
    char path[PATH_MAX];
    resolve_portal_token_path(path, sizeof(path));
    ensure_parent_dirs(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return;
    size_t len = strlen(token);
    if (write(fd, token, len) != (ssize_t)len || write(fd, "\n", 1) != 1)
        log_msg("PORTAL", "Warning: failed writing restore token to %s", path);
    close(fd);
}

struct portal_wait_state {
    int done;
    uint32_t response;
    char session_handle[256];
    char restore_token[256];
    uint32_t node_id;
    int has_node_id;
};

/*
 * D-Bus signal callback for org.freedesktop.portal.Request::Response.
 * Parses response code (0=success, 1=cancelled, 2=other error) and the a{sv}
 * results dictionary for session_handle (CreateSession), restore_token, and
 * streams array a(ua{sv}) -> first PipeWire node_id (Start).
 */
static int portal_response_cb(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    struct portal_wait_state *st = userdata;

    uint32_t resp = 2;
    if (sd_bus_message_read(m, "u", &resp) < 0) {
        st->response = 2;
        st->done = 1;
        return 0;
    }
    st->response = resp;

    if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *key = NULL;
            if (sd_bus_message_read(m, "s", &key) < 0 || !key) {
                sd_bus_message_skip(m, "v");
                sd_bus_message_exit_container(m);
                continue;
            }

            if (strcmp(key, "session_handle") == 0) {
                const char *val = NULL;
                char type = 0;
                const char *contents = NULL;
                if (sd_bus_message_peek_type(m, &type, &contents) > 0 && type == 'v' &&
                    sd_bus_message_enter_container(m, 'v', contents) >= 0) {
                    if (contents && (contents[0] == 's' || contents[0] == 'o')) {
                        if (sd_bus_message_read_basic(m, contents[0], &val) >= 0 && val)
                            snprintf(st->session_handle, sizeof(st->session_handle), "%s", val);
                    } else {
                        sd_bus_message_skip(m, contents);
                    }
                    sd_bus_message_exit_container(m);
                } else {
                    sd_bus_message_skip(m, "v");
                }
            } else if (strcmp(key, "restore_token") == 0) {
                const char *val = NULL;
                if (sd_bus_message_enter_container(m, 'v', "s") >= 0) {
                    if (sd_bus_message_read(m, "s", &val) >= 0 && val)
                        snprintf(st->restore_token, sizeof(st->restore_token), "%s", val);
                    sd_bus_message_exit_container(m);
                } else {
                    sd_bus_message_skip(m, "v");
                }
            } else if (strcmp(key, "streams") == 0) {
                if (sd_bus_message_enter_container(m, 'v', "a(ua{sv})") >= 0) {
                    if (sd_bus_message_enter_container(m, 'a', "(ua{sv})") >= 0) {
                        while (sd_bus_message_enter_container(m, 'r', "ua{sv}") > 0) {
                            uint32_t nid = 0;
                            if (sd_bus_message_read(m, "u", &nid) >= 0 && !st->has_node_id && nid > 0) {
                                st->node_id = nid;
                                st->has_node_id = 1;
                            }
                            sd_bus_message_skip(m, "a{sv}");
                            sd_bus_message_exit_container(m);
                        }
                        sd_bus_message_exit_container(m);
                    }
                    sd_bus_message_exit_container(m);
                } else {
                    sd_bus_message_skip(m, "v");
                }
            } else {
                sd_bus_message_skip(m, "v");
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }

    st->done = 1;
    return 0;
}

/*
 * Pump the user D-Bus connection until portal_response_cb() sets st->done or
 * timeout_ms elapses. Multiplexes ctx->ctl_fd in poll() so QUIT/PAUSE remain
 * responsive while a consent dialog is open, and aborts early (-ECANCELED) if
 * Gamescope starts up.
 */
static int portal_wait_response(struct bridge_ctx *ctx, sd_bus *bus,
                                struct portal_wait_state *st, int timeout_ms) {
    uint64_t deadline_ns = now_monotonic_ns() + (uint64_t)timeout_ms * 1000000ULL;
    while (running && !ctx->paused && !st->done) {
        if (gamescope_socket_exists())
            return -ECANCELED;

        int r = sd_bus_process(bus, NULL);
        if (r < 0)
            return r;
        if (r > 0 || st->done)
            continue;

        uint64_t now = now_monotonic_ns();
        if (now >= deadline_ns)
            return -ETIMEDOUT;

        uint64_t rem_ms = (deadline_ns - now + 999999ULL) / 1000000ULL;
        int wait_ms = rem_ms > 250 ? 250 : (int)rem_ms;

        uint64_t bus_usec = 0;
        if (sd_bus_get_timeout(bus, &bus_usec) >= 0 && bus_usec != UINT64_MAX) {
            uint64_t now_usec = now / 1000ULL;
            int bus_ms = bus_usec > now_usec ? (int)((bus_usec - now_usec) / 1000ULL) : 0;
            if (bus_ms < wait_ms)
                wait_ms = bus_ms;
        }

        struct pollfd pfds[2];
        nfds_t nfds = 0;
        int bus_fd = sd_bus_get_fd(bus);
        int bus_ev = sd_bus_get_events(bus);
        if (bus_fd >= 0) {
            pfds[nfds].fd = bus_fd;
            pfds[nfds].events = (short)bus_ev;
            pfds[nfds].revents = 0;
            nfds++;
        }
        int ctl_idx = -1;
        if (ctx->ctl_fd >= 0) {
            ctl_idx = (int)nfds;
            pfds[nfds].fd = ctx->ctl_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int rc = poll(pfds, nfds, wait_ms);
        if (rc > 0 && ctl_idx >= 0 && (pfds[ctl_idx].revents & POLLIN)) {
            accept_ctl_command(ctx);
        }
    }
    return st->done ? 0 : -ECANCELED;
}

/*
 * Predict the xdg-desktop-portal Request object path for a given handle_token:
 *   /org/freedesktop/portal/desktop/request/<sender_without_colon_dots_to_underscores>/<token>
 * Subscribing to Response on this path *before* calling the portal method
 * avoids missing fast synchronous replies.
 */
static void portal_format_req_path(sd_bus *bus, const char *token, char *out, size_t out_len) {
    const char *uniq = NULL;
    if (sd_bus_get_unique_name(bus, &uniq) < 0 || !uniq) {
        out[0] = '\0';
        return;
    }
    char sender[128];
    size_t j = 0;
    for (size_t i = (uniq[0] == ':' ? 1 : 0); uniq[i] && j + 1 < sizeof(sender); i++)
        sender[j++] = (uniq[i] == '.') ? '_' : uniq[i];
    sender[j] = '\0';
    snprintf(out, out_len, "/org/freedesktop/portal/desktop/request/%s/%s", sender, token);
}

void portal_close_session(struct portal_ctx *p) {
    if (!p)
        return;
    if (p->pw_fd >= 0) {
        close(p->pw_fd);
        p->pw_fd = -1;
    }
    if (p->bus) {
        if (p->session_handle[0] != '\0') {
            sd_bus_error err = SD_BUS_ERROR_NULL;
            (void)sd_bus_call_method(
                p->bus,
                "org.freedesktop.portal.Desktop",
                p->session_handle,
                "org.freedesktop.portal.Session",
                "Close",
                &err, NULL, "");
            sd_bus_error_free(&err);
            p->session_handle[0] = '\0';
        }
        sd_bus_flush_close_unref(p->bus);
        p->bus = NULL;
    }
    p->node_id = 0;
}

int portal_probe_available(void) {
    if (!wayland_desktop_socket_exists())
        return 0;

    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) < 0 || !bus)
        return 0;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(
        bus,
        "org.freedesktop.DBus",
        "/org/freedesktop/DBus",
        "org.freedesktop.DBus",
        "NameHasOwner",
        &err, &reply, "s", "org.freedesktop.portal.Desktop");
    int has_owner = 0;
    if (r >= 0 && reply)
        (void)sd_bus_message_read(reply, "b", &has_owner);
    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    sd_bus_flush_close_unref(bus);
    return has_owner ? 1 : 0;
}

/*
 * Run the 4-step xdg-desktop-portal ScreenCast handshake over sd-bus:
 *   1. CreateSession       -> obtain session_handle
 *   2. SelectSources       -> request single MONITOR, hidden cursor, persist_mode=2,
 *                             and pass any saved restore_token to skip the dialog
 *   3. Start               -> await user approval (up to 60s), save new restore_token,
 *                             and extract the PipeWire stream node_id
 *   4. OpenPipeWireRemote  -> receive a PipeWire socket FD (dup'd with CLOEXEC
 *                             because sd_bus_message_unref() closes the raw FD)
 *
 * Returns:
 *   0  on success (ctx->portal.pw_fd >= 0 and ctx->portal.node_id > 0)
 *   1  if user explicitly cancelled the portal dialog
 *  -1  on transient/portal error
 */
int portal_start_session(struct bridge_ctx *ctx) {
    struct portal_ctx *p = &ctx->portal;
    portal_close_session(p);
    p->pw_fd = -1;

    int r = sd_bus_open_user(&p->bus);
    if (r < 0 || !p->bus) {
        log_msg("PORTAL", "sd_bus_open_user failed: %s", strerror(-r));
        return -1;
    }

    char req_token[64];
    char sess_token[64];
    char req_path[256];
    sd_bus_slot *slot = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *m = NULL;
    sd_bus_message *reply = NULL;
    struct portal_wait_state wst;

    /* 1. CreateSession */
    snprintf(req_token, sizeof(req_token), "hyperled_%d_%u", (int)getpid(), ++ctx->portal_token_seq);
    snprintf(sess_token, sizeof(sess_token), "hyperled_s_%d_%u", (int)getpid(), ctx->portal_token_seq);
    portal_format_req_path(p->bus, req_token, req_path, sizeof(req_path));

    memset(&wst, 0, sizeof(wst));
    r = sd_bus_match_signal(p->bus, &slot,
                            "org.freedesktop.portal.Desktop", req_path,
                            "org.freedesktop.portal.Request", "Response",
                            portal_response_cb, &wst);
    if (r < 0) {
        log_msg("PORTAL", "sd_bus_match_signal(CreateSession) failed: %s", strerror(-r));
        portal_close_session(p);
        return -1;
    }

    r = sd_bus_call_method(
        p->bus,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast",
        "CreateSession",
        &err, &reply,
        "a{sv}", 2,
        "handle_token", "s", req_token,
        "session_handle_token", "s", sess_token);
    sd_bus_message_unref(reply);
    reply = NULL;
    if (r < 0) {
        log_msg("PORTAL", "CreateSession failed: %s", err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        sd_bus_slot_unref(slot);
        portal_close_session(p);
        return -1;
    }
    sd_bus_error_free(&err);

    r = portal_wait_response(ctx, p->bus, &wst, 10000);
    sd_bus_slot_unref(slot);
    slot = NULL;
    if (r < 0 || wst.response != 0 || wst.session_handle[0] == '\0') {
        log_msg("PORTAL", "CreateSession response failed (r=%d, resp=%u)", r, wst.response);
        portal_close_session(p);
        return -1;
    }
    snprintf(p->session_handle, sizeof(p->session_handle), "%s", wst.session_handle);

    /* 2. SelectSources */
    char saved_token[256];
    load_portal_restore_token(saved_token, sizeof(saved_token));

    snprintf(req_token, sizeof(req_token), "hyperled_%d_%u", (int)getpid(), ++ctx->portal_token_seq);
    portal_format_req_path(p->bus, req_token, req_path, sizeof(req_path));

    memset(&wst, 0, sizeof(wst));
    r = sd_bus_match_signal(p->bus, &slot,
                            "org.freedesktop.portal.Desktop", req_path,
                            "org.freedesktop.portal.Request", "Response",
                            portal_response_cb, &wst);
    if (r < 0) {
        portal_close_session(p);
        return -1;
    }

    r = sd_bus_message_new_method_call(
        p->bus, &m,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast",
        "SelectSources");
    if (r >= 0) {
        r = sd_bus_message_append(m, "o", p->session_handle);
        if (r >= 0)
            r = sd_bus_message_open_container(m, 'a', "{sv}");
        if (r >= 0)
            r = sd_bus_message_append(m, "{sv}", "handle_token", "s", req_token);
        if (r >= 0)
            r = sd_bus_message_append(m, "{sv}", "types", "u", (uint32_t)1); /* MONITOR */
        if (r >= 0)
            r = sd_bus_message_append(m, "{sv}", "multiple", "b", 0);
        if (r >= 0)
            r = sd_bus_message_append(m, "{sv}", "cursor_mode", "u", (uint32_t)1); /* Hidden */
        if (r >= 0)
            r = sd_bus_message_append(m, "{sv}", "persist_mode", "u", (uint32_t)2); /* Persist */
        if (r >= 0 && saved_token[0] != '\0')
            r = sd_bus_message_append(m, "{sv}", "restore_token", "s", saved_token);
        if (r >= 0)
            r = sd_bus_message_close_container(m);
    }

    if (r >= 0)
        r = sd_bus_call(p->bus, m, 10000000ULL, &err, &reply);
    sd_bus_message_unref(m);
    m = NULL;
    sd_bus_message_unref(reply);
    reply = NULL;
    if (r < 0) {
        log_msg("PORTAL", "SelectSources failed: %s", err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        sd_bus_slot_unref(slot);
        portal_close_session(p);
        return -1;
    }
    sd_bus_error_free(&err);

    r = portal_wait_response(ctx, p->bus, &wst, 10000);
    sd_bus_slot_unref(slot);
    slot = NULL;
    if (r < 0 || wst.response != 0) {
        log_msg("PORTAL", "SelectSources response failed (r=%d, resp=%u)", r, wst.response);
        portal_close_session(p);
        return -1;
    }

    /* 3. Start */
    snprintf(req_token, sizeof(req_token), "hyperled_%d_%u", (int)getpid(), ++ctx->portal_token_seq);
    portal_format_req_path(p->bus, req_token, req_path, sizeof(req_path));

    memset(&wst, 0, sizeof(wst));
    r = sd_bus_match_signal(p->bus, &slot,
                            "org.freedesktop.portal.Desktop", req_path,
                            "org.freedesktop.portal.Request", "Response",
                            portal_response_cb, &wst);
    if (r < 0) {
        portal_close_session(p);
        return -1;
    }

    log_msg("PORTAL", "Requesting Wayland desktop ScreenCast stream%s...",
            saved_token[0] ? " (using saved restore token)" : "");
    r = sd_bus_call_method(
        p->bus,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast",
        "Start",
        &err, &reply,
        "osa{sv}",
        p->session_handle,
        "",
        1,
        "handle_token", "s", req_token);
    sd_bus_message_unref(reply);
    reply = NULL;
    if (r < 0) {
        log_msg("PORTAL", "Start failed: %s", err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        sd_bus_slot_unref(slot);
        portal_close_session(p);
        return -1;
    }
    sd_bus_error_free(&err);

    r = portal_wait_response(ctx, p->bus, &wst, 60000);
    sd_bus_slot_unref(slot);
    slot = NULL;
    if (r < 0) {
        log_msg("PORTAL", "Start wait interrupted/timed out (r=%d)", r);
        portal_close_session(p);
        return -1;
    }
    if (wst.response == 1) {
        log_msg("PORTAL", "ScreenCast permission cancelled by user; pausing portal prompts until next session or RESUME");
        portal_close_session(p);
        return 1;
    }
    if (wst.response != 0 || !wst.has_node_id) {
        log_msg("PORTAL", "Start returned no stream (resp=%u, has_node=%d)", wst.response, wst.has_node_id);
        portal_close_session(p);
        return -1;
    }

    if (wst.restore_token[0] != '\0')
        save_portal_restore_token(wst.restore_token);

    p->node_id = wst.node_id;

    /* 4. OpenPipeWireRemote */
    r = sd_bus_call_method(
        p->bus,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast",
        "OpenPipeWireRemote",
        &err, &reply,
        "oa{sv}", p->session_handle, 0);
    if (r < 0 || !reply) {
        log_msg("PORTAL", "OpenPipeWireRemote failed: %s", err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        sd_bus_message_unref(reply);
        portal_close_session(p);
        return -1;
    }
    sd_bus_error_free(&err);

    int raw_fd = -1;
    r = sd_bus_message_read(reply, "h", &raw_fd);
    if (r < 0 || raw_fd < 0) {
        log_msg("PORTAL", "OpenPipeWireRemote returned invalid fd");
        sd_bus_message_unref(reply);
        portal_close_session(p);
        return -1;
    }
    p->pw_fd = fcntl(raw_fd, F_DUPFD_CLOEXEC, 0);
    sd_bus_message_unref(reply);
    if (p->pw_fd < 0) {
        log_msg("PORTAL", "fcntl(F_DUPFD_CLOEXEC) failed: %s", strerror(errno));
        portal_close_session(p);
        return -1;
    }

    log_msg("PORTAL", "Wayland ScreenCast stream ready (node_id=%u, pw_fd=%d)",
            p->node_id, p->pw_fd);
    return 0;
}

#else /* !HYPERLED_ENABLE_PORTAL */

#include <unistd.h>

void portal_close_session(struct portal_ctx *p) {
    if (p && p->pw_fd >= 0) {
        close(p->pw_fd);
        p->pw_fd = -1;
    }
}

int portal_probe_available(void) {
    return 0;
}

int portal_start_session(struct bridge_ctx *ctx) {
    (void)ctx;
    return -1;
}

#endif /* HYPERLED_ENABLE_PORTAL */
