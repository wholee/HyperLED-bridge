/*
 * capture_kms.c - Silent DRM/KMS scanout framebuffer capture via PRIME DMA-BUF + EGL.
 */

#define _GNU_SOURCE
#include "bridge.h"

#include <stdio.h>
#include <strings.h>

#if HYPERLED_ENABLE_KMS

#include <dirent.h>
#if defined(__has_include) && __has_include(<drm_fourcc.h>)
#include <drm_fourcc.h>
#else
#include <drm/drm_fourcc.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#ifndef DRM_MODE_ROTATE_0
#define DRM_MODE_ROTATE_0   (1U << 0)
#define DRM_MODE_ROTATE_90  (1U << 1)
#define DRM_MODE_ROTATE_180 (1U << 2)
#define DRM_MODE_ROTATE_270 (1U << 3)
#endif
#ifndef DRM_MODE_REFLECT_X
#define DRM_MODE_REFLECT_X  (1U << 4)
#define DRM_MODE_REFLECT_Y  (1U << 5)
#endif

#define KMS_MAX_OUTPUTS 32

struct kms_output {
    char card_path[64];
    char connector_name[64];
    uint32_t connector_id;
    uint32_t crtc_id;
    int is_internal;
};

static const char *kms_connector_type_name(uint32_t type) {
    switch (type) {
    case DRM_MODE_CONNECTOR_VGA:         return "VGA";
    case DRM_MODE_CONNECTOR_DVII:        return "DVI-I";
    case DRM_MODE_CONNECTOR_DVID:        return "DVI-D";
    case DRM_MODE_CONNECTOR_DVIA:        return "DVI-A";
    case DRM_MODE_CONNECTOR_Composite:   return "Composite";
    case DRM_MODE_CONNECTOR_SVIDEO:      return "SVIDEO";
    case DRM_MODE_CONNECTOR_LVDS:        return "LVDS";
    case DRM_MODE_CONNECTOR_Component:   return "Component";
    case DRM_MODE_CONNECTOR_9PinDIN:     return "DIN";
    case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
    case DRM_MODE_CONNECTOR_HDMIA:       return "HDMI-A";
    case DRM_MODE_CONNECTOR_HDMIB:       return "HDMI-B";
    case DRM_MODE_CONNECTOR_TV:          return "TV";
    case DRM_MODE_CONNECTOR_eDP:         return "eDP";
    case DRM_MODE_CONNECTOR_VIRTUAL:     return "Virtual";
    case DRM_MODE_CONNECTOR_DSI:         return "DSI";
    default:                             return "Unknown";
    }
}

static int kms_is_internal_connector(uint32_t type) {
    return type == DRM_MODE_CONNECTOR_eDP ||
           type == DRM_MODE_CONNECTOR_LVDS ||
           type == DRM_MODE_CONNECTOR_DSI;
}

/*
 * Match DRM connector names (e.g. "HDMI-A-1", "DP-1", "eDP-1") against common
 * Xorg/RandR spellings ("HDMI-1", "HDMI1", "DisplayPort-1", "DP1", "eDP1") as
 * well as card-qualified "cardN:<connector>" strings.
 */
static int kms_output_matches_name(const struct kms_output *out, const char *query,
                                   int allow_zero_based_dp) {
    if (!out || !query || !*query)
        return 0;

    const char *conn_q = query;
    const char *colon = strchr(query, ':');
    if (colon) {
        const char *card_base = strrchr(out->card_path, '/');
        card_base = card_base ? card_base + 1 : out->card_path;
        size_t card_len = (size_t)(colon - query);
        if (strlen(card_base) != card_len || strncasecmp(card_base, query, card_len) != 0)
            return 0;
        conn_q = colon + 1;
    }

    if (strcasecmp(out->connector_name, conn_q) == 0)
        return 1;

    /* HDMI-A-<N> <-> HDMI-<N> or HDMI<N> */
    if (strncasecmp(out->connector_name, "HDMI-A-", 7) == 0) {
        const char *num = out->connector_name + 7;
        if (strncasecmp(conn_q, "HDMI-", 5) == 0 && strcmp(conn_q + 5, num) == 0)
            return 1;
        if (strncasecmp(conn_q, "HDMI", 4) == 0 && strcmp(conn_q + 4, num) == 0)
            return 1;
    }

    /* DP-<N> <-> DP<N> or DisplayPort-<N> (and 0-based Xorg DisplayPort-<N-1> fallback) */
    if (strncasecmp(out->connector_name, "DP-", 3) == 0) {
        const char *num_str = out->connector_name + 3;
        if (strncasecmp(conn_q, "DP", 2) == 0 && strcmp(conn_q + 2, num_str) == 0)
            return 1;
        if (strncasecmp(conn_q, "DisplayPort-", 12) == 0) {
            if (strcmp(conn_q + 12, num_str) == 0)
                return 1;
            if (allow_zero_based_dp) {
                char *end_drm = NULL, *end_q = NULL;
                long drm_idx = strtol(num_str, &end_drm, 10);
                long q_idx = strtol(conn_q + 12, &end_q, 10);
                if (end_drm && *end_drm == '\0' && end_q && *end_q == '\0' &&
                    q_idx >= 0 && drm_idx == q_idx + 1)
                    return 1;
            }
        }
    }

    /* eDP-<N> <-> eDP<N> */
    if (strncasecmp(out->connector_name, "eDP-", 4) == 0) {
        const char *num = out->connector_name + 4;
        if (strncasecmp(conn_q, "eDP", 3) == 0 && strcmp(conn_q + 3, num) == 0)
            return 1;
    }

    return 0;
}

/* --- DRM/KMS Capture (silent GPU zero-copy desktop capture, requires CAP_SYS_ADMIN) --- */

/*
 * Close GEM handles returned by drmModeGetFB2().
 * drmModeGetFB2() creates a new GEM handle reference for each plane, and
 * multi-plane framebuffers frequently share the same handle across planes;
 * deduplicate before issuing DRM_IOCTL_GEM_CLOSE to avoid double-closing.
 */
static void kms_close_fb2_handles(int fd, const drmModeFB2 *fb2) {
    if (fd < 0 || !fb2)
        return;
    for (int i = 0; i < 4; i++) {
        uint32_t h = fb2->handles[i];
        if (h == 0)
            continue;
        int dup = 0;
        for (int prev = 0; prev < i; prev++) {
            if (fb2->handles[prev] == h) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            struct drm_gem_close gc;
            memset(&gc, 0, sizeof(gc));
            gc.handle = h;
            (void)drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gc);
        }
    }
}

/*
 * Fallback for atomic KMS compositors where crtc->buffer_id is 0: walk all
 * universal planes attached to crtc_id and return the FB ID of the plane
 * whose "type" property is DRM_PLANE_TYPE_PRIMARY.
 */
