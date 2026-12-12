/*
 * hyperled-tray - Zero-dependency SteamOS / KDE Plasma StatusNotifierItem tray icon.
 *
 * Links only libsystemd (sd-bus) and libc so it runs on stock immutable SteamOS
 * and any systemd Linux desktop without python-gobject, GTK, Qt, or /usr/share/icons
 * modifications. Exports:
 *   - org.kde.StatusNotifierItem at /StatusNotifierItem (with embedded 24x24 ARGB32 IconPixmap)
 *   - com.canonical.dbusmenu at /MenuBar
 *
 * Talks to HyperLED's local UNIX stream control socket ($XDG_RUNTIME_DIR/hyperled/tray.sock)
 * to query live daemon/capture/profile status, mint one-time Web UI auth tickets
 * (launched in the user's default browser via xdg-open), and toggle services.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#define ICON_SIZE 24
#define ICON_BYTES (ICON_SIZE * ICON_SIZE * 4)
#define MAX_PROFILES 20

#define MENU_ID_ROOT 0
#define MENU_ID_STATUS 1
#define MENU_ID_SEP1 2
#define MENU_ID_OPEN_WEBUI 3
#define MENU_ID_OPEN_LED_HW 4
#define MENU_ID_SEP2 5
#define MENU_ID_TOGGLE_HYPERHDR 6
#define MENU_ID_TOGGLE_PIPE 7
#define MENU_ID_NEXT_MONITOR 8
#define MENU_ID_SEP3 9
#define MENU_ID_PROFILES_BASE 100

struct profile_entry {
    char app_id[64];
    char name[128];
};

struct tray_state {
    sd_bus *bus;
    char service_name[96];
    char ctl_sock_path[108];
    uint32_t menu_revision;
    bool hyperhdr_running;
    bool pipe_running;
    bool pipe_paused;
    bool ipc_reachable;
    char active_profile[64];
    char active_profile_name[128];
    int profile_count;
    struct profile_entry profiles[MAX_PROFILES];
    uint8_t icon_argb[ICON_BYTES];
};

static volatile sig_atomic_t g_running = 1;

static void handle_sigterm(int sig) {
    (void)sig;
    g_running = 0;
}

static void resolve_default_ctl_sock(char *out, size_t out_sz) {
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0] == '/') {
        snprintf(out, out_sz, "%s/hyperled/tray.sock", xdg);
    } else {
        snprintf(out, out_sz, "/tmp/hyperled-%u/tray.sock", (unsigned)getuid());
    }
}

/* Render a 24x24 big-endian ARGB32 monitor + ambient LED halo icon. */
static void render_icon_pixmap(struct tray_state *st) {
    memset(st->icon_argb, 0, sizeof(st->icon_argb));

    for (int y = 0; y < ICON_SIZE; y++) {
        for (int x = 0; x < ICON_SIZE; x++) {
            uint8_t a = 0, r = 0, g = 0, b = 0;

            /* Monitor stand at bottom (rows 20..22) */
            if (y == 20 && x >= 10 && x <= 13) {
                a = 235; r = 140; g = 158; b = 176;
            } else if (y == 21 && x >= 7 && x <= 16) {
                a = 245; r = 160; g = 178; b = 196;
            } else if (x >= 2 && x <= 21 && y >= 3 && y <= 18) {
                /* Monitor outer perimeter & ambient halo (2px border) */
                bool is_corner_cut =
                    (x == 2 && y == 3) || (x == 21 && y == 3) ||
                    (x == 2 && y == 18) || (x == 21 && y == 18);
                if (!is_corner_cut) {
                    bool on_rim = (x <= 3 || x >= 20 || y <= 4 || y >= 17);
                    if (on_rim) {
                        a = 255;
                        if (st->hyperhdr_running) {
                            if (y <= 4) {
                                /* Top edge: electric cyan-blue */
                                r = 26; g = 175; b = 255;
                            } else if (y >= 17) {
                                /* Bottom edge: warm amber-orange */
                                r = 255; g = 167; b = 38;
                            } else if (x <= 3) {
                                /* Left edge: emerald green */
                                r = 76; g = 205; b = 110;
                            } else {
                                /* Right edge: vivid magenta-violet */
                                r = 196; g = 92; b = 255;
                            }
                        } else {
                            /* Stopped: cool slate rim */
                            r = 104; g = 124; b = 144;
                        }
                    } else {
                        /* Inner dark screen */
                        a = 248;
                        r = 16; g = 23; b = 32;

                        /* Center status LED dot (3x3 at x=10..13, y=9..12) */
                        if (x >= 10 && x <= 13 && y >= 9 && y <= 12) {
                            if (st->hyperhdr_running && st->pipe_running) {
                                r = 76; g = 217; b = 100;
                            } else if (st->hyperhdr_running) {
                                r = 255; g = 183; b = 77;
                            } else {
                                r = 110; g = 128; b = 145;
                            }
                        }
                    }
                }
            }

            size_t idx = ((size_t)y * ICON_SIZE + (size_t)x) * 4;
            st->icon_argb[idx + 0] = a;
            st->icon_argb[idx + 1] = r;
            st->icon_argb[idx + 2] = g;
            st->icon_argb[idx + 3] = b;
        }
    }
}

