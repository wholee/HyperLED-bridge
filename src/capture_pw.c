/*
 * capture_pw.c - PipeWire registry/core listeners, SPA format negotiation, and stream capture.
 */

#define _GNU_SOURCE
#include "bridge.h"

#if HYPERLED_ENABLE_PIPEWIRE

#if defined(__has_include) && __has_include(<drm_fourcc.h>)
#include <drm_fourcc.h>
#else
#include <drm/drm_fourcc.h>
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <spa/param/buffers.h>

static const char *spa_data_type_str(uint32_t type) {
    switch (type) {
    case SPA_DATA_DmaBuf:
        return "DmaBuf";
    case SPA_DATA_MemFd:
        return "MemFd";
    case SPA_DATA_MemPtr:
        return "MemPtr";
    default:
        return "Other";
    }
}


/*
 * PipeWire registry listener: watches for the "gamescope" video node.
 * Also stays active during KMS and X11 desktop capture so returning to Game
 * Mode immediately interrupts the desktop loop and switches back to Gamescope.
 */
static void registry_global(void *data, uint32_t id, uint32_t perms,
                            const char *type, uint32_t ver, const struct spa_dict *props) {
    (void)perms;
    (void)ver;
    struct bridge_ctx *ctx = data;
    if (strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || !props)
        return;

    const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    const char *mclass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);

    if ((mclass && strstr(mclass, "Video")) || (name && strstr(name, "gamescope"))) {
        log_msg("PW", "Registry video node: id=%u name='%s' class='%s' desc='%s'",
                id, name ? name : "", mclass ? mclass : "", desc ? desc : "");
    } else if (ctx->verbose) {
        log_msg("PW", "Registry node: id=%u name='%s' class='%s'",
                id, name ? name : "", mclass ? mclass : "");
    }

    if (name && strcmp(name, "gamescope") == 0) {
        ctx->target_id = id;
        if ((ctx->waiting_for_node ||
             ctx->active_source == CAPTURE_KMS ||
             ctx->active_source == CAPTURE_X11) && ctx->loop)
            pw_main_loop_quit(ctx->loop);
    }
}

static void registry_global_remove(void *data, uint32_t id) {
    struct bridge_ctx *ctx = data;
    if (ctx->target_id != SPA_ID_INVALID && id == ctx->target_id) {
        log_msg("PW", "Target node id=%u removed from PipeWire registry; stopping stream...", id);
        ctx->target_id = SPA_ID_INVALID;
        if (ctx->loop && !ctx->draining_stream)
            pw_main_loop_quit(ctx->loop);
    }
}

const struct pw_registry_events registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = registry_global,
    .global_remove = registry_global_remove,
};

/*
 * PipeWire core sync completion callback:
 *   - During stream teardown (draining_stream), marks the post-deactivate sync
 *     complete so quiesce_and_disconnect_stream() can start its 120ms drain window.
 *   - After initial registry enumeration (sync_seq), either exits discovery if
 *     "gamescope" was found, or enters waiting_for_node and arms desktop_probe_timer
 *     (1.5s initial delay, 2s repeat) to fall back to Desktop Mode.
 */
static void core_done(void *data, uint32_t id, int seq) {
    struct bridge_ctx *ctx = data;
    if (id == PW_ID_CORE && ctx->draining_stream && seq == ctx->drain_sync_seq) {
        ctx->drain_sync_done = 1;
        return;
    }
    if (id == PW_ID_CORE && seq == ctx->sync_seq) {
        if (ctx->target_id != SPA_ID_INVALID) {
            pw_main_loop_quit(ctx->loop);
        } else if (!ctx->waiting_for_node) {
            ctx->waiting_for_node = 1;
            log_msg("PW", "Node 'gamescope' not in registry yet; waiting for Gamescope or Desktop Mode...");
            if (ctx->desktop_probe_timer && ctx->loop) {
                struct pw_loop *pw_loop = pw_main_loop_get_loop(ctx->loop);
                struct timespec first = { .tv_sec = 1, .tv_nsec = 500000000L };
                struct timespec repeat = { .tv_sec = 2, .tv_nsec = 0 };
                pw_loop_update_timer(pw_loop, ctx->desktop_probe_timer, &first, &repeat, false);
            }
        }
    }
}

static void core_error(void *data, uint32_t id, int seq, int res, const char *message) {
    (void)seq;
    struct bridge_ctx *ctx = data;
    log_msg("PW", "PipeWire core error id=%u res=%d (%s): %s",
            id, res, strerror(-res), message ? message : "");
    if (id == PW_ID_CORE || res == -EPIPE || res == -ECONNRESET) {
        ctx->core_error = 1;
        if (ctx->loop)
            pw_main_loop_quit(ctx->loop);
    }
}

const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = core_done,
    .error = core_error,
};

static void on_state_changed(void *data, enum pw_stream_state old,
                             enum pw_stream_state state, const char *error) {
    struct bridge_ctx *ctx = data;
    log_msg("PW", "Stream state: %s -> %s%s%s",
            pw_stream_state_as_string(old),
            pw_stream_state_as_string(state),
            error ? " error=" : "",
            error ? error : "");

    if (!ctx->draining_stream &&
        (!running || state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED)) {
        if (ctx->loop)
            pw_main_loop_quit(ctx->loop);
    }
}