static uint32_t kms_find_primary_plane_fb(int fd, uint32_t crtc_id) {
    drmModePlaneResPtr pres = drmModeGetPlaneResources(fd);
    if (!pres)
        return 0;

    uint32_t found_fb = 0;
    for (uint32_t i = 0; i < pres->count_planes && found_fb == 0; i++) {
        drmModePlanePtr pl = drmModeGetPlane(fd, pres->planes[i]);
        if (!pl)
            continue;
        if (pl->crtc_id == crtc_id && pl->fb_id != 0) {
            drmModeObjectPropertiesPtr props =
                drmModeObjectGetProperties(fd, pl->plane_id, DRM_MODE_OBJECT_PLANE);
            int is_primary = 0;
            if (props) {
                for (uint32_t p = 0; p < props->count_props; p++) {
                    drmModePropertyPtr prop = drmModeGetProperty(fd, props->props[p]);
                    if (prop) {
                        if (strcmp(prop->name, "type") == 0 &&
                            props->prop_values[p] == DRM_PLANE_TYPE_PRIMARY) {
                            is_primary = 1;
                        }
                        drmModeFreeProperty(prop);
                    }
                    if (is_primary)
                        break;
                }
                drmModeFreeObjectProperties(props);
            }
            if (is_primary)
                found_fb = pl->fb_id;
        }
        drmModeFreePlane(pl);
    }
    drmModeFreePlaneResources(pres);
    return found_fb;
}

static uint32_t kms_get_crtc_fb_id(int fd, uint32_t crtc_id) {
    drmModeCrtcPtr crtc = drmModeGetCrtc(fd, crtc_id);
    if (!crtc)
        return 0;
    uint32_t fb_id = crtc->mode_valid ? crtc->buffer_id : 0;
    int valid = crtc->mode_valid;
    drmModeFreeCrtc(crtc);
    if (fb_id == 0 && valid)
        fb_id = kms_find_primary_plane_fb(fd, crtc_id);
    return fb_id;
}

/*
 * Query a DRM connector's "panel orientation" enum property (e.g. Steam Deck's
 * internal 800x1280 portrait eDP panel mounted "Right Side Up") and return the
 * physical counter-clockwise mount rotation in degrees (0, 90, 180, or 270).
 */
static int kms_query_panel_rotation_ccw(int fd, uint32_t connector_id) {
    if (fd < 0 || connector_id == 0)
        return 0;
    drmModeObjectPropertiesPtr props =
        drmModeObjectGetProperties(fd, connector_id, DRM_MODE_OBJECT_CONNECTOR);
    if (!props)
        return 0;

    int panel_ccw = 0;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyPtr prop = drmModeGetProperty(fd, props->props[i]);
        if (!prop)
            continue;
        if (strcmp(prop->name, "panel orientation") == 0 &&
            (prop->flags & DRM_MODE_PROP_ENUM)) {
            uint64_t val = props->prop_values[i];
            for (int e = 0; e < prop->count_enums; e++) {
                if (prop->enums[e].value == val) {
                    if (strcasecmp(prop->enums[e].name, "Right Side Up") == 0)
                        panel_ccw = 90;
                    else if (strcasecmp(prop->enums[e].name, "Upside Down") == 0)
                        panel_ccw = 180;
                    else if (strcasecmp(prop->enums[e].name, "Left Side Up") == 0)
                        panel_ccw = 270;
                    break;
                }
            }
            drmModeFreeProperty(prop);
            break;
        }
        drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
    return panel_ccw;
}

/*
 * Read a DRM connector's HDR_OUTPUT_METADATA blob property (Linux UAPI
 * struct hdr_output_metadata -> hdmi_metadata_type1.eotf at byte offset 4).
 * CTA-861-G EOTF values: 2 = SMPTE ST 2084 (PQ), 3 = ARIB STD-B67 (HLG).
 */
static enum hdr_transfer kms_query_connector_hdr_eotf(int fd, uint32_t connector_id,
                                                      uint32_t *cached_prop_id) {
    if (fd < 0 || connector_id == 0)
        return HDR_TRANSFER_SDR;

    drmModeObjectPropertiesPtr props =
        drmModeObjectGetProperties(fd, connector_id, DRM_MODE_OBJECT_CONNECTOR);
    if (!props)
        return HDR_TRANSFER_SDR;

    uint32_t hdr_prop_id = cached_prop_id ? *cached_prop_id : 0;
    uint64_t blob_id = 0;

    for (uint32_t i = 0; i < props->count_props; i++) {
        if (hdr_prop_id != 0) {
            if (props->props[i] == hdr_prop_id) {
                blob_id = props->prop_values[i];
                break;
            }
        } else {
            drmModePropertyPtr prop = drmModeGetProperty(fd, props->props[i]);
            if (!prop)
                continue;
            if (strcmp(prop->name, "HDR_OUTPUT_METADATA") == 0) {
                hdr_prop_id = prop->prop_id;
                if (cached_prop_id)
                    *cached_prop_id = hdr_prop_id;
                blob_id = props->prop_values[i];
                drmModeFreeProperty(prop);
                break;
            }
            drmModeFreeProperty(prop);
        }
    }
    drmModeFreeObjectProperties(props);

    if (blob_id == 0)
        return HDR_TRANSFER_SDR;

    drmModePropertyBlobPtr blob = drmModeGetPropertyBlob(fd, (uint32_t)blob_id);
    if (!blob)
        return HDR_TRANSFER_SDR;

    enum hdr_transfer eotf_out = HDR_TRANSFER_SDR;
    if (blob->data && blob->length >= 5) {
        uint32_t meta_type = 0;
        memcpy(&meta_type, blob->data, sizeof(meta_type));
        const uint8_t *bytes = (const uint8_t *)blob->data;
        if (meta_type == 0) {
            if (bytes[4] == 2)
                eotf_out = HDR_TRANSFER_PQ;
            else if (bytes[4] == 3)
                eotf_out = HDR_TRANSFER_HLG;
        }
    }
    drmModeFreePropertyBlob(blob);
    return eotf_out;
}

/*
 * Lightweight unprivileged probe across connected DRM connectors to detect
 * whether any active output has HDR10 (PQ) or HLG signaling enabled. Used as a
 * fallback when a PipeWire producer (such as Gamescope) omits transferFunction.
 */