static bool ipc_request(const char *sock_path, const char *cmd, char *reply, size_t reply_sz) {
    if (reply && reply_sz > 0) {
        reply[0] = '\0';
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }

    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 500000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return false;
    }

    size_t cmd_len = strlen(cmd);
    if (send(fd, cmd, cmd_len, MSG_NOSIGNAL) < 0) {
        close(fd);
        return false;
    }

    if (reply && reply_sz > 1) {
        size_t total = 0;
        while (total + 1 < reply_sz) {
            ssize_t n = recv(fd, reply + total, reply_sz - 1 - total, 0);
            if (n <= 0) {
                break;
            }
            total += (size_t)n;
            if (memchr(reply, '\n', total) != NULL) {
                break;
            }
        }
        reply[total] = '\0';
        char *nl = strpbrk(reply, "\r\n");
        if (nl) {
            *nl = '\0';
        }
    }

    close(fd);
    return true;
}

static bool refresh_state_from_ipc(struct tray_state *st) {
    char buf[2048];
    bool prev_hdr = st->hyperhdr_running;
    bool prev_pipe = st->pipe_running;
    bool prev_paused = st->pipe_paused;
    bool prev_reach = st->ipc_reachable;
    char prev_active[64];
    snprintf(prev_active, sizeof(prev_active), "%s", st->active_profile);
    int prev_count = st->profile_count;

    if (!ipc_request(st->ctl_sock_path, "STATUS\n", buf, sizeof(buf)) ||
        strncmp(buf, "OK", 2) != 0) {
        st->ipc_reachable = false;
        st->hyperhdr_running = false;
        st->pipe_running = false;
        st->pipe_paused = false;
        render_icon_pixmap(st);
        return (prev_reach != st->ipc_reachable);
    }

    st->ipc_reachable = true;
    st->profile_count = 0;

    char *saveptr = NULL;
    char *tok = strtok_r(buf, "\t", &saveptr);
    while ((tok = strtok_r(NULL, "\t", &saveptr)) != NULL) {
        if (strncmp(tok, "hyperhdr=", 9) == 0) {
            st->hyperhdr_running = (tok[9] == '1');
        } else if (strncmp(tok, "pipe=", 5) == 0) {
            st->pipe_running = (tok[5] == '1');
        } else if (strncmp(tok, "paused=", 7) == 0) {
            st->pipe_paused = (tok[7] == '1');
        } else if (strncmp(tok, "active=", 7) == 0) {
            snprintf(st->active_profile, sizeof(st->active_profile), "%s", tok + 7);
        } else if (strncmp(tok, "active_name=", 12) == 0) {
            snprintf(st->active_profile_name, sizeof(st->active_profile_name), "%s", tok + 12);
        } else if (strncmp(tok, "profiles=", 9) == 0) {
            char *plist = tok + 9;
            char *psave = NULL;
            char *pitem = strtok_r(plist, "|", &psave);
            while (pitem && st->profile_count < MAX_PROFILES) {
                char *colon = strchr(pitem, ':');
                if (colon && colon != pitem) {
                    *colon = '\0';
                    struct profile_entry *pe = &st->profiles[st->profile_count++];
                    snprintf(pe->app_id, sizeof(pe->app_id), "%s", pitem);
                    snprintf(pe->name, sizeof(pe->name), "%s", colon + 1);
                }
                pitem = strtok_r(NULL, "|", &psave);
            }
        }
    }

    render_icon_pixmap(st);
    bool changed = (prev_hdr != st->hyperhdr_running) ||
                   (prev_pipe != st->pipe_running) ||
                   (prev_paused != st->pipe_paused) ||
                   (prev_reach != st->ipc_reachable) ||
                   (prev_count != st->profile_count) ||
                   (strcmp(prev_active, st->active_profile) != 0);
    return changed;
}

static void launch_url_in_browser(const char *url) {
    if (!url || strncmp(url, "http://127.0.0.1:", 17) != 0) {
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) {
                close(devnull);
            }
        }
        execlp("xdg-open", "xdg-open", url, (char *)NULL);
        _exit(127);
    }
}

static void open_webui_fragment(struct tray_state *st, const char *fragment) {
    char cmd[96];
    char reply[1024];
    snprintf(cmd, sizeof(cmd), "TICKET %s\n", fragment ? fragment : "profile");
    if (ipc_request(st->ctl_sock_path, cmd, reply, sizeof(reply)) &&
        strncmp(reply, "OK\t", 3) == 0) {
        launch_url_in_browser(reply + 3);
    }
}