/*
 * Compute ctx->min_interval_ns from ctx->fps, clamping to the negotiated
 * PipeWire stream framerate when ctx->fps exceeds what the producer delivers.
 */
void update_effective_min_interval(struct bridge_ctx *ctx, int log_clamp) {
    uint64_t interval_ns = ctx->fps > 0 ? (1000000000ULL / (uint64_t)ctx->fps) : 0;
    if (ctx->has_format &&
        ctx->fps > 0 &&
        ctx->format.framerate.num > 0 &&
        ctx->format.framerate.denom > 0 &&
        (uint64_t)ctx->fps * (uint64_t)ctx->format.framerate.denom > (uint64_t)ctx->format.framerate.num) {
        int pw_fps = (int)(ctx->format.framerate.num / ctx->format.framerate.denom);
        if (pw_fps < 1)
            pw_fps = 1;
        if (log_clamp) {
            log_msg("PW", "Configured fps (%d) exceeds negotiated PipeWire framerate (%u/%u); clamping effective fps to %d",
                    ctx->fps, ctx->format.framerate.num, ctx->format.framerate.denom, pw_fps);
        }
        interval_ns = (1000000000ULL * (uint64_t)ctx->format.framerate.denom) / (uint64_t)ctx->format.framerate.num;
    }
    ctx->min_interval_ns = interval_ns;
    ctx->next_frame_ns = 0;
}

static int extract_pod_id(const struct spa_pod *pod, uint32_t *out) {
    if (!pod)
        return -1;
    if (pod->type == SPA_TYPE_Id)
        return spa_pod_get_id(pod, out);
    if (pod->type == SPA_TYPE_Choice) {
        uint32_t n_vals = 0, choice_type = 0;
        const struct spa_pod *child = spa_pod_get_values(pod, &n_vals, &choice_type);
        if (child && child->type == SPA_TYPE_Id && n_vals > 0 && child->size >= sizeof(uint32_t)) {
            const uint32_t *vals = (const uint32_t *)SPA_POD_BODY(child);
            *out = vals[0];
            return 0;
        }
    }
    return -1;
}

static int extract_pod_rect(const struct spa_pod *pod, struct spa_rectangle *out) {
    if (!pod)
        return -1;
    if (pod->type == SPA_TYPE_Rectangle)
        return spa_pod_get_rectangle(pod, out);
    if (pod->type == SPA_TYPE_Choice) {
        uint32_t n_vals = 0, choice_type = 0;
        const struct spa_pod *child = spa_pod_get_values(pod, &n_vals, &choice_type);
        if (child && child->type == SPA_TYPE_Rectangle && n_vals > 0 &&
            child->size >= sizeof(struct spa_rectangle)) {
            const struct spa_rectangle *vals = (const struct spa_rectangle *)SPA_POD_BODY(child);
            for (uint32_t i = 0; i < n_vals; i++) {
                if (vals[i].width > 0 && vals[i].height > 0) {
                    *out = vals[i];
                    return 0;
                }
            }
        }
    }
    return -1;
}

static int extract_pod_frac(const struct spa_pod *pod, struct spa_fraction *out) {
    if (!pod)
        return -1;
    if (pod->type == SPA_TYPE_Fraction) {
        struct spa_fraction f = {0, 0};
        if (spa_pod_get_fraction(pod, &f) == 0 && f.denom > 0) {
            *out = f;
            return 0;
        }
        return -1;
    }
    if (pod->type == SPA_TYPE_Choice) {
        uint32_t n_vals = 0, choice_type = 0;
        const struct spa_pod *child = spa_pod_get_values(pod, &n_vals, &choice_type);
        if (child && child->type == SPA_TYPE_Fraction && n_vals > 0 &&
            child->size >= sizeof(struct spa_fraction)) {
            const struct spa_fraction *vals = (const struct spa_fraction *)SPA_POD_BODY(child);
            for (uint32_t i = 0; i < n_vals; i++) {
                if (vals[i].denom > 0) {
                    *out = vals[i];
                    return 0;
                }
            }
        }
    }
    return -1;
}