enum hdr_transfer kms_probe_any_hdr_transfer(void) {
    enum hdr_transfer detected = HDR_TRANSFER_SDR;
    for (int idx = 0; idx < 8 && detected == HDR_TRANSFER_SDR; idx++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/dri/card%d", idx);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        drmModeResPtr res = drmModeGetResources(fd);
        if (res) {
            for (int c = 0; c < res->count_connectors && detected == HDR_TRANSFER_SDR; c++) {
                drmModeConnectorPtr conn = drmModeGetConnectorCurrent(fd, res->connectors[c]);
                if (!conn)
                    continue;
                if (conn->connection == DRM_MODE_CONNECTED && conn->encoder_id != 0)
                    detected = kms_query_connector_hdr_eotf(fd, conn->connector_id, NULL);
                drmModeFreeConnector(conn);
            }
            drmModeFreeResources(res);
        }
        close(fd);
    }
    return detected;
}

static int kms_is_video_fourcc(uint32_t fourcc) {
    switch (fourcc) {
    case DRM_FORMAT_NV12:
    case DRM_FORMAT_NV21:
    case DRM_FORMAT_YUV420:
    case DRM_FORMAT_YVU420:
    case DRM_FORMAT_YUYV:
    case DRM_FORMAT_UYVY:
#ifdef DRM_FORMAT_P010
    case DRM_FORMAT_P010:
#endif
#ifdef DRM_FORMAT_P012
    case DRM_FORMAT_P012:
#endif
#ifdef DRM_FORMAT_P016
    case DRM_FORMAT_P016:
#endif
        return 1;
    default:
        return 0;
    }
}

/*
 * Locate the universal primary plane currently driving `k->crtc_id` plus any
 * overlay planes compatible with `k->crtc_id` (e.g. Kodi DRM Prime NV12/P010
 * video planes on LibreELEC) and cache their atomic property IDs.
 */
static void kms_cache_primary_plane_props(struct kms_ctx *k) {
    k->primary_plane_id = 0;
    k->overlay_plane_count = 0;
    k->prop_fb_id = 0;
    k->prop_crtc_id = 0;
    k->prop_crtc_w = 0;
    k->prop_crtc_h = 0;
    k->prop_src_x = 0;
    k->prop_src_y = 0;
    k->prop_src_w = 0;
    k->prop_src_h = 0;
    k->prop_rotation = 0;
    if (!k || k->fd < 0 || k->crtc_id == 0)
        return;

    int crtc_index = -1;
    drmModeResPtr res = drmModeGetResources(k->fd);
    if (res) {
        for (int c = 0; c < res->count_crtcs; c++) {
            if (res->crtcs[c] == k->crtc_id) {
                crtc_index = c;
                break;
            }
        }
        drmModeFreeResources(res);
    }

    drmModePlaneResPtr pres = drmModeGetPlaneResources(k->fd);
    if (!pres)
        return;

    for (uint32_t i = 0; i < pres->count_planes; i++) {
        drmModePlanePtr pl = drmModeGetPlane(k->fd, pres->planes[i]);
        if (!pl)
            continue;
        int can_use_crtc = (pl->crtc_id == k->crtc_id) ||
                           (crtc_index >= 0 && crtc_index < 32 &&
                            (pl->possible_crtcs & (1U << crtc_index)));
        if (can_use_crtc) {
            drmModeObjectPropertiesPtr props =
                drmModeObjectGetProperties(k->fd, pl->plane_id, DRM_MODE_OBJECT_PLANE);
            if (props) {
                uint64_t plane_type = 0xFFFFFFFFULL;
                uint32_t fb_prop = 0, crtc_prop = 0, cw_prop = 0, ch_prop = 0;
                uint32_t sx_prop = 0, sy_prop = 0, sw_prop = 0, sh_prop = 0, rot_prop = 0;
                for (uint32_t p = 0; p < props->count_props; p++) {
                    drmModePropertyPtr prop = drmModeGetProperty(k->fd, props->props[p]);
                    if (!prop)
                        continue;
                    if (strcmp(prop->name, "type") == 0) {
                        plane_type = props->prop_values[p];
                    } else if (strcmp(prop->name, "FB_ID") == 0) {
                        fb_prop = prop->prop_id;
                    } else if (strcmp(prop->name, "CRTC_ID") == 0) {
                        crtc_prop = prop->prop_id;
                    } else if (strcmp(prop->name, "CRTC_W") == 0) {
                        cw_prop = prop->prop_id;
                    } else if (strcmp(prop->name, "CRTC_H") == 0) {
                        ch_prop = prop->prop_id;
                    } else if (strcmp(prop->name, "SRC_X") == 0) {
                        sx_prop = prop->prop_id;
                    } else if (strcmp(prop->name, "SRC_Y") == 0) {
                        sy_prop = prop->prop_id;
                    } else if (strcmp(prop->name, "SRC_W") == 0) {
                        sw_prop = prop->prop_id;
                    } else if (strcmp(prop->name, "SRC_H") == 0) {
                        sh_prop = prop->prop_id;
                    } else if (strcmp(prop->name, "rotation") == 0) {
                        rot_prop = prop->prop_id;
                    }
                    drmModeFreeProperty(prop);
                }
                if (fb_prop && k->prop_fb_id == 0)
                    k->prop_fb_id = fb_prop;
                if (crtc_prop && k->prop_crtc_id == 0)
                    k->prop_crtc_id = crtc_prop;
                if (cw_prop && k->prop_crtc_w == 0)
                    k->prop_crtc_w = cw_prop;
                if (ch_prop && k->prop_crtc_h == 0)
                    k->prop_crtc_h = ch_prop;
                if (sx_prop && k->prop_src_x == 0)
                    k->prop_src_x = sx_prop;
                if (sy_prop && k->prop_src_y == 0)
                    k->prop_src_y = sy_prop;
                if (sw_prop && k->prop_src_w == 0)
                    k->prop_src_w = sw_prop;
                if (sh_prop && k->prop_src_h == 0)
                    k->prop_src_h = sh_prop;
                if (rot_prop && k->prop_rotation == 0)
                    k->prop_rotation = rot_prop;

                if (plane_type == DRM_PLANE_TYPE_PRIMARY && pl->crtc_id == k->crtc_id &&
                    k->primary_plane_id == 0) {
                    k->primary_plane_id = pl->plane_id;
                    if (fb_prop) k->prop_fb_id = fb_prop;
                    if (crtc_prop) k->prop_crtc_id = crtc_prop;
                    if (cw_prop) k->prop_crtc_w = cw_prop;
                    if (ch_prop) k->prop_crtc_h = ch_prop;
                    if (sx_prop) k->prop_src_x = sx_prop;
                    if (sy_prop) k->prop_src_y = sy_prop;
                    if (sw_prop) k->prop_src_w = sw_prop;
                    if (sh_prop) k->prop_src_h = sh_prop;
                    if (rot_prop) k->prop_rotation = rot_prop;
                } else if (plane_type == DRM_PLANE_TYPE_OVERLAY && k->overlay_plane_count < 8) {
                    k->overlay_plane_ids[k->overlay_plane_count++] = pl->plane_id;
                }
                drmModeFreeObjectProperties(props);
            }
        }
        drmModeFreePlane(pl);
    }
    drmModeFreePlaneResources(pres);
}