static void emit_tray_updates(struct tray_state *st, bool layout_changed) {
    if (!st->bus) {
        return;
    }
    sd_bus_emit_signal(st->bus, "/StatusNotifierItem", "org.kde.StatusNotifierItem", "NewIcon", "");
    sd_bus_emit_signal(st->bus, "/StatusNotifierItem", "org.kde.StatusNotifierItem", "NewToolTip", "");
    if (layout_changed) {
        st->menu_revision++;
        sd_bus_emit_signal(
            st->bus,
            "/MenuBar",
            "com.canonical.dbusmenu",
            "LayoutUpdated",
            "ui",
            st->menu_revision,
            0
        );
    }
}

static void format_status_line(const struct tray_state *st, char *out, size_t out_sz) {
    if (!st->ipc_reachable) {
        snprintf(out, out_sz, "HyperLED: Backend Offline");
        return;
    }
    const char *hdr_str = st->hyperhdr_running ? "HyperHDR On" : "HyperHDR Off";
    const char *cap_str = st->pipe_running
        ? "Capture Active"
        : (st->pipe_paused ? "Capture Paused" : "Capture Off");
    const char *prof = st->active_profile_name[0] ? st->active_profile_name : "Global profile";
    snprintf(out, out_sz, "%s · %s · %s", hdr_str, cap_str, prof);
}

static void dispatch_menu_click(struct tray_state *st, int32_t id) {
    char reply[256];
    if (id == MENU_ID_OPEN_WEBUI) {
        open_webui_fragment(st, "profile");
        return;
    }
    if (id == MENU_ID_OPEN_LED_HW) {
        open_webui_fragment(st, "led-hardware");
        return;
    }
    if (id == MENU_ID_TOGGLE_HYPERHDR) {
        ipc_request(st->ctl_sock_path, "TOGGLE_HYPERHDR\n", reply, sizeof(reply));
    } else if (id == MENU_ID_TOGGLE_PIPE) {
        ipc_request(st->ctl_sock_path, "TOGGLE_PIPE\n", reply, sizeof(reply));
    } else if (id == MENU_ID_NEXT_MONITOR) {
        ipc_request(st->ctl_sock_path, "NEXT_MONITOR\n", reply, sizeof(reply));
    } else if (id >= MENU_ID_PROFILES_BASE && id < MENU_ID_PROFILES_BASE + st->profile_count) {
        int idx = id - MENU_ID_PROFILES_BASE;
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "APPLY_PROFILE %s\n", st->profiles[idx].app_id);
        ipc_request(st->ctl_sock_path, cmd, reply, sizeof(reply));
    } else {
        return;
    }

    refresh_state_from_ipc(st);
    emit_tray_updates(st, true);
}

/* ---------------- StatusNotifierItem handlers ---------------- */

static int sni_get_string_prop(
    sd_bus *bus,
    const char *path,
    const char *interface,
    const char *property,
    sd_bus_message *reply,
    void *userdata,
    sd_bus_error *ret_error
) {
    (void)bus; (void)path; (void)interface; (void)userdata; (void)ret_error;
    if (strcmp(property, "Category") == 0) {
        return sd_bus_message_append(reply, "s", "ApplicationStatus");
    }
    if (strcmp(property, "Id") == 0) {
        return sd_bus_message_append(reply, "s", "hyperled");
    }
    if (strcmp(property, "Title") == 0) {
        return sd_bus_message_append(reply, "s", "HyperLED");
    }
    if (strcmp(property, "Status") == 0) {
        return sd_bus_message_append(reply, "s", "Active");
    }
    return sd_bus_message_append(reply, "s", "");
}

static int sni_get_window_id(
    sd_bus *bus, const char *path, const char *interface, const char *property,
    sd_bus_message *reply, void *userdata, sd_bus_error *ret_error
) {
    (void)bus; (void)path; (void)interface; (void)property; (void)userdata; (void)ret_error;
    return sd_bus_message_append(reply, "i", 0);
}

static int sni_get_item_is_menu(
    sd_bus *bus, const char *path, const char *interface, const char *property,
    sd_bus_message *reply, void *userdata, sd_bus_error *ret_error
) {
    (void)bus; (void)path; (void)interface; (void)property; (void)userdata; (void)ret_error;
    return sd_bus_message_append(reply, "b", 0);
}

static int sni_get_menu_path(
    sd_bus *bus, const char *path, const char *interface, const char *property,
    sd_bus_message *reply, void *userdata, sd_bus_error *ret_error
) {
    (void)bus; (void)path; (void)interface; (void)property; (void)userdata; (void)ret_error;
    return sd_bus_message_append(reply, "o", "/MenuBar");
}