static int parse_video_base(const struct spa_pod *param, struct spa_video_info_raw *info) {
    struct spa_video_info_raw parsed;
    memset(&parsed, 0, sizeof(parsed));

    const struct spa_pod_prop *p_fmt = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_format);
    const struct spa_pod_prop *p_size = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_size);
    const struct spa_pod_prop *p_fps = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_framerate);
    const struct spa_pod_prop *p_mod = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier);
    const struct spa_pod_prop *p_tf = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_transferFunction);
    const struct spa_pod_prop *p_cp = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_colorPrimaries);

    if (p_fmt) {
        uint32_t id_val = 0;
        if (extract_pod_id(&p_fmt->value, &id_val) == 0)
            parsed.format = (enum spa_video_format)id_val;
    }
    if (p_size)
        (void)extract_pod_rect(&p_size->value, &parsed.size);
    if (p_tf) {
        uint32_t id_val = 0;
        if (extract_pod_id(&p_tf->value, &id_val) == 0)
            parsed.transfer_function = (enum spa_video_transfer_function)id_val;
    }
    if (p_cp) {
        uint32_t id_val = 0;
        if (extract_pod_id(&p_cp->value, &id_val) == 0)
            parsed.color_primaries = (enum spa_video_color_primaries)id_val;
    }
    if (!p_fps || extract_pod_frac(&p_fps->value, &parsed.framerate) < 0 || parsed.framerate.denom == 0) {
        parsed.framerate.num = 0;
        parsed.framerate.denom = 1;
    }
    if (p_mod && p_mod->value.type == SPA_TYPE_Long) {
        int64_t mod = 0;
        if (spa_pod_get_long(&p_mod->value, &mod) == 0) {
            parsed.flags |= SPA_VIDEO_FLAG_MODIFIER;
            parsed.modifier = (uint64_t)mod;
        }
    }

    if (parsed.format == 0 || parsed.size.width == 0 || parsed.size.height == 0 ||
        parsed.size.width > 16384 || parsed.size.height > 16384) {
        return -1;
    }

    *info = parsed;
    return 0;
}

/*
 * Query EGL for supported DMA-BUF modifiers for `fourcc`, placing
 * DRM_FORMAT_MOD_LINEAR first (most broadly compatible across Gamescope/Mesa)
 * followed by deduplicated tiled/compressed modifiers.
 */
static int gather_egl_modifiers(const struct egl_ctx *e, uint32_t fourcc,
                                int64_t *out_mods, size_t max_mods) {
    if (!e || !e->ready || max_mods == 0)
        return 0;

    size_t count = 0;
#ifdef EGL_EXT_image_dma_buf_import_modifiers
    if (e->query_dmabuf_modifiers && fourcc != DRM_FORMAT_INVALID) {
        EGLint total = 0;
        if (e->query_dmabuf_modifiers(e->dpy, (EGLint)fourcc, 0, NULL, NULL, &total) && total > 0) {
            if (total > 128)
                total = 128;
            EGLuint64KHR mods[128];
            EGLBoolean ext_only[128];
            EGLint got = 0;
            if (e->query_dmabuf_modifiers(e->dpy, (EGLint)fourcc, total, mods, ext_only, &got) &&
                got > 0) {
                for (EGLint i = 0; i < got; i++) {
                    if ((uint64_t)mods[i] == DRM_FORMAT_MOD_LINEAR) {
                        out_mods[count++] = (int64_t)DRM_FORMAT_MOD_LINEAR;
                        break;
                    }
                }
                for (EGLint i = 0; i < got && count < max_mods; i++) {
                    int64_t m = (int64_t)mods[i];
                    if (m == (int64_t)DRM_FORMAT_MOD_LINEAR)
                        continue;
                    int dup = 0;
                    for (size_t j = 0; j < count; j++) {
                        if (out_mods[j] == m) {
                            dup = 1;
                            break;
                        }
                    }
                    if (!dup)
                        out_mods[count++] = m;
                }
            }
        }
    }
#else
    (void)fourcc;
    (void)out_mods;
#endif
    return (int)count;
}

static int append_egl_modifiers_for_fourcc(const struct egl_ctx *e, uint32_t fourcc,
                                           int64_t *out_mods, size_t count, size_t max_mods) {
    if (!e || !e->ready || count >= max_mods)
        return (int)count;
    int64_t tmp[64];
    int n = gather_egl_modifiers(e, fourcc, tmp, 64);
    for (int i = 0; i < n && count < max_mods; i++) {
        int dup = 0;
        for (size_t j = 0; j < count; j++) {
            if (out_mods[j] == tmp[i]) {
                dup = 1;
                break;
            }
        }
        if (!dup)
            out_mods[count++] = tmp[i];
    }
    return (int)count;
}

/*
 * Build an SPA_PARAM_EnumFormat pod advertising supported 8-bit, 10-bit, and
 * (for DMA-BUF) FP16 raw video formats, resolution/framerate ranges, optional
 * DRM modifiers, and Gamescope's custom focus_appid property when > 0.
 */
static const struct spa_pod *build_format_pod(struct spa_pod_builder *b, int fps,
                                              int with_modifier, uint64_t focus_appid,
                                              const struct egl_ctx *egl) {
    uint32_t target_fps = fps > 0 ? (uint32_t)fps : 60U;
    struct spa_pod_frame f;
    struct spa_pod_frame fmt_cf;
    spa_pod_builder_push_object(b, &f, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(
        b,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        0);

    spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_format, 0);
    spa_pod_builder_push_choice(b, &fmt_cf, SPA_CHOICE_Enum, 0);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_BGRx); /* preferred default */
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_BGRx);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_BGRA);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_RGBx);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_RGBA);
#if HYPERLED_PW_HAS_10BIT
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_xBGR_210LE);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_ABGR_210LE);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_xRGB_210LE);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_ARGB_210LE);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_BGRx_102LE);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_BGRA_102LE);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_RGBx_102LE);
    spa_pod_builder_id(b, SPA_VIDEO_FORMAT_RGBA_102LE);