struct kms_scanout_geometry {
    uint32_t fb_id;
    double src_x;
    double src_y;
    double src_w;
    double src_h;
    int has_src_rect;
    int plane_rot_ccw;
    int reflect_x;
    int reflect_y;
};

/*
 * Inspect the active CRTC and its primary plane for the current framebuffer ID,
 * source viewport sub-rectangle (atomic 16.16 SRC_X/Y/W/H or legacy CRTC x/y/w/h),
 * and hardware plane rotation/reflection bitmask.
 */
static int kms_query_scanout_geometry(struct kms_ctx *k, struct kms_scanout_geometry *out) {
    memset(out, 0, sizeof(*out));
    if (!k || k->fd < 0 || k->crtc_id == 0)
        return -1;

    drmModeCrtcPtr crtc = drmModeGetCrtc(k->fd, k->crtc_id);
    if (!crtc)
        return -1;
    int mode_valid = crtc->mode_valid;
    if (mode_valid) {
        out->fb_id = crtc->buffer_id;
        if (crtc->width > 0 && crtc->height > 0) {
            out->src_x = (double)crtc->x;
            out->src_y = (double)crtc->y;
            out->src_w = (double)crtc->width;
            out->src_h = (double)crtc->height;
            out->has_src_rect = 1;
        }
    }
    drmModeFreeCrtc(crtc);
    if (!mode_valid)
        return -1;

    if (k->primary_plane_id == 0)
        kms_cache_primary_plane_props(k);

    /*
     * Prefer an active video DRM overlay plane (e.g. Kodi DRM Prime NV12/P010
     * playback on LibreELEC) when attached to our CRTC; otherwise capture the
     * primary GUI plane below.
     */
    for (int oi = 0; oi < k->overlay_plane_count; oi++) {
        drmModeObjectPropertiesPtr oprops =
            drmModeObjectGetProperties(k->fd, k->overlay_plane_ids[oi], DRM_MODE_OBJECT_PLANE);
        if (!oprops)
            continue;
        uint64_t o_crtc = 0, o_fb = 0, o_cw = 0, o_ch = 0;
        uint64_t sx_fp = 0, sy_fp = 0, sw_fp = 0, sh_fp = 0;
        uint64_t rot_mask = DRM_MODE_ROTATE_0;
        for (uint32_t i = 0; i < oprops->count_props; i++) {
            uint32_t pid = oprops->props[i];
            uint64_t val = oprops->prop_values[i];
            if (pid == k->prop_crtc_id && pid != 0)
                o_crtc = val;
            else if (pid == k->prop_fb_id && pid != 0)
                o_fb = val;
            else if (pid == k->prop_crtc_w && pid != 0)
                o_cw = val;
            else if (pid == k->prop_crtc_h && pid != 0)
                o_ch = val;
            else if (pid == k->prop_src_x && pid != 0)
                sx_fp = val;
            else if (pid == k->prop_src_y && pid != 0)
                sy_fp = val;
            else if (pid == k->prop_src_w && pid != 0)
                sw_fp = val;
            else if (pid == k->prop_src_h && pid != 0)
                sh_fp = val;
            else if (pid == k->prop_rotation && pid != 0)
                rot_mask = val;
        }
        drmModeFreeObjectProperties(oprops);

        if (o_crtc != k->crtc_id || o_fb == 0)
            continue;

        drmModeFB2Ptr fb2 = drmModeGetFB2(k->fd, (uint32_t)o_fb);
        if (!fb2)
            continue;
        int is_video = kms_is_video_fourcc(fb2->pixel_format);
        uint64_t crtc_area = (out->has_src_rect && out->src_w > 0 && out->src_h > 0)
                                 ? (uint64_t)(out->src_w * out->src_h)
                                 : 0;
        int is_large = (crtc_area > 0 && o_cw * o_ch >= crtc_area / 2);
        kms_close_fb2_handles(k->fd, fb2);
        drmModeFreeFB2(fb2);

        if (is_video || is_large) {
            out->fb_id = (uint32_t)o_fb;
            if (sw_fp >= 65536ULL && sh_fp >= 65536ULL) {
                out->src_x = (double)sx_fp / 65536.0;
                out->src_y = (double)sy_fp / 65536.0;
                out->src_w = (double)sw_fp / 65536.0;
                out->src_h = (double)sh_fp / 65536.0;
                out->has_src_rect = 1;
            }
            if (rot_mask & DRM_MODE_ROTATE_90)
                out->plane_rot_ccw = 90;
            else if (rot_mask & DRM_MODE_ROTATE_180)
                out->plane_rot_ccw = 180;
            else if (rot_mask & DRM_MODE_ROTATE_270)
                out->plane_rot_ccw = 270;
            out->reflect_x = (rot_mask & DRM_MODE_REFLECT_X) ? 1 : 0;
            out->reflect_y = (rot_mask & DRM_MODE_REFLECT_Y) ? 1 : 0;
            return 0;
        }
    }

    if (k->primary_plane_id != 0) {
        drmModeObjectPropertiesPtr props =
            drmModeObjectGetProperties(k->fd, k->primary_plane_id, DRM_MODE_OBJECT_PLANE);
        if (props) {
            uint64_t plane_crtc = k->crtc_id;
            uint64_t plane_fb = 0;
            uint64_t sx_fp = 0, sy_fp = 0, sw_fp = 0, sh_fp = 0;
            uint64_t rot_mask = DRM_MODE_ROTATE_0;
            for (uint32_t i = 0; i < props->count_props; i++) {
                uint32_t pid = props->props[i];
                uint64_t val = props->prop_values[i];
                if (pid == k->prop_crtc_id && pid != 0)
                    plane_crtc = val;
                else if (pid == k->prop_fb_id && pid != 0)
                    plane_fb = val;
                else if (pid == k->prop_src_x && pid != 0)
                    sx_fp = val;
                else if (pid == k->prop_src_y && pid != 0)
                    sy_fp = val;
                else if (pid == k->prop_src_w && pid != 0)
                    sw_fp = val;
                else if (pid == k->prop_src_h && pid != 0)
                    sh_fp = val;
                else if (pid == k->prop_rotation && pid != 0)
                    rot_mask = val;
            }
            drmModeFreeObjectProperties(props);

            if (plane_crtc != k->crtc_id) {
                /* Primary plane assignment changed; invalidate cache and re-probe once. */
                kms_cache_primary_plane_props(k);
            } else {
                if (plane_fb != 0)
                    out->fb_id = (uint32_t)plane_fb;
                if (sw_fp >= 65536ULL && sh_fp >= 65536ULL) {
                    out->src_x = (double)sx_fp / 65536.0;
                    out->src_y = (double)sy_fp / 65536.0;
                    out->src_w = (double)sw_fp / 65536.0;
                    out->src_h = (double)sh_fp / 65536.0;
                    out->has_src_rect = 1;
                }
                if (rot_mask & DRM_MODE_ROTATE_90)
                    out->plane_rot_ccw = 90;
                else if (rot_mask & DRM_MODE_ROTATE_180)
                    out->plane_rot_ccw = 180;
                else if (rot_mask & DRM_MODE_ROTATE_270)
                    out->plane_rot_ccw = 270;
                out->reflect_x = (rot_mask & DRM_MODE_REFLECT_X) ? 1 : 0;
                out->reflect_y = (rot_mask & DRM_MODE_REFLECT_Y) ? 1 : 0;
            }
        }
    }

    if (out->fb_id == 0)
        out->fb_id = kms_find_primary_plane_fb(k->fd, k->crtc_id);
    return out->fb_id != 0 ? 0 : -1;
}