static int append_pixmap_array(sd_bus_message *reply, const uint8_t *argb, bool include) {
    int r = sd_bus_message_open_container(reply, 'a', "(iiay)");
    if (r < 0) return r;
    if (include && argb) {
        r = sd_bus_message_open_container(reply, 'r', "iiay");
        if (r < 0) return r;
        r = sd_bus_message_append(reply, "ii", ICON_SIZE, ICON_SIZE);
        if (r < 0) return r;
        r = sd_bus_message_append_array(reply, 'y', argb, ICON_BYTES);
        if (r < 0) return r;
        r = sd_bus_message_close_container(reply);
        if (r < 0) return r;
    }
    return sd_bus_message_close_container(reply);
}

static int sni_get_icon_pixmap(
    sd_bus *bus, const char *path, const char *interface, const char *property,
    sd_bus_message *reply, void *userdata, sd_bus_error *ret_error
) {
    (void)bus; (void)path; (void)interface; (void)ret_error;
    struct tray_state *st = userdata;
    bool include = (strcmp(property, "IconPixmap") == 0);
    return append_pixmap_array(reply, st->icon_argb, include);
}

static int sni_get_tooltip(
    sd_bus *bus, const char *path, const char *interface, const char *property,
    sd_bus_message *reply, void *userdata, sd_bus_error *ret_error
) {
    (void)bus; (void)path; (void)interface; (void)property; (void)ret_error;
    struct tray_state *st = userdata;
    char sub[256];
    format_status_line(st, sub, sizeof(sub));

    int r = sd_bus_message_open_container(reply, 'r', "sa(iiay)ss");
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "s", "");
    if (r < 0) return r;
    r = append_pixmap_array(reply, NULL, false);
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "ss", "HyperLED", sub);
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int sni_method_activate(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    struct tray_state *st = userdata;
    int32_t x = 0, y = 0;
    sd_bus_message_read(m, "ii", &x, &y);
    open_webui_fragment(st, "profile");
    return sd_bus_reply_method_return(m, "");
}

static int sni_method_secondary_activate(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    struct tray_state *st = userdata;
    int32_t x = 0, y = 0;
    sd_bus_message_read(m, "ii", &x, &y);
    dispatch_menu_click(st, MENU_ID_TOGGLE_PIPE);
    return sd_bus_reply_method_return(m, "");
}

static int sni_method_context_menu(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)userdata; (void)ret_error;
    int32_t x = 0, y = 0;
    sd_bus_message_read(m, "ii", &x, &y);
    return sd_bus_reply_method_return(m, "");
}