#endif
#if HYPERLED_PW_HAS_F16 && defined(DRM_FORMAT_ABGR16161616F)
    if (with_modifier)
        spa_pod_builder_id(b, SPA_VIDEO_FORMAT_RGBA_F16);
#endif
    spa_pod_builder_pop(b, &fmt_cf);

    spa_pod_builder_add(
        b,
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(
            &SPA_RECTANGLE(1280, 800),
            &SPA_RECTANGLE(1, 1),
            &SPA_RECTANGLE(8192, 8192)),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(
            &SPA_FRACTION(target_fps, 1),
            &SPA_FRACTION(0, 1),
            &SPA_FRACTION(240, 1)),
        0);

    if (with_modifier) {
        int64_t mods[64];
        int n_mods = gather_egl_modifiers(egl, DRM_FORMAT_XRGB8888, mods, 64);
#ifdef DRM_FORMAT_XBGR2101010
        n_mods = append_egl_modifiers_for_fourcc(egl, DRM_FORMAT_XBGR2101010, mods, (size_t)n_mods, 64);
#endif
#ifdef DRM_FORMAT_XRGB2101010
        n_mods = append_egl_modifiers_for_fourcc(egl, DRM_FORMAT_XRGB2101010, mods, (size_t)n_mods, 64);
#endif
        if (n_mods > 0) {
            struct spa_pod_frame cf;
            spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
            spa_pod_builder_push_choice(b, &cf, SPA_CHOICE_Enum, 0);
            spa_pod_builder_long(b, mods[0]);
            for (int i = 0; i < n_mods; i++)
                spa_pod_builder_long(b, mods[i]);
            spa_pod_builder_pop(b, &cf);
        } else {
            spa_pod_builder_prop(
                b, SPA_FORMAT_VIDEO_modifier,
                SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
            spa_pod_builder_long(b, (int64_t)DRM_FORMAT_MOD_INVALID);
        }
    }

    if (focus_appid > 0) {
        spa_pod_builder_prop(
            b, SPA_FORMAT_VIDEO_gamescope_focus_appid,
            SPA_POD_PROP_FLAG_MANDATORY);
        spa_pod_builder_long(b, (int64_t)focus_appid);
    }

    return spa_pod_builder_pop(b, &f);
}

static const struct spa_pod *build_fixated_format_pod(struct spa_pod_builder *b,
                                                      const struct spa_video_info_raw *fmt,
                                                      int64_t modifier,
                                                      uint64_t focus_appid) {
    struct spa_fraction fr = fmt->framerate;
    if (fr.denom == 0) {
        fr.num = 0;
        fr.denom = 1;
    }

    struct spa_pod_frame f;
    spa_pod_builder_push_object(b, &f, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(
        b,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_Id(fmt->format),
        SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&fmt->size),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&fr),
        0);
    spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
    spa_pod_builder_long(b, modifier);
    if (fmt->transfer_function != 0) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_transferFunction, 0);
        spa_pod_builder_id(b, (uint32_t)fmt->transfer_function);
    }
    if (fmt->color_primaries != 0) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_colorPrimaries, 0);
        spa_pod_builder_id(b, (uint32_t)fmt->color_primaries);
    }

    if (focus_appid > 0) {
        spa_pod_builder_prop(
            b, SPA_FORMAT_VIDEO_gamescope_focus_appid,
            SPA_POD_PROP_FLAG_MANDATORY);
        spa_pod_builder_long(b, (int64_t)focus_appid);
    }

    return spa_pod_builder_pop(b, &f);
}

/*
 * Handle PipeWire format negotiation (SPA_PARAM_Format).
 *
 * Implements PipeWire's two-phase DRM modifier fixation protocol:
 *   Phase 1: If the producer offers a SPA_TYPE_Choice list of modifiers, pick
 *            DRM_FORMAT_MOD_LINEAR if supported by EGL (else the first
 *            EGL-supported modifier), set ctx->fixating_mod = 1, and push a
 *            fixated EnumFormat pod via pw_stream_update_params().
 *   Loop guard: If we receive an unfixated choice again while fixating_mod is
 *            already 1, fall back to non-modifier buffers (MemFd/MemPtr or
 *            implicit-modifier DMA-BUF) to avoid an infinite negotiation loop.
 *   Phase 2: Once a concrete format is delivered, parse it (falling back to
 *            parse_video_base() if strict spa_format_video_raw_parse() rejects
 *            vendor properties) and update frame pacing.
 */