/*
 * Verify that fb_id can actually be inspected and exported as a PRIME DMA-BUF
 * (which requires CAP_SYS_ADMIN or DRM master on Linux); fails cleanly when
 * running unprivileged so we fall through to X11 or Wayland Portal.
 */
static int kms_test_fb_export(int fd, uint32_t fb_id) {
    drmModeFB2Ptr fb2 = drmModeGetFB2(fd, fb_id);
    if (!fb2)
        return 0;

    int ok = 0;
    if (fb2->width > 0 && fb2->height > 0 && fb2->handles[0] != 0) {
        int dmabuf_fd = -1;
        if (drmPrimeHandleToFD(fd, fb2->handles[0], DRM_CLOEXEC, &dmabuf_fd) == 0 &&
            dmabuf_fd >= 0) {
            close(dmabuf_fd);
            ok = 1;
        }
    }
    kms_close_fb2_handles(fd, fb2);
    drmModeFreeFB2(fb2);
    return ok;
}

static uint32_t kms_find_active_crtc_on_fd(int fd) {
    drmModeResPtr res = drmModeGetResources(fd);
    if (!res)
        return 0;

    uint32_t chosen = 0;
    for (int i = 0; i < res->count_crtcs && chosen == 0; i++) {
        uint32_t cid = res->crtcs[i];
        uint32_t fb_id = kms_get_crtc_fb_id(fd, cid);
        if (fb_id != 0 && kms_test_fb_export(fd, fb_id))
            chosen = cid;
    }
    drmModeFreeResources(res);
    return chosen;
}

static int kms_enumerate_outputs(struct kms_output *out, int max_out) {
    int count = 0;
    for (int idx = 0; idx < 8 && count < max_out; idx++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/dri/card%d", idx);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;

        (void)drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    (void)drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1);
        drmModeResPtr res = drmModeGetResources(fd);
        if (!res) {
            close(fd);
            continue;
        }

        /* First match active CRTCs via connected DRM connectors for friendly names. */
        int found_on_card = 0;
        for (int c = 0; c < res->count_connectors && count < max_out; c++) {
            drmModeConnectorPtr conn = drmModeGetConnectorCurrent(fd, res->connectors[c]);
            if (!conn)
                continue;
            if (conn->connection == DRM_MODE_CONNECTED && conn->encoder_id != 0) {
                drmModeEncoderPtr enc = drmModeGetEncoder(fd, conn->encoder_id);
                if (enc && enc->crtc_id != 0) {
                    uint32_t cid = enc->crtc_id;
                    int dup = 0;
                    for (int prev = 0; prev < count; prev++) {
                        if (strcmp(out[prev].card_path, path) == 0 && out[prev].crtc_id == cid) {
                            dup = 1;
                            break;
                        }
                    }
                    if (!dup) {
                        uint32_t fb_id = kms_get_crtc_fb_id(fd, cid);
                        if (fb_id != 0 && kms_test_fb_export(fd, fb_id)) {
                            snprintf(out[count].card_path, sizeof(out[count].card_path), "%s", path);
                            snprintf(out[count].connector_name, sizeof(out[count].connector_name),
                                     "%s-%u", kms_connector_type_name(conn->connector_type),
                                     conn->connector_type_id);
                            out[count].connector_id = conn->connector_id;
                            out[count].crtc_id = cid;
                            out[count].is_internal = kms_is_internal_connector(conn->connector_type);
                            count++;
                            found_on_card = 1;
                        }
                    }
                }
                if (enc)
                    drmModeFreeEncoder(enc);
            }
            drmModeFreeConnector(conn);
        }

        /* Fallback if connector->encoder_id wasn't populated (e.g. virtual/atomic drivers). */
        if (!found_on_card && count < max_out) {
            uint32_t cid = kms_find_active_crtc_on_fd(fd);
            if (cid != 0) {
                snprintf(out[count].card_path, sizeof(out[count].card_path), "%s", path);
                snprintf(out[count].connector_name, sizeof(out[count].connector_name),
                         "card%d-crtc%u", idx, cid);
                out[count].connector_id = 0;
                out[count].crtc_id = cid;
                out[count].is_internal = 0;
                count++;
            }
        }

        drmModeFreeResources(res);
        close(fd);
    }
    return count;
}