static int sni_method_scroll(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)userdata; (void)ret_error;
    int32_t delta = 0;
    const char *orient = NULL;
    sd_bus_message_read(m, "is", &delta, &orient);
    return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable sni_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Category", "s", sni_get_string_prop, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Id", "s", sni_get_string_prop, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Title", "s", sni_get_string_prop, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Status", "s", sni_get_string_prop, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("WindowId", "i", sni_get_window_id, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("IconName", "s", sni_get_string_prop, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("IconPixmap", "a(iiay)", sni_get_icon_pixmap, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("OverlayIconName", "s", sni_get_string_prop, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("OverlayIconPixmap", "a(iiay)", sni_get_icon_pixmap, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("AttentionIconName", "s", sni_get_string_prop, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("AttentionIconPixmap", "a(iiay)", sni_get_icon_pixmap, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("AttentionMovieName", "s", sni_get_string_prop, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("ToolTip", "(sa(iiay)ss)", sni_get_tooltip, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("ItemIsMenu", "b", sni_get_item_is_menu, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Menu", "o", sni_get_menu_path, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_METHOD("ContextMenu", "ii", "", sni_method_context_menu, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Activate", "ii", "", sni_method_activate, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SecondaryActivate", "ii", "", sni_method_secondary_activate, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Scroll", "is", "", sni_method_scroll, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("NewTitle", "", 0),
    SD_BUS_SIGNAL("NewIcon", "", 0),
    SD_BUS_SIGNAL("NewAttentionIcon", "", 0),
    SD_BUS_SIGNAL("NewOverlayIcon", "", 0),
    SD_BUS_SIGNAL("NewToolTip", "", 0),
    SD_BUS_SIGNAL("NewStatus", "s", 0),
    SD_BUS_VTABLE_END
};

/* ---------------- com.canonical.dbusmenu helpers & handlers ---------------- */

static int dict_add_str(sd_bus_message *m, const char *key, const char *val) {
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", key);
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'v', "s");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", val);
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

static int dict_add_bool(sd_bus_message *m, const char *key, bool val) {
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", key);
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'v', "b");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "b", val ? 1 : 0);
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

static int dict_add_int32(sd_bus_message *m, const char *key, int32_t val) {
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", key);
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'v', "i");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "i", val);
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

static int append_item_props(sd_bus_message *m, const struct tray_state *st, int32_t id) {
    int r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r < 0) return r;

    if (id == MENU_ID_ROOT) {
        r = dict_add_str(m, "children-display", "submenu");
        if (r < 0) return r;
    } else if (id == MENU_ID_SEP1 || id == MENU_ID_SEP2 || id == MENU_ID_SEP3) {
        r = dict_add_str(m, "type", "separator");
        if (r < 0) return r;
        r = dict_add_bool(m, "visible", id != MENU_ID_SEP3 || st->profile_count > 0);
        if (r < 0) return r;
    } else if (id == MENU_ID_STATUS) {
        char line[256];
        format_status_line(st, line, sizeof(line));
        r = dict_add_str(m, "label", line);
        if (r < 0) return r;
        r = dict_add_bool(m, "enabled", false);
        if (r < 0) return r;
        r = dict_add_bool(m, "visible", true);
        if (r < 0) return r;
    } else if (id == MENU_ID_OPEN_WEBUI) {
        r = dict_add_str(m, "label", "Configure HyperLED (Web UI)...");
        if (r < 0) return r;
        r = dict_add_bool(m, "enabled", st->ipc_reachable);
        if (r < 0) return r;
        r = dict_add_bool(m, "visible", true);
        if (r < 0) return r;
    } else if (id == MENU_ID_OPEN_LED_HW) {
        r = dict_add_str(m, "label", "LED Hardware & Layout Setup...");
        if (r < 0) return r;
        r = dict_add_bool(m, "enabled", st->ipc_reachable);
        if (r < 0) return r;
        r = dict_add_bool(m, "visible", true);
        if (r < 0) return r;
    } else if (id == MENU_ID_TOGGLE_HYPERHDR) {
        r = dict_add_str(m, "label", st->hyperhdr_running ? "Stop HyperHDR" : "Start HyperHDR");
        if (r < 0) return r;
        r = dict_add_bool(m, "enabled", st->ipc_reachable);
        if (r < 0) return r;
        r = dict_add_bool(m, "visible", true);
        if (r < 0) return r;
    } else if (id == MENU_ID_TOGGLE_PIPE) {
        r = dict_add_str(m, "label", st->pipe_running ? "Pause Screen Capture" : "Start Screen Capture");
        if (r < 0) return r;
        r = dict_add_bool(m, "enabled", st->ipc_reachable);
        if (r < 0) return r;
        r = dict_add_bool(m, "visible", true);
        if (r < 0) return r;
    } else if (id == MENU_ID_NEXT_MONITOR) {
        r = dict_add_str(m, "label", "Switch Monitor (Next)");
        if (r < 0) return r;
        r = dict_add_bool(m, "enabled", st->ipc_reachable && st->pipe_running);
        if (r < 0) return r;
        r = dict_add_bool(m, "visible", true);
        if (r < 0) return r;
    } else if (id >= MENU_ID_PROFILES_BASE && id < MENU_ID_PROFILES_BASE + st->profile_count) {
        int idx = id - MENU_ID_PROFILES_BASE;
        char label[196];
        snprintf(label, sizeof(label), "Profile: %s", st->profiles[idx].name);
        bool is_active = (strcmp(st->profiles[idx].app_id, st->active_profile) == 0);
        r = dict_add_str(m, "label", label);
        if (r < 0) return r;
        r = dict_add_bool(m, "enabled", st->ipc_reachable);
        if (r < 0) return r;
        r = dict_add_bool(m, "visible", true);
        if (r < 0) return r;
        r = dict_add_str(m, "toggle-type", "radio");
        if (r < 0) return r;
        r = dict_add_int32(m, "toggle-state", is_active ? 1 : 0);
        if (r < 0) return r;
    }

    return sd_bus_message_close_container(m);
}

static int append_leaf_variant(sd_bus_message *m, const struct tray_state *st, int32_t id) {
    int r = sd_bus_message_open_container(m, 'v', "(ia{sv}av)");
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'r', "ia{sv}av");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "i", id);
    if (r < 0) return r;
    r = append_item_props(m, st, id);
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'a', "v");
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    r = sd_bus_message_close_container(m);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

static int menu_get_version(
    sd_bus *bus, const char *path, const char *interface, const char *property,
    sd_bus_message *reply, void *userdata, sd_bus_error *ret_error
) {
    (void)bus; (void)path; (void)interface; (void)property; (void)userdata; (void)ret_error;
    return sd_bus_message_append(reply, "u", 3u);
}

static int menu_get_str_prop(
    sd_bus *bus, const char *path, const char *interface, const char *property,
    sd_bus_message *reply, void *userdata, sd_bus_error *ret_error
) {
    (void)bus; (void)path; (void)interface; (void)userdata; (void)ret_error;
    if (strcmp(property, "TextDirection") == 0) {
        return sd_bus_message_append(reply, "s", "ltr");
    }
    return sd_bus_message_append(reply, "s", "normal");
}

static int menu_get_icon_theme_path(
    sd_bus *bus, const char *path, const char *interface, const char *property,
    sd_bus_message *reply, void *userdata, sd_bus_error *ret_error
) {
    (void)bus; (void)path; (void)interface; (void)property; (void)userdata; (void)ret_error;
    int r = sd_bus_message_open_container(reply, 'a', "s");
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

static int menu_method_get_layout(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    struct tray_state *st = userdata;
    int32_t parent_id = 0;
    int32_t recursion_depth = -1;
    int r = sd_bus_message_read(m, "ii", &parent_id, &recursion_depth);
    if (r < 0) return r;
    r = sd_bus_message_skip(m, "as");
    if (r < 0) return r;

    sd_bus_message *reply = NULL;
    r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;

    r = sd_bus_message_append(reply, "u", st->menu_revision);
    if (r < 0) goto out;

    r = sd_bus_message_open_container(reply, 'r', "ia{sv}av");
    if (r < 0) goto out;
    r = sd_bus_message_append(reply, "i", parent_id);
    if (r < 0) goto out;
    r = append_item_props(reply, st, parent_id);
    if (r < 0) goto out;

    r = sd_bus_message_open_container(reply, 'a', "v");
    if (r < 0) goto out;

    if (parent_id == MENU_ID_ROOT && recursion_depth != 0) {
        static const int32_t fixed_ids[] = {
            MENU_ID_STATUS,
            MENU_ID_SEP1,
            MENU_ID_OPEN_WEBUI,
            MENU_ID_OPEN_LED_HW,
            MENU_ID_SEP2,
            MENU_ID_TOGGLE_HYPERHDR,
            MENU_ID_TOGGLE_PIPE,
            MENU_ID_NEXT_MONITOR,
            MENU_ID_SEP3,
        };
        for (size_t i = 0; i < sizeof(fixed_ids) / sizeof(fixed_ids[0]); i++) {
            r = append_leaf_variant(reply, st, fixed_ids[i]);
            if (r < 0) goto out;
        }
        for (int i = 0; i < st->profile_count; i++) {
            r = append_leaf_variant(reply, st, MENU_ID_PROFILES_BASE + i);
            if (r < 0) goto out;
        }
    }

    r = sd_bus_message_close_container(reply);
    if (r < 0) goto out;
    r = sd_bus_message_close_container(reply);
    if (r < 0) goto out;

    r = sd_bus_send(NULL, reply, NULL);
out:
    sd_bus_message_unref(reply);
    return r;
}

static int menu_method_get_group_properties(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    struct tray_state *st = userdata;

    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;

    r = sd_bus_message_open_container(reply, 'a', "(ia{sv})");
    if (r < 0) goto out;

    r = sd_bus_message_enter_container(m, 'a', "i");
    if (r < 0) goto out;

    int32_t id = 0;
    while ((r = sd_bus_message_read(m, "i", &id)) > 0) {
        r = sd_bus_message_open_container(reply, 'r', "ia{sv}");
        if (r < 0) goto out;
        r = sd_bus_message_append(reply, "i", id);
        if (r < 0) goto out;
        r = append_item_props(reply, st, id);
        if (r < 0) goto out;
        r = sd_bus_message_close_container(reply);
        if (r < 0) goto out;
    }
    if (r < 0) goto out;
    r = sd_bus_message_exit_container(m);
    if (r < 0) goto out;
    r = sd_bus_message_skip(m, "as");
    if (r < 0) goto out;

    r = sd_bus_message_close_container(reply);
    if (r < 0) goto out;
    r = sd_bus_send(NULL, reply, NULL);
out:
    sd_bus_message_unref(reply);
    return r;
}

static int menu_method_get_property(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)userdata; (void)ret_error;
    int32_t id = 0;
    const char *name = NULL;
    int r = sd_bus_message_read(m, "is", &id, &name);
    if (r < 0) return r;
    return sd_bus_reply_method_return(m, "v", "s", "");
}

static int menu_method_event(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    struct tray_state *st = userdata;
    int32_t id = 0;
    const char *event_id = NULL;
    int r = sd_bus_message_read(m, "is", &id, &event_id);
    if (r < 0) return r;
    r = sd_bus_message_skip(m, "vu");
    if (r < 0) return r;

    if (event_id && strcmp(event_id, "clicked") == 0) {
        dispatch_menu_click(st, id);
    }
    return sd_bus_reply_method_return(m, "");
}

static int menu_method_event_group(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    struct tray_state *st = userdata;
    int r = sd_bus_message_enter_container(m, 'a', "(isvu)");
    if (r < 0) return r;

    while ((r = sd_bus_message_enter_container(m, 'r', "isvu")) > 0) {
        int32_t id = 0;
        const char *event_id = NULL;
        r = sd_bus_message_read(m, "is", &id, &event_id);
        if (r < 0) return r;
        r = sd_bus_message_skip(m, "vu");
        if (r < 0) return r;
        r = sd_bus_message_exit_container(m);
        if (r < 0) return r;
        if (event_id && strcmp(event_id, "clicked") == 0) {
            dispatch_menu_click(st, id);
        }
    }
    if (r < 0) return r;
    r = sd_bus_message_exit_container(m);
    if (r < 0) return r;

    sd_bus_message *reply = NULL;
    r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "i");
    if (r >= 0) r = sd_bus_message_close_container(reply);
    if (r >= 0) r = sd_bus_send(NULL, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int menu_method_about_to_show(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    struct tray_state *st = userdata;
    int32_t id = 0;
    sd_bus_message_read(m, "i", &id);
    bool changed = refresh_state_from_ipc(st);
    if (changed) {
        st->menu_revision++;
    }
    return sd_bus_reply_method_return(m, "b", changed ? 1 : 0);
}

static int menu_method_about_to_show_group(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    struct tray_state *st = userdata;
    sd_bus_message_skip(m, "ai");
    bool changed = refresh_state_from_ipc(st);
    if (changed) {
        st->menu_revision++;
    }

    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "i");
    if (r >= 0 && changed) {
        r = sd_bus_message_append(reply, "i", 0);
    }
    if (r >= 0) r = sd_bus_message_close_container(reply);
    if (r >= 0) r = sd_bus_message_open_container(reply, 'a', "i");
    if (r >= 0) r = sd_bus_message_close_container(reply);
    if (r >= 0) r = sd_bus_send(NULL, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static const sd_bus_vtable menu_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Version", "u", menu_get_version, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("TextDirection", "s", menu_get_str_prop, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("Status", "s", menu_get_str_prop, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_PROPERTY("IconThemePath", "as", menu_get_icon_theme_path, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_METHOD("GetLayout", "iias", "u(ia{sv}av)", menu_method_get_layout, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetGroupProperties", "aias", "a(ia{sv})", menu_method_get_group_properties, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetProperty", "is", "v", menu_method_get_property, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Event", "isvu", "", menu_method_event, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("EventGroup", "a(isvu)", "ai", menu_method_event_group, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("AboutToShow", "i", "b", menu_method_about_to_show, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("AboutToShowGroup", "ai", "aiai", menu_method_about_to_show_group, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("ItemsPropertiesUpdated", "a(ia{sv})a(ias)", 0),
    SD_BUS_SIGNAL("LayoutUpdated", "ui", 0),
    SD_BUS_VTABLE_END
};

/* ---------------- StatusNotifierWatcher ownership & registration ---------------- */

static bool watcher_has_owner(sd_bus *bus) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int owned = 0;
    int r = sd_bus_call_method(
        bus,
        "org.freedesktop.DBus",
        "/org/freedesktop/DBus",
        "org.freedesktop.DBus",
        "NameHasOwner",
        &err,
        &reply,
        "s",
        "org.kde.StatusNotifierWatcher"
    );
    if (r >= 0 && reply) {
        sd_bus_message_read(reply, "b", &owned);
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return owned != 0;
}

static bool register_with_watcher(struct tray_state *st) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(
        st->bus,
        "org.kde.StatusNotifierWatcher",
        "/StatusNotifierWatcher",
        "org.kde.StatusNotifierWatcher",
        "RegisterStatusNotifierItem",
        &err,
        NULL,
        "s",
        st->service_name
    );
    sd_bus_error_free(&err);
    return r >= 0;
}

static int on_watcher_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)ret_error;
    struct tray_state *st = userdata;
    const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0) {
        return 0;
    }
    if (name && strcmp(name, "org.kde.StatusNotifierWatcher") == 0) {
        if (new_owner && new_owner[0] != '\0') {
            register_with_watcher(st);
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    struct tray_state st;
    memset(&st, 0, sizeof(st));
    st.menu_revision = 1;
    snprintf(st.active_profile, sizeof(st.active_profile), "default");
    snprintf(st.active_profile_name, sizeof(st.active_profile_name), "Global profile");
    resolve_default_ctl_sock(st.ctl_sock_path, sizeof(st.ctl_sock_path));

    bool probe_only = false;
    int opt;
    while ((opt = getopt(argc, argv, "ps:")) != -1) {
        switch (opt) {
            case 'p':
                probe_only = true;
                break;
            case 's':
                snprintf(st.ctl_sock_path, sizeof(st.ctl_sock_path), "%s", optarg);
                break;
            default:
                fprintf(stderr, "Usage: %s [-p] [-s tray_ctl_sock]\n", argv[0]);
                return 2;
        }
    }

    int r = sd_bus_open_user(&st.bus);
    if (r < 0) {
        if (probe_only) {
            return 1;
        }
        fprintf(stderr, "hyperled-tray: failed opening user session D-Bus: %s\n", strerror(-r));
        return 1;
    }

    if (probe_only) {
        bool owned = watcher_has_owner(st.bus);
        sd_bus_unref(st.bus);
        return owned ? 0 : 1;
    }

    if (!watcher_has_owner(st.bus)) {
        sd_bus_unref(st.bus);
        return 2;
    }

    struct sigaction sa_term;
    memset(&sa_term, 0, sizeof(sa_term));
    sa_term.sa_handler = handle_sigterm;
    sigaction(SIGTERM, &sa_term, NULL);
    sigaction(SIGINT, &sa_term, NULL);

    /* Automatically reap xdg-open child processes without leaving zombies. */
    struct sigaction sa_chld;
    memset(&sa_chld, 0, sizeof(sa_chld));
    sa_chld.sa_handler = SIG_IGN;
    sa_chld.sa_flags = SA_NOCLDWAIT;
    sigaction(SIGCHLD, &sa_chld, NULL);

    refresh_state_from_ipc(&st);

    sd_bus_slot *sni_slot = NULL;
    sd_bus_slot *menu_slot = NULL;
    sd_bus_slot *match_slot = NULL;

    r = sd_bus_add_object_vtable(
        st.bus, &sni_slot, "/StatusNotifierItem", "org.kde.StatusNotifierItem", sni_vtable, &st
    );
    if (r < 0) {
        fprintf(stderr, "hyperled-tray: failed adding StatusNotifierItem vtable: %s\n", strerror(-r));
        sd_bus_unref(st.bus);
        return 1;
    }

    r = sd_bus_add_object_vtable(
        st.bus, &menu_slot, "/MenuBar", "com.canonical.dbusmenu", menu_vtable, &st
    );
    if (r < 0) {
        fprintf(stderr, "hyperled-tray: failed adding dbusmenu vtable: %s\n", strerror(-r));
        sd_bus_slot_unref(sni_slot);
        sd_bus_unref(st.bus);
        return 1;
    }

    snprintf(st.service_name, sizeof(st.service_name), "org.kde.StatusNotifierItem-%d-1", (int)getpid());
    r = sd_bus_request_name(st.bus, st.service_name, 0);
    if (r < 0) {
        fprintf(stderr, "hyperled-tray: failed requesting bus name %s: %s\n", st.service_name, strerror(-r));
        sd_bus_slot_unref(menu_slot);
        sd_bus_slot_unref(sni_slot);
        sd_bus_unref(st.bus);
        return 1;
    }

    sd_bus_match_signal(
        st.bus,
        &match_slot,
        "org.freedesktop.DBus",
        "/org/freedesktop/DBus",
        "org.freedesktop.DBus",
        "NameOwnerChanged",
        on_watcher_owner_changed,
        &st
    );

    if (!register_with_watcher(&st)) {
        fprintf(stderr, "hyperled-tray: failed registering with StatusNotifierWatcher\n");
    }

    time_t last_poll = time(NULL);
    int unowned_ticks = 0;

    while (g_running) {
        for (;;) {
            r = sd_bus_process(st.bus, NULL);
            if (r <= 0) {
                break;
            }
        }
        if (r < 0) {
            break;
        }

        int fd = sd_bus_get_fd(st.bus);
        int events = sd_bus_get_events(st.bus);
        uint64_t timeout_usec = 0;
        sd_bus_get_timeout(st.bus, &timeout_usec);
        int poll_ms = 2000;
        if (timeout_usec != UINT64_MAX && timeout_usec / 1000 < (uint64_t)poll_ms) {
            poll_ms = (int)(timeout_usec / 1000);
        }

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = (short)events;
        pfd.revents = 0;
        if (fd >= 0) {
            poll(&pfd, 1, poll_ms);
        } else {
            usleep(250000);
        }

        time_t now = time(NULL);
        if (now - last_poll >= 3) {
            last_poll = now;
            if (!watcher_has_owner(st.bus)) {
                unowned_ticks++;
                if (unowned_ticks >= 2) {
                    /* Desktop session ended (e.g. returned to SteamOS Gaming Mode). */
                    break;
                }
            } else {
                unowned_ticks = 0;
            }
            if (refresh_state_from_ipc(&st)) {
                emit_tray_updates(&st, true);
            }
        }
    }

    sd_bus_slot_unref(match_slot);
    sd_bus_slot_unref(menu_slot);
    sd_bus_slot_unref(sni_slot);
    sd_bus_release_name(st.bus, st.service_name);
    sd_bus_unref(st.bus);
    return 0;
}