static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param) {
    struct bridge_ctx *ctx = data;
    if (id != SPA_PARAM_Format)
        return;
    if (!param) {
        ctx->has_format = 0;
        ctx->fixating_mod = 0;
        ctx->pw_has_explicit_transfer = 0;
        ctx->detected_hdr = HDR_TRANSFER_SDR;
        memset(&ctx->format, 0, sizeof(ctx->format));
        update_effective_min_interval(ctx, 0);
        return;
    }

    uint32_t media_type, media_subtype;
    if (spa_format_parse(param, &media_type, &media_subtype) < 0) {
        log_msg("PW", "spa_format_parse failed");
        return;
    }
    if (media_type != SPA_MEDIA_TYPE_video || media_subtype != SPA_MEDIA_SUBTYPE_raw) {
        log_msg("PW", "Unexpected media type=%u subtype=%u", media_type, media_subtype);
        return;
    }

    uint64_t negotiated_appid = ctx->focus_appid;
    const struct spa_pod_prop *appid_prop =
        spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_gamescope_focus_appid);
    if (appid_prop && appid_prop->value.type == SPA_TYPE_Long) {
        int64_t val = 0;
        if (spa_pod_get_long(&appid_prop->value, &val) == 0 && val >= 0)
            negotiated_appid = (uint64_t)val;
    }

    uint32_t data_types = (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr);
    if (ctx->egl.ready)
        data_types |= (1 << SPA_DATA_DmaBuf);

    const struct spa_pod_prop *mod_prop = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier);
    if (mod_prop && mod_prop->value.type == SPA_TYPE_Choice) {
        struct spa_video_info_raw parsed;
        if (parse_video_base(param, &parsed) < 0) {
            log_msg("PW", "parse_video_base failed on unfixated modifier format");
            return;
        }

        uint32_t fourcc = spa_format_to_drm_fourcc(parsed.format);
        uint32_t n_vals = 0, choice_type = 0;
        const struct spa_pod *child = spa_pod_get_values(&mod_prop->value, &n_vals, &choice_type);
        int64_t chosen_mod = DRM_FORMAT_MOD_LINEAR;
        int has_choice_mod = 0;
        if (child && child->type == SPA_TYPE_Long && n_vals > 0 && child->size >= sizeof(int64_t)) {
            const int64_t *mods = (const int64_t *)SPA_POD_BODY(child);
            uint32_t start = n_vals > 1 ? 1 : 0;
            int found_supported = 0;
            chosen_mod = mods[start];
            has_choice_mod = 1;

            for (uint32_t i = start; i < n_vals; i++) {
                if (mods[i] == (int64_t)DRM_FORMAT_MOD_LINEAR &&
                    egl_supports_dmabuf_modifier(&ctx->egl, fourcc, (uint64_t)mods[i])) {
                    chosen_mod = DRM_FORMAT_MOD_LINEAR;
                    found_supported = 1;
                    break;
                }
            }

            if (!found_supported) {
                for (uint32_t i = start; i < n_vals; i++) {
                    if (egl_supports_dmabuf_modifier(&ctx->egl, fourcc, (uint64_t)mods[i])) {
                        chosen_mod = mods[i];
                        break;
                    }
                }
            }
        }

        ctx->has_format = 0;
        ctx->logged_first_buf = 0;

        uint8_t buf[4096];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
        const struct spa_pod *params[4];
        uint32_t n_params = 0;

        uint64_t active_appid =
            (ctx->active_source == CAPTURE_GAMESCOPE) ? ctx->focus_appid : 0;

        if (has_choice_mod && !ctx->fixating_mod) {
            ctx->fixating_mod = 1;
            log_msg("PW", "Fixating modifier=0x%" PRIx64 " (from %u choices) for %s %ux%u @ %u/%u fps, focus_appid=%" PRIu64 " (%s)",
                    (uint64_t)chosen_mod, n_vals,
                    spa_video_fmt_str(parsed.format),
                    parsed.size.width, parsed.size.height,
                    parsed.framerate.num, parsed.framerate.denom,
                    negotiated_appid, negotiated_appid == 0 ? "composite" : "game-only");

            const struct spa_pod *fixated =
                build_fixated_format_pod(&b, &parsed, chosen_mod, active_appid);
            if (fixated)
                params[n_params++] = fixated;
            if (ctx->egl.ready) {
                const struct spa_pod *mod_range =
                    build_format_pod(&b, ctx->fps, 1, active_appid, &ctx->egl);
                if (mod_range)
                    params[n_params++] = mod_range;
            }
        } else {
            ctx->fixating_mod = 0;
            log_msg("PW", "Modifier fixation fallback to non-modifier buffers for %s %ux%u @ %u/%u fps",
                    spa_video_fmt_str(parsed.format),
                    parsed.size.width, parsed.size.height,
                    parsed.framerate.num, parsed.framerate.denom);
        }

        const struct spa_pod *nomod_range =
            build_format_pod(&b, ctx->fps, 0, active_appid, &ctx->egl);
        if (nomod_range)
            params[n_params++] = nomod_range;
        const struct spa_pod *buf_pod = spa_pod_builder_add_object(
            &b,
            SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_dataType, SPA_POD_Int(data_types));
        if (buf_pod)
            params[n_params++] = buf_pod;

        if (n_params > 0)
            pw_stream_update_params(ctx->stream, params, n_params);
        return;
    }

    ctx->fixating_mod = 0;

    struct spa_video_info_raw parsed;
    memset(&parsed, 0, sizeof(parsed));
    int parse_res = spa_format_video_raw_parse(param, &parsed);
    if (parse_res < 0 || parsed.format == 0 ||
        parsed.size.width == 0 || parsed.size.height == 0 ||
        parsed.size.width > 16384 || parsed.size.height > 16384) {
        log_msg("PW", "spa_format_video_raw_parse returned %d; using base video parser", parse_res);
        if (parse_video_base(param, &parsed) < 0) {
            log_msg("PW", "Failed to parse negotiated video format");
            return;
        }
    }
    if (parsed.framerate.denom == 0) {
        parsed.framerate.num = 0;
        parsed.framerate.denom = 1;
    }

    ctx->format = parsed;
    ctx->has_format = 1;
    ctx->logged_first_buf = 0;

    enum hdr_transfer new_hdr = HDR_TRANSFER_SDR;
    ctx->pw_has_explicit_transfer = 0;
    if ((int)ctx->format.transfer_function == HYPERLED_SPA_TRANSFER_SMPTE2084) {
        new_hdr = HDR_TRANSFER_PQ;
        ctx->pw_has_explicit_transfer = 1;
    } else if ((int)ctx->format.transfer_function == HYPERLED_SPA_TRANSFER_ARIB_STD_B67) {
        new_hdr = HDR_TRANSFER_HLG;
        ctx->pw_has_explicit_transfer = 1;
    }
    if (!ctx->pw_has_explicit_transfer) {
        if (ctx->format.transfer_function != 0) {
            ctx->pw_has_explicit_transfer = 1;
            new_hdr = HDR_TRANSFER_SDR;
        } else {
            /* Producer omitted colorTransfer; probe Gamescope per-app HDR feedback
             * (or DRM HDR_OUTPUT_METADATA in Desktop Mode). */
            new_hdr = pipewire_probe_fallback_hdr_transfer(ctx);
        }
    }
    ctx->detected_hdr = new_hdr;

    update_effective_min_interval(ctx, 1);

    const char *hdr_label = (new_hdr == HDR_TRANSFER_PQ)  ? "PQ" :
                            (new_hdr == HDR_TRANSFER_HLG) ? "HLG" : "SDR";
    log_msg("PW", "Format negotiated: %s (%u) %ux%u @ %u/%u fps, hdr=%s (tf=%u, cp=%u, mode=%s), modifier=0x%" PRIx64 " (flags=0x%x), focus_appid=%" PRIu64 " (%s), buf_mask=0x%x",
            spa_video_fmt_str(ctx->format.format), ctx->format.format,
            ctx->format.size.width, ctx->format.size.height,
            ctx->format.framerate.num, ctx->format.framerate.denom,
            hdr_label, ctx->format.transfer_function, ctx->format.color_primaries,
            hdr_mode_str(ctx->hdr_mode),
            (uint64_t)ctx->format.modifier, ctx->format.flags,
            negotiated_appid, negotiated_appid == 0 ? "composite" : "game-only",
            data_types);
}