static int kms_select_output_index(const struct kms_output *outputs, int n,
                                   const char *policy,
                                   const char *prev_card, uint32_t prev_crtc,
                                   const char *prev_name,
                                   int *exact_match_out) {
    if (exact_match_out)
        *exact_match_out = 1;
    if (n <= 0)
        return -1;
    if (!policy || !*policy)
        policy = "auto";

    if (strcasecmp(policy, "next") == 0) {
        int cur = -1;
        for (int i = 0; i < n; i++) {
            if (prev_crtc != 0 && prev_card && prev_card[0] &&
                strcmp(outputs[i].card_path, prev_card) == 0 &&
                outputs[i].crtc_id == prev_crtc) {
                cur = i;
                break;
            }
        }
        if (cur < 0 && prev_name && prev_name[0] &&
            strcasecmp(prev_name, "auto") != 0 &&
            strcasecmp(prev_name, "external") != 0 &&
            strcasecmp(prev_name, "internal") != 0) {
            for (int i = 0; i < n; i++) {
                if (kms_output_matches_name(&outputs[i], prev_name, 1)) {
                    cur = i;
                    break;
                }
            }
        }
        return (cur >= 0) ? ((cur + 1) % n) : 0;
    }

    if (strcasecmp(policy, "auto") == 0 || strcasecmp(policy, "external") == 0) {
        for (int i = 0; i < n; i++) {
            if (!outputs[i].is_internal)
                return i;
        }
        return 0;
    }

    if (strcasecmp(policy, "internal") == 0) {
        for (int i = 0; i < n; i++) {
            if (outputs[i].is_internal)
                return i;
        }
        return 0;
    }

    /* Pass 1: exact / 1-based RandR alias match; Pass 2: 0-based DisplayPort-N fallback. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < n; i++) {
            if (kms_output_matches_name(&outputs[i], policy, pass == 1))
                return i;
        }
    }

    if (exact_match_out)
        *exact_match_out = 0;
    for (int i = 0; i < n; i++) {
        if (!outputs[i].is_internal)
            return i;
    }
    return 0;
}

int kms_list_monitors(char *buf, size_t buf_sz) {
    if (!buf || buf_sz == 0)
        return 0;
    buf[0] = '\0';
    struct kms_output outputs[KMS_MAX_OUTPUTS];
    int n = kms_enumerate_outputs(outputs, KMS_MAX_OUTPUTS);
    size_t pos = 0;
    for (int i = 0; i < n; i++) {
        int written = snprintf(buf + pos, buf_sz - pos, "%s%s",
                               i > 0 ? "," : "", outputs[i].connector_name);
        if (written < 0 || (size_t)written >= buf_sz - pos)
            break;
        pos += (size_t)written;
    }
    return n;
}

int kms_resolve_monitor_policy(const struct kms_ctx *k, const char *cur_policy,
                               const char *req_policy, char *out, size_t out_sz) {
    if (!req_policy || !*req_policy || !out || out_sz == 0)
        return -1;
    if (strcasecmp(req_policy, "next") != 0) {
        snprintf(out, out_sz, "%s", req_policy);
        return 0;
    }
    struct kms_output outputs[KMS_MAX_OUTPUTS];
    int n = kms_enumerate_outputs(outputs, KMS_MAX_OUTPUTS);
    if (n <= 0)
        return -1;
    const char *prev_card = (k && k->fd >= 0) ? k->card_path : NULL;
    uint32_t prev_crtc = (k && k->fd >= 0) ? k->crtc_id : 0;
    const char *prev_name = (k && k->connector_name[0]) ? k->connector_name : cur_policy;
    int picked = kms_select_output_index(outputs, n, "next", prev_card, prev_crtc, prev_name, NULL);
    if (picked < 0)
        return -1;
    snprintf(out, out_sz, "%s", outputs[picked].connector_name);
    return 0;
}

void kms_close(struct kms_ctx *k) {
    if (!k)
        return;
    if (k->fd >= 0) {
        close(k->fd);
        k->fd = -1;
    }
    k->crtc_id = 0;
    k->connector_id = 0;
    k->primary_plane_id = 0;
    k->overlay_plane_count = 0;
    k->prop_fb_id = 0;
    k->prop_crtc_id = 0;
    k->prop_crtc_w = 0;
    k->prop_crtc_h = 0;
    k->prop_src_x = 0;
    k->prop_src_y = 0;
    k->prop_src_w = 0;
    k->prop_src_h = 0;
    k->prop_rotation = 0;
    k->prop_hdr_metadata = 0;
    k->panel_rotation_ccw = 0;
    k->hdr_eotf = HDR_TRANSFER_SDR;
    k->last_hdr_check_ns = 0;
    k->last_w = 0;
    k->last_h = 0;
    k->last_fourcc = 0;
    k->last_mod = 0;
    k->last_rot_ccw = -1;
    k->last_reflect = -1;
    k->last_crop_x = 0;
    k->last_crop_y = 0;
    k->last_crop_w = 0;
    k->last_crop_h = 0;
    k->consecutive_misses = 0;
    k->egl_reinit_tried = 0;
    k->card_path[0] = '\0';
    k->connector_name[0] = '\0';
}

/*
 * Probe /dev/dri/card0..7 for active PRIME-exportable CRTCs and select one
 * according to policy:
 *   - "auto" (or NULL/empty): prefer active external connector, fallback to internal/first
 *   - "external": prefer active external connector, fallback to first
 *   - "internal": prefer active internal connector (eDP/LVDS/DSI), fallback to first
 *   - "next": advance to the next active output after k->card_path / k->crtc_id
 *   - "<connector>" or "cardN:<connector>": match DRM or Xorg/RandR connector name
 */
int kms_open(struct kms_ctx *k, const char *policy) {
    char prev_card[64] = {0};
    char prev_name[64] = {0};
    uint32_t prev_crtc = 0;
    if (k && k->fd >= 0) {
        snprintf(prev_card, sizeof(prev_card), "%s", k->card_path);
        snprintf(prev_name, sizeof(prev_name), "%s", k->connector_name);
        prev_crtc = k->crtc_id;
    }
    kms_close(k);

    if (!policy || !*policy)
        policy = "auto";

    struct kms_output outputs[KMS_MAX_OUTPUTS];
    int n = kms_enumerate_outputs(outputs, KMS_MAX_OUTPUTS);
    if (n <= 0)
        return -1;

    int exact_match = 1;
    int picked = kms_select_output_index(outputs, n, policy, prev_card, prev_crtc,
                                         prev_name, &exact_match);
    if (picked < 0)
        return -1;
    if (!exact_match) {
        log_msg("KMS", "Monitor '%s' not found among %d active output(s); falling back to '%s'",
                policy, n, outputs[picked].connector_name);
    }

    int fd = open(outputs[picked].card_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    (void)drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    (void)drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1);

    k->fd = fd;
    k->crtc_id = outputs[picked].crtc_id;
    k->connector_id = outputs[picked].connector_id;
    k->panel_rotation_ccw = kms_query_panel_rotation_ccw(fd, k->connector_id);
    k->hdr_eotf = kms_query_connector_hdr_eotf(fd, k->connector_id, &k->prop_hdr_metadata);
    k->last_hdr_check_ns = now_monotonic_ns();
    kms_cache_primary_plane_props(k);
    snprintf(k->card_path, sizeof(k->card_path), "%s", outputs[picked].card_path);
    snprintf(k->connector_name, sizeof(k->connector_name), "%s", outputs[picked].connector_name);
    log_msg("KMS", "Opened DRM/KMS desktop capture on %s (crtc_id=%u, monitor=%s, panel_rot=%d, hdr=%s, policy=%s)",
            k->card_path, k->crtc_id, k->connector_name, k->panel_rotation_ccw,
            k->hdr_eotf == HDR_TRANSFER_PQ ? "PQ" : (k->hdr_eotf == HDR_TRANSFER_HLG ? "HLG" : "SDR"),
            policy);
    return 0;
}

int kms_probe_available(const struct bridge_ctx *ctx) {
    if (!ctx->egl.ready)
        return 0;
    struct kms_ctx probe = { .fd = -1 };
    if (kms_open(&probe, ctx->monitor_policy) == 0) {
        kms_close(&probe);
        return 1;
    }
    return 0;
}

void kms_update_timer_interval(struct bridge_ctx *ctx) {
#if HYPERLED_ENABLE_PIPEWIRE
    if (!ctx || !ctx->kms_timer || !ctx->loop)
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
    pw_loop_update_timer(pw_loop, ctx->kms_timer, &ts, &ts, false);
#else
    (void)ctx;
#endif
}

/*
 * Grab the current CRTC scanout framebuffer via drmModeGetFB2(), export each
 * plane's GEM handle to a DMA-BUF FD via drmPrimeHandleToFD(), import into
 * EGL with its FourCC and DRM modifier, downscale on the GPU into the FBO,
 * and pack RGB24 into ctx->packet + 88.
 */
static int kms_grab_frame_egl(struct bridge_ctx *ctx, uint64_t now) {
    struct kms_ctx *k = &ctx->kms;
    if (k->fd < 0 || !ctx->egl.ready)
        return -1;

    if (k->connector_id != 0 &&
        (k->last_hdr_check_ns == 0 || (now - k->last_hdr_check_ns) >= 1000000000ULL)) {
        k->last_hdr_check_ns = now;
        enum hdr_transfer eotf =
            kms_query_connector_hdr_eotf(k->fd, k->connector_id, &k->prop_hdr_metadata);
        if (eotf != k->hdr_eotf) {
            k->hdr_eotf = eotf;
            log_msg("KMS", "Connector %s HDR state changed -> %s",
                    k->connector_name[0] ? k->connector_name : "output",
                    eotf == HDR_TRANSFER_PQ ? "PQ" : (eotf == HDR_TRANSFER_HLG ? "HLG" : "SDR"));
        }
    }
    ctx->detected_hdr = k->hdr_eotf;

    struct kms_scanout_geometry geom;
    if (kms_query_scanout_geometry(k, &geom) < 0 || geom.fb_id == 0) {
        uint32_t new_crtc = kms_find_active_crtc_on_fd(k->fd);
        if (new_crtc != 0) {
            if (new_crtc != k->crtc_id) {
                log_msg("KMS", "Active CRTC changed: %u -> %u", k->crtc_id, new_crtc);
                k->crtc_id = new_crtc;
                kms_cache_primary_plane_props(k);
            }
            (void)kms_query_scanout_geometry(k, &geom);
        }
    }
    uint32_t fb_id = geom.fb_id;
    if (fb_id == 0)
        return -1;

    drmModeFB2Ptr fb2 = drmModeGetFB2(k->fd, fb_id);
    if (!fb2) {
        if (should_log_err(ctx, now))
            log_msg("KMS", "drmModeGetFB2(fb=%u) failed: %s", fb_id, strerror(errno));
        return -1;
    }

    if (fb2->width == 0 || fb2->height == 0 || fb2->width > 16384 || fb2->height > 16384 ||
        fb2->handles[0] == 0) {
        kms_close_fb2_handles(k->fd, fb2);
        drmModeFreeFB2(fb2);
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

    int plane_fds[4] = { -1, -1, -1, -1 };
    /*
     * Build the EGL_LINUX_DMA_BUF_EXT attribute list for up to 4 planes.
     * Each plane supplies FD, byte offset, row pitch (stride), and—when a
     * valid DRM modifier was negotiated—the 64-bit modifier split across
     * LO/HI 32-bit EGLint attributes (required by EGL_EXT_image_dma_buf_import_modifiers).
     */
    EGLint attrs[64];
    int n = 0;
    attrs[n++] = EGL_WIDTH;
    attrs[n++] = (EGLint)fb2->width;
    attrs[n++] = EGL_HEIGHT;
    attrs[n++] = (EGLint)fb2->height;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
    attrs[n++] = (EGLint)fb2->pixel_format;

    int has_mod = (fb2->flags & DRM_MODE_FB_MODIFIERS) &&
                  (fb2->modifier != DRM_FORMAT_MOD_INVALID);

    int valid_planes = 0;
    for (int i = 0; i < 4; i++) {
        if (fb2->handles[i] == 0)
            break;
        if (drmPrimeHandleToFD(k->fd, fb2->handles[i], DRM_CLOEXEC,
                               &plane_fds[i]) != 0 || plane_fds[i] < 0) {
            if (should_log_err(ctx, now)) {
                log_msg("KMS", "drmPrimeHandleToFD(plane=%d) failed: %s", i, strerror(errno));
            }
            valid_planes = 0;
            break;
        }
        attrs[n++] = fd_attrs[i];
        attrs[n++] = (EGLint)plane_fds[i];
        attrs[n++] = off_attrs[i];
        attrs[n++] = (EGLint)fb2->offsets[i];
        attrs[n++] = pitch_attrs[i];
        attrs[n++] = (EGLint)fb2->pitches[i];
        if (has_mod) {
            attrs[n++] = mod_lo_attrs[i];
            attrs[n++] = (EGLint)(fb2->modifier & 0xffffffffULL);
            attrs[n++] = mod_hi_attrs[i];
            attrs[n++] = (EGLint)(fb2->modifier >> 32);
        }
        valid_planes++;
    }
    attrs[n++] = EGL_NONE;

    int rc = -1;
    if (valid_planes > 0) {
        struct egl_quad_transform xf = {
            .crop_x = 0.0f,
            .crop_y = 0.0f,
            .crop_w = 1.0f,
            .crop_h = 1.0f,
            .rotation_ccw = (geom.plane_rot_ccw + k->panel_rotation_ccw) % 360,
            .reflect_x = geom.reflect_x,
            .reflect_y = geom.reflect_y,
        };
        uint32_t log_cx = 0, log_cy = 0, log_cw = fb2->width, log_ch = fb2->height;
        if (geom.has_src_rect && geom.src_w >= 1.0 && geom.src_h >= 1.0) {
            double sx = geom.src_x < 0.0 ? 0.0 : geom.src_x;
            double sy = geom.src_y < 0.0 ? 0.0 : geom.src_y;
            double ex = geom.src_x + geom.src_w;
            double ey = geom.src_y + geom.src_h;
            if (ex > (double)fb2->width)
                ex = (double)fb2->width;
            if (ey > (double)fb2->height)
                ey = (double)fb2->height;
            if (ex - sx >= 1.0 && ey - sy >= 1.0) {
                xf.crop_x = (float)(sx / (double)fb2->width);
                xf.crop_y = (float)(sy / (double)fb2->height);
                xf.crop_w = (float)((ex - sx) / (double)fb2->width);
                xf.crop_h = (float)((ey - sy) / (double)fb2->height);
                log_cx = (uint32_t)(sx + 0.5);
                log_cy = (uint32_t)(sy + 0.5);
                log_cw = (uint32_t)((ex - sx) + 0.5);
                log_ch = (uint32_t)((ey - sy) + 0.5);
            }
        }

        int reflect_bits = (xf.reflect_x ? 1 : 0) | (xf.reflect_y ? 2 : 0);
        if (fb2->width != k->last_w || fb2->height != k->last_h ||
            fb2->pixel_format != k->last_fourcc ||
            (has_mod ? fb2->modifier : 0ULL) != k->last_mod ||
            xf.rotation_ccw != k->last_rot_ccw ||
            reflect_bits != k->last_reflect ||
            log_cx != k->last_crop_x || log_cy != k->last_crop_y ||
            log_cw != k->last_crop_w || log_ch != k->last_crop_h) {
            k->last_w = fb2->width;
            k->last_h = fb2->height;
            k->last_fourcc = fb2->pixel_format;
            k->last_mod = has_mod ? fb2->modifier : 0ULL;
            k->last_rot_ccw = xf.rotation_ccw;
            k->last_reflect = reflect_bits;
            k->last_crop_x = log_cx;
            k->last_crop_y = log_cy;
            k->last_crop_w = log_cw;
            k->last_crop_h = log_ch;
            log_msg("KMS",
                    "Scanout FB: %ux%u crop=%ux%u+%u+%u rot=%d (plane=%d, panel=%d, reflect=%d,%d) fourcc=0x%x planes=%d mod=0x%" PRIx64,
                    fb2->width, fb2->height, log_cw, log_ch, log_cx, log_cy,
                    xf.rotation_ccw, geom.plane_rot_ccw, k->panel_rotation_ccw,
                    xf.reflect_x, xf.reflect_y,
                    fb2->pixel_format, valid_planes, k->last_mod);
        }

        EGLint egl_err = EGL_SUCCESS;
        int draw_rc = egl_import_draw_and_readback(ctx, attrs, &xf, &egl_err);
        if (draw_rc == -2 && !k->egl_reinit_tried && k->card_path[0] != '\0') {
            k->egl_reinit_tried = 1;
            log_msg("KMS",
                    "eglCreateImageKHR failed (err=0x%x) on %s; retrying EGL bound to %s for multi-GPU",
                    egl_err, k->card_path, k->card_path);
            destroy_egl(&ctx->egl);
            if (init_egl_for_drm_node(&ctx->egl, ctx->out_w, ctx->out_h, k->card_path) == 0) {
                draw_rc = egl_import_draw_and_readback(ctx, attrs, &xf, &egl_err);
            } else {
                destroy_egl(&ctx->egl);
                (void)init_egl(&ctx->egl, ctx->out_w, ctx->out_h);
            }
        }
        if (draw_rc == 0) {
            rc = 0;
        } else if (draw_rc == -1) {
            if (should_log_err(ctx, now))
                log_msg("KMS", "eglMakeCurrent failed (err=0x%x)", egl_err);
        } else if (should_log_err(ctx, now)) {
            log_msg("KMS", "eglCreateImageKHR failed (err=0x%x, %ux%u, fourcc=0x%x, planes=%d, mod=0x%" PRIx64 ")",
                    egl_err, fb2->width, fb2->height, fb2->pixel_format,
                    valid_planes, has_mod ? fb2->modifier : 0ULL);
        }
    }

    for (int i = 0; i < 4; i++) {
        if (plane_fds[i] >= 0)
            close(plane_fds[i]);
    }
    kms_close_fb2_handles(k->fd, fb2);
    drmModeFreeFB2(fb2);
    return rc;
}

/*
 * Execute a single DRM/KMS frame grab + FlatBuffers send iteration.
 * Returns 0 to continue capturing, or -1 if the device closed or hit 90
 * consecutive missed grabs (signaling the supervisory loop to re-probe).
 */
int kms_grab_and_send_tick(struct bridge_ctx *ctx) {
    if (!running || ctx->kms.fd < 0)
        return -1;
    if (ctx->paused)
        return 0;

    uint64_t now = now_monotonic_ns();
    ensure_flatbuf_connected(ctx, now);
    if (ctx->sock < 0)
        return 0;

    ctx->stat_rx++;
    if (kms_grab_frame_egl(ctx, now) < 0) {
        ctx->stat_fail++;
        ctx->kms.consecutive_misses++;
        if (ctx->kms.consecutive_misses >= 90) {
            log_msg("KMS", "No active KMS scanout framebuffer; re-probing capture sources...");
            return -1;
        }
        maybe_log_stats(ctx, now);
        return 0;
    }

    ctx->kms.consecutive_misses = 0;
    send_captured_frame(ctx, now);
    maybe_log_stats(ctx, now);
    return 0;
}

/*
 * Periodic PipeWire timer callback driving DRM/KMS capture at ctx->fps.
 */
void on_kms_frame_timer(void *data, uint64_t expirations) {
    (void)expirations;
    struct bridge_ctx *ctx = data;
    if (kms_grab_and_send_tick(ctx) < 0)
        bridge_request_loop_exit(ctx);
}

#else /* !HYPERLED_ENABLE_KMS */

void kms_close(struct kms_ctx *k) {
    if (k)
        k->fd = -1;
}

int kms_open(struct kms_ctx *k, const char *policy) {
    (void)k;
    (void)policy;
    return -1;
}

int kms_list_monitors(char *buf, size_t buf_sz) {
    if (buf && buf_sz > 0)
        buf[0] = '\0';
    return 0;
}

int kms_resolve_monitor_policy(const struct kms_ctx *k, const char *cur_policy,
                               const char *req_policy, char *out, size_t out_sz) {
    (void)k;
    (void)cur_policy;
    if (!req_policy || !*req_policy || !out || out_sz == 0)
        return -1;
    if (strcasecmp(req_policy, "next") != 0) {
        snprintf(out, out_sz, "%s", req_policy);
        return 0;
    }
    return -1;
}

enum hdr_transfer kms_probe_any_hdr_transfer(void) {
    return HDR_TRANSFER_SDR;
}

int kms_probe_available(const struct bridge_ctx *ctx) {
    (void)ctx;
    return 0;
}

void kms_update_timer_interval(struct bridge_ctx *ctx) {
    (void)ctx;
}

int kms_grab_and_send_tick(struct bridge_ctx *ctx) {
    (void)ctx;
    return -1;
}

void on_kms_frame_timer(void *data, uint64_t expirations) {
    (void)expirations;
    bridge_request_loop_exit((struct bridge_ctx *)data);
}

#endif /* HYPERLED_ENABLE_KMS */