/*
 * PipeWire stream process callback invoked whenever a new video buffer arrives.
 *
 * Frame pacing:
 *   Uses an accumulative deadline (next_frame_ns += min_interval_ns) with a
 *   1 ms early-arrival tolerance so jittery compositor vblanks are not dropped,
 *   and resets the deadline if delivery falls more than one full interval behind.
 *
 * Buffer path:
 *   - SPA_DATA_DmaBuf -> zero-copy GPU import & downscale via process_dmabuf()
 *   - MemFd / MemPtr  -> bounds-checked CPU nearest-neighbor downscale
 */
static void on_process(void *data) {
    struct bridge_ctx *ctx = data;
    struct pw_buffer *b = pw_stream_dequeue_buffer(ctx->stream);
    if (!b)
        return;

    if (!running || ctx->draining_stream) {
        pw_stream_queue_buffer(ctx->stream, b);
        if (!ctx->draining_stream)
            pw_main_loop_quit(ctx->loop);
        return;
    }

    if (ctx->paused) {
        pw_stream_queue_buffer(ctx->stream, b);
        return;
    }

    uint64_t now = now_monotonic_ns();
    ensure_flatbuf_connected(ctx, now);
    if (ctx->sock < 0) {
        pw_stream_queue_buffer(ctx->stream, b);
        return;
    }

    ctx->stat_rx++;

    if (ctx->min_interval_ns > 0) {
        if (ctx->next_frame_ns != 0 && (now + 1000000ULL) < ctx->next_frame_ns) {
            ctx->stat_skipped++;
            maybe_log_stats(ctx, now);
            pw_stream_queue_buffer(ctx->stream, b);
            return;
        }
        if (ctx->next_frame_ns == 0 || now > ctx->next_frame_ns + ctx->min_interval_ns)
            ctx->next_frame_ns = now + ctx->min_interval_ns;
        else
            ctx->next_frame_ns += ctx->min_interval_ns;
    }

    if (!b->buffer || b->buffer->n_datas == 0 || !b->buffer->datas) {
        if (should_log_err(ctx, now)) {
            log_msg("FRAME", "Received empty buffer (buffer=%p, n_datas=%u)",
                    (void *)b->buffer, b->buffer ? b->buffer->n_datas : 0);
        }
        ctx->stat_fail++;
        maybe_log_stats(ctx, now);
        pw_stream_queue_buffer(ctx->stream, b);
        return;
    }

    struct spa_data *d = &b->buffer->datas[0];
    if (!ctx->logged_first_buf) {
        ctx->logged_first_buf = 1;
        log_msg("FRAME", "First buffer: n_datas=%u type=%s (%u) fd=%" PRId64 " ptr=%p size=%u stride=%d offset=%u flags=0x%x",
                b->buffer->n_datas, spa_data_type_str(d->type), d->type,
                (int64_t)d->fd, d->data,
                d->chunk ? d->chunk->size : 0,
                d->chunk ? d->chunk->stride : 0,
                d->chunk ? d->chunk->offset : 0,
                d->chunk ? d->chunk->flags : 0);
    }

    int ok = 0;
    if (!ctx->has_format || ctx->format.size.width == 0 || ctx->format.size.height == 0 ||
        ctx->format.size.width > 16384 || ctx->format.size.height > 16384) {
        if (should_log_err(ctx, now)) {
            log_msg("FRAME", "Received buffer before valid format (has_format=%d, %ux%u)",
                    ctx->has_format, ctx->format.size.width, ctx->format.size.height);
        }
#ifdef SPA_CHUNK_FLAG_CORRUPTED
    } else if (d->chunk && (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
        if (should_log_err(ctx, now))
            log_msg("FRAME", "Skipping corrupted buffer");
#endif
    } else if (d->type == SPA_DATA_DmaBuf) {
        if (process_dmabuf(ctx, b->buffer, now) == 0)
            ok = 1;
    } else if (d->data && d->chunk && d->chunk->size > 0) {
        uint32_t fourcc = spa_format_to_drm_fourcc(ctx->format.format);
        uint32_t bpp = spa_format_bytes_per_pixel(ctx->format.format);
        uint32_t src_w = ctx->format.size.width;
        uint32_t src_h = ctx->format.size.height;
        int32_t stride = d->chunk->stride > 0
                             ? d->chunk->stride
                             : (d->chunk->stride == 0 && bpp > 0 ? (int32_t)(src_w * bpp) : -1);
        uint64_t min_row_bytes = (uint64_t)src_w * (uint64_t)(bpp > 0 ? bpp : 4U);
        uint64_t needed_bytes = (uint64_t)d->chunk->offset +
                                (uint64_t)(src_h - 1) * (uint64_t)(stride > 0 ? stride : 0) +
                                min_row_bytes;

        if (fourcc == DRM_FORMAT_INVALID || bpp != 4U) {
            if (should_log_err(ctx, now)) {
                log_msg("FRAME", "Unsupported CPU buffer format %u (%s)",
                        ctx->format.format, spa_video_fmt_str(ctx->format.format));
            }
        } else if (stride < 0 || (uint64_t)stride < min_row_bytes ||
                   (d->maxsize > 0 ? needed_bytes > (uint64_t)d->maxsize : needed_bytes > (uint64_t)d->chunk->size) ||
                   (uint64_t)(src_h - 1) * (uint64_t)stride + min_row_bytes > (uint64_t)d->chunk->size) {
            if (should_log_err(ctx, now)) {
                log_msg("FRAME", "Invalid CPU buffer geometry/bounds (src=%ux%u stride=%d offset=%u size=%u maxsize=%u)",
                        src_w, src_h, d->chunk->stride, d->chunk->offset,
                        d->chunk->size, d->maxsize);
            }
        } else {
            const uint8_t *src = (const uint8_t *)d->data + d->chunk->offset;
            if (process_cpu_video_buffer(ctx, src, src_w, src_h, stride) == 0)
                ok = 1;
            else if (should_log_err(ctx, now))
                log_msg("FRAME", "Unsupported CPU pixel unpack for format %u (%s)",
                        ctx->format.format, spa_video_fmt_str(ctx->format.format));
        }
    } else {
        if (should_log_err(ctx, now)) {
            log_msg("FRAME", "Unusable CPU buffer: type=%s (%u) data=%p chunk=%p size=%u",
                    spa_data_type_str(d->type), d->type, d->data, (void *)d->chunk,
                    d->chunk ? d->chunk->size : 0);
        }
    }

    if (ok) {
        send_captured_frame(ctx, now);
    } else {
        ctx->stat_fail++;
    }

    maybe_log_stats(ctx, now);
    pw_stream_queue_buffer(ctx->stream, b);
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state_changed,
    .param_changed = on_param_changed,
    .process = on_process,
};

/*
 * Gamescope's PipeWire producer has a race between its PipeWire thread
 * (on_stream_remove_buffer -> destroy_buffer freeing the CVulkanTexture/SHM)
 * and gamescope-xwm (blitting the current composite frame into a dequeued raw
 * pipewire_buffer* via vkCmdCopyImageToBuffer).
 *
 * Calling pw_stream_disconnect() directly while streaming delivers Pause +
 * UseBuffers(0) in the same sub-millisecond PipeWire turn, freeing buffers
 * while gamescope-xwm is still mid-blit.
 *
 * Deactivating the stream first, waiting for a PipeWire core sync, and pumping
 * pw_loop for ~120ms keeps all buffers valid while Gamescope marks streaming
 * false and finishes any in-flight composite pass before UseBuffers(0) runs.
 */
static void quiesce_and_disconnect_stream(struct bridge_ctx *ctx, struct pw_loop *pw_loop) {
    if (!ctx->stream)
        return;

    enum pw_stream_state st = pw_stream_get_state(ctx->stream, NULL);
    if (!ctx->core_error && ctx->core && pw_loop &&
        st != PW_STREAM_STATE_UNCONNECTED &&
        st != PW_STREAM_STATE_ERROR) {
        ctx->draining_stream = 1;
        ctx->drain_sync_done = 0;

        if (st == PW_STREAM_STATE_STREAMING || st == PW_STREAM_STATE_CONNECTING) {
            log_msg("PW", "Deactivating stream and draining in-flight frames before disconnect...");
            (void)pw_stream_set_active(ctx->stream, false);
        }

        ctx->drain_sync_seq = pw_core_sync(ctx->core, PW_ID_CORE, 0);

        const uint64_t drain_after_sync_ns = 120000000ULL; /* 120 ms */
        const uint64_t max_total_wait_ns   = 300000000ULL; /* 300 ms cap */
        uint64_t start_ns = now_monotonic_ns();
        uint64_t sync_done_ns = 0;

        for (;;) {
            enum pw_stream_state cur = pw_stream_get_state(ctx->stream, NULL);
            if (ctx->core_error ||
                cur == PW_STREAM_STATE_ERROR ||
                cur == PW_STREAM_STATE_UNCONNECTED) {
                break;
            }

            uint64_t now = now_monotonic_ns();
            if (now - start_ns >= max_total_wait_ns)
                break;

            if (ctx->drain_sync_done && sync_done_ns == 0)
                sync_done_ns = now;

            if (sync_done_ns != 0 && (now - sync_done_ns) >= drain_after_sync_ns)
                break;

            uint64_t rem_ns = max_total_wait_ns - (now - start_ns);
            if (sync_done_ns != 0) {
                uint64_t sync_rem = drain_after_sync_ns - (now - sync_done_ns);
                if (sync_rem < rem_ns)
                    rem_ns = sync_rem;
            }
            int wait_ms = (int)((rem_ns + 999999ULL) / 1000000ULL);
            if (wait_ms < 1)
                wait_ms = 1;
            if (wait_ms > 20)
                wait_ms = 20;

            int it_rc = pw_loop_iterate(pw_loop, wait_ms);
            if (it_rc < 0 && it_rc != -EINTR)
                break;
        }

        ctx->draining_stream = 0;
    }

    pw_stream_disconnect(ctx->stream);
    if (!ctx->core_error && ctx->core && pw_loop) {
        (void)pw_core_sync(ctx->core, PW_ID_CORE, 0);
        (void)pw_loop_iterate(pw_loop, 10);
    }
    spa_hook_remove(&ctx->stream_listener);
    pw_stream_destroy(ctx->stream);
    ctx->stream = NULL;
}

void run_pipewire_stream(struct bridge_ctx *ctx, struct pw_loop *pw_loop,
                                uint32_t node_id, uint64_t appid) {
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Screen",
        NULL);
    ctx->stream = pw_stream_new(ctx->core, "hyperled-bridge", props);
    if (!ctx->stream) {
        log_msg("PW", "pw_stream_new failed");
        return;
    }

    pw_stream_add_listener(ctx->stream, &ctx->stream_listener, &stream_events, ctx);

    uint8_t pod_buf[4096];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const struct spa_pod *params[3];
    uint32_t n_params = 0;
    uint32_t data_types = (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr);
    if (ctx->egl.ready) {
        data_types |= (1 << SPA_DATA_DmaBuf);
        const struct spa_pod *mod_pod =
            build_format_pod(&b, ctx->fps, 1, appid, &ctx->egl);
        if (mod_pod)
            params[n_params++] = mod_pod;
    }
    const struct spa_pod *nomod_pod =
        build_format_pod(&b, ctx->fps, 0, appid, &ctx->egl);
    if (nomod_pod)
        params[n_params++] = nomod_pod;
    const struct spa_pod *buf_pod = spa_pod_builder_add_object(
        &b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_dataType, SPA_POD_Int(data_types));
    if (buf_pod)
        params[n_params++] = buf_pod;

    int conn_res = pw_stream_connect(ctx->stream,
        PW_DIRECTION_INPUT,
        node_id,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
        params, n_params);
    if (conn_res < 0) {
        log_msg("PW", "pw_stream_connect failed: %s", strerror(-conn_res));
    } else {
        pw_main_loop_run(ctx->loop);
    }

    quiesce_and_disconnect_stream(ctx, pw_loop);
}

#else /* !HYPERLED_ENABLE_PIPEWIRE */

void update_effective_min_interval(struct bridge_ctx *ctx, int log_clamp) {
    (void)log_clamp;
    ctx->min_interval_ns = ctx->fps > 0 ? (1000000000ULL / (uint64_t)ctx->fps) : 0;
    ctx->next_frame_ns = 0;
}

#endif /* HYPERLED_ENABLE_PIPEWIRE */
