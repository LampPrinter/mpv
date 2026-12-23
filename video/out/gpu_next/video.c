/*
 * Copyright (C) 2021 Niklas Haas
 *
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <sys/stat.h>
#include <time.h>

#include <libplacebo/colorspace.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/options.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/lut.h>
#include <libplacebo/shaders/icc.h>
#include <libplacebo/utils/libav.h>
#include <libplacebo/utils/frame_queue.h>

#include "video.h"
#include "context.h"
#include "config.h"
#include "common/common.h"
#include "common/stats.h"
#include "misc/io_utils.h"
#include "options/m_config.h"
#include "options/options.h"
#include "options/path.h"
#include "osdep/io.h"
#include "osdep/threads.h"
#include "stream/stream.h"
#include "sub/draw_bmp.h"
#include "video/fmt-conversion.h"
#include "video/mp_image.h"
#include "video/out/placebo/utils.h"
#include "video/out/gpu/context.h"
#include "video/out/gpu/hwdec.h"
#include "video/out/gpu/utils.h"
#include "video/out/gpu/video.h"
#include "video/out/gpu/video_shaders.h"
#include "sub/osd.h"
#include "sub/osd_state.h"


struct osd_entry {
    pl_tex tex;
    pl_tex alpha_tex;
    struct pl_overlay_part *parts;
    int num_parts;
    int change_id;
    int bitmap_id;
    uint64_t alpha_sig;
    bool active;
};

struct overlay_state {
    struct osd_entry entries[MAX_OSD_PARTS];
    struct pl_overlay *overlays;
    int num_overlays;
    int num_sub_overlays;
    float last_ref_luma;
};

struct scaler_params {
    struct pl_filter_config config;
};

struct user_hook {
    char *path;
    const struct pl_hook *hook;
    const struct pl_hook *fallback_hook; // independent copy for fallback_rr (thread-safe)
};

struct user_lut {
    char *opt;
    char *path;
    int type;
    struct pl_custom_lut *lut;
};

struct frame_info {
    int count;
    struct pl_dispatch_info info[VO_PASS_PERF_MAX];
};

struct cache {
    struct mp_log *log;
    struct mpv_global *global;
    char *dir;
    const char *name;
    size_t size_limit;
    pl_cache cache;
    mp_mutex lock;
};

#if HAVE_COCOA
struct mac_edr_state {
    float peak_nits;
    float peak_edr;
    float knee;
    float hr;
    bool ref_mode;
    bool active;
};
#endif

enum bg_warmup_state {
    BG_WARMUP_IDLE = 0,
    BG_WARMUP_RUNNING,
    BG_WARMUP_DONE,
};

struct bg_plane_desc {
    pl_fmt format;
    int w, h;
    bool storable;
    bool blit_dst;
    int components;
    int component_mapping[4];
    float shift_x, shift_y;
    bool flipped;
    enum pl_tex_address_mode address_mode;
};

struct bg_frame_desc {
    int num_planes;
    struct bg_plane_desc planes[PL_MAX_PLANES];
    struct pl_color_repr repr;
    struct pl_dovi_metadata dovi;
    bool has_dovi;
    struct pl_color_space color;
    pl_icc_object icc;
    struct pl_icc_profile profile;
    void *profile_copy;
    const struct pl_custom_lut *lut;
    enum pl_lut_type lut_type;
    pl_rect2df crop;
    pl_rotation rotation;
    float pixel_aspect_ratio;
    struct pl_film_grain_data film_grain;
};

struct bg_warmup_job {
    uint64_t key;
    struct bg_frame_desc src;
    struct bg_frame_desc el;
    bool has_el;
    struct bg_frame_desc dst;
    bool dst_renderable;
    bool dst_sampleable;
    bool mix_two_frames;

    struct pl_render_params params;
    struct pl_filter_config scalers[4];
    struct pl_deband_params deband_params;
    struct pl_sigmoid_params sigmoid_params;
    struct pl_color_adjustment color_adjustment;
    struct pl_peak_detect_params peak_detect_params;
    struct pl_color_map_params color_map_params;
    struct pl_dither_params dither_params;
    struct pl_blend_params blend_params;
    struct pl_deinterlace_params deinterlace_params;
    struct pl_distort_params distort_params;
#if PL_API_VER >= 418
    struct pl_frame_interp_params frame_interp_params;
#endif

    const struct pl_hook **hooks;
    int num_hooks;
#if HAVE_COCOA
    struct mac_edr_state edr_state;
    struct pl_hook edr_hook_inst;
    bool warm_edr_osd;
    bool warm_edr_osd_video;
    bool warm_edr_osd_passes;
    uint64_t edr_osd_video_key;
    pl_fmt edr_vid_fmt;
    pl_fmt edr_osd_fmt;
    pl_renderer warmed_edr_osd_rr;
    pl_dispatch warmed_edr_osd_dp;
#endif
};

struct hwdec_plane_cache {
    pl_fmt format;
    int w, h;
    bool storable;
    bool blit_dst;
};

// Mapping state of single hwdec frame.
struct hwdec_slot {
    struct ra_hwdec_mapper *mapper;
    struct timer_pool *timer;
    struct mp_pass_perf perf;
    struct mp_image *owner;   // queue entry image that owns the mapping
    bool acquired;            // between acquire and release of a render pass
    pl_tex tex[4];            // plane textures of the current mapping
    struct hwdec_plane_cache cached_planes[4]; // survives slot_unmap() across seeks
    bool cached_planes_valid;
};

struct mppl_video {
    struct mp_log *log;
    struct mpv_global *global;
    struct stats_ctx *stats;
    struct osd_state *osd;
    struct ra_ctx *ra_ctx;
    struct ra_hwdec_ctx hwdec_ctx;
    struct hwdec_slot hwdec;
    struct hwdec_slot el_hwdec;
    struct timer_pool *sw_upload_timer;
    struct mp_pass_perf sw_upload_perf;

    // Allocated DR buffers
    mp_mutex dr_lock;
    pl_buf *dr_buffers;
    int num_dr_buffers;

    pl_log pllog;
    pl_gpu gpu;
    pl_renderer rr;
    pl_renderer fallback_rr;
    pl_queue queue;

    // Async background pipeline compilation (off-thread warm-up + fallback)
    mp_mutex bg_lock;
    mp_cond bg_cond;
    mp_cond bg_done_cond;
    mp_thread bg_thread;
    bool bg_thread_started;
    bool bg_shutdown;
    enum bg_warmup_state bg_state;
    bool bg_last_ok;
    int64_t bg_last_dur_ns;
    struct bg_warmup_job bg_job;
    uint64_t bg_warmed_keys[32];
    int bg_warmed_count;
    bool bg_pending_opts_update;
    const struct pl_hook **fallback_hooks;
    pl_fmt osd_fmt[SUBBITMAP_COUNT];
    pl_tex *sub_tex;
    int num_sub_tex;
    pl_dispatch overlay_alpha_dp;

    struct mp_rect src, dst;
    struct mp_osd_res osd_res;
    struct overlay_state osd_state;

    uint64_t last_id;
    uint64_t reset_gen;
    double queue_pts[VO_MAX_REQ_FRAMES];
    double queue_pts_offset;
    uint64_t osd_sync;
    double last_pts;
    bool is_interpolated;
    bool want_reset;
    bool want_seek_reset;
    bool flush_cache;
    bool paused;
    bool live_resize;
    bool scrub_active;
    bool osd_refresh_only;
    bool last_render_used_fallback;
    float last_ref_luma;
    enum pl_color_transfer srgb_input_trc;
    int req_frames;

    pl_options pars;
    struct m_config_cache *opts_cache;
    struct m_config_cache *next_opts_cache;
    struct gl_next_opts *next_opts;
    struct cache shader_cache, icc_cache;
    struct mp_csp_equalizer_state *video_eq;
    struct scaler_params scalers[SCALER_COUNT];
    const struct pl_hook **hooks; // storage for `params.hooks`
    const struct pl_hook **edr_hooks; // per-frame storage with internal EDR hooks
    const struct pl_hook **live_resize_hooks; // filtered hook list during live resize
#if HAVE_COCOA
    struct mac_edr_state mac_edr;
    struct pl_hook mac_edr_hook_inst;
    float last_sub_ref_luma;
    pl_renderer edr_osd_rr;
    pl_dispatch edr_osd_dp;
    pl_tex edr_video_tex;
    pl_tex edr_osd_tex;
    bool edr_osd_cache_valid;
    bool edr_osd_warmed;
    float edr_osd_last_ref_luma;
    pl_rect2df edr_osd_last_crop;
    pl_rotation edr_osd_last_rot;
    int edr_osd_last_w, edr_osd_last_h;
#endif
    enum pl_color_levels output_levels;

    struct pl_icc_params icc_params;
    char *icc_path;
    pl_icc_object icc_profile;
    bool use_embedded_icc;
    pl_icc_object image_icc;  // Last opened embedded profile
    uint64_t image_icc_signature;

    // Cached shaders, preserved across options updates
    struct user_hook *user_hooks;
    int num_user_hooks;

    // Performance data of last frame
    struct frame_info perf_fresh;
    struct frame_info perf_redraw;
    struct frame_info perf_motion;

    struct mp_image_params image_params;

    // Color space and reference white of the display, from mppl_video_begin_frame()
    struct pl_color_space display_csp;
    float display_ref_luma;

    // Bits per channel of the framebuffer, 0 if unknown
    int fb_depth;
};

static void update_render_options(struct mppl_video *p);
static void update_lut(struct mppl_video *p, struct user_lut *lut);
static void update_options(struct mppl_video *p);
static bool bg_warmup_active(struct mppl_video *p);
static bool bg_warmup_poll(struct mppl_video *p);
static void bg_warmup_wait(struct mppl_video *p);

struct gl_next_opts {
    struct pl_tone_map_constants tone_constants;
    bool delayed_peak;
    int sub_hdr_peak;
    int image_subs_hdr_peak;
    int border_background;
    float background_blur_radius;
    float corner_rounding;
    bool inter_preserve;
#if PL_API_VER >= 418
    int frame_interp_algo;
    int frame_interp_visualize;
    struct pl_frame_interp_params frame_interp_params;
#endif
    struct user_lut lut;
    struct user_lut image_lut;
    struct user_lut target_lut;
    int target_hint;
    int target_hint_mode;
    bool target_hint_strict;
    char **raw_opts;
};

const struct m_opt_choice_alternatives lut_types[] = {
    {"auto",        PL_LUT_UNKNOWN},
    {"native",      PL_LUT_NATIVE},
    {"normalized",  PL_LUT_NORMALIZED},
    {"conversion",  PL_LUT_CONVERSION},
    {0}
};

#define OPT_BASE_STRUCT struct gl_next_opts
const struct m_sub_options gl_next_conf = {
    .opts = (const struct m_option[]) {
        {"tone-mapping-knee-adaptation", OPT_FLOAT(tone_constants.knee_adaptation), M_RANGE(0, 1)},
        {"tone-mapping-knee-minimum", OPT_FLOAT(tone_constants.knee_minimum), M_RANGE(0, 0.5)},
        {"tone-mapping-knee-maximum", OPT_FLOAT(tone_constants.knee_maximum), M_RANGE(0.5, 1)},
        {"tone-mapping-knee-default", OPT_FLOAT(tone_constants.knee_default), M_RANGE(0, 1)},
        {"tone-mapping-knee-offset", OPT_FLOAT(tone_constants.knee_offset), M_RANGE(0.5, 2)},
        {"tone-mapping-slope-tuning", OPT_FLOAT(tone_constants.slope_tuning), M_RANGE(0, 10)},
        {"tone-mapping-slope-offset", OPT_FLOAT(tone_constants.slope_offset), M_RANGE(0, 1)},
        {"tone-mapping-spline-contrast", OPT_FLOAT(tone_constants.spline_contrast), M_RANGE(0, 1.5)},
        {"tone-mapping-reinhard-contrast", OPT_FLOAT(tone_constants.reinhard_contrast), M_RANGE(0, 1)},
        {"tone-mapping-linear-knee", OPT_FLOAT(tone_constants.linear_knee), M_RANGE(0, 1)},
        {"tone-mapping-exposure", OPT_FLOAT(tone_constants.exposure), M_RANGE(0, 10)},
        {"sub-hdr-peak", OPT_CHOICE(sub_hdr_peak, {"auto", 0}, {"sdr", PL_COLOR_SDR_WHITE}),
            M_RANGE(10, 10000)},
        {"image-subs-hdr-peak", OPT_CHOICE(image_subs_hdr_peak, {"sdr", PL_COLOR_SDR_WHITE},
            {"video", -1}, {"video-static", -2}, {"video-dynamic", -3}),  M_RANGE(10, 10000)},
        {"allow-delayed-peak-detect", OPT_BOOL(delayed_peak)},
        {"border-background", OPT_CHOICE(border_background,
            {"none",  BACKGROUND_NONE},
            {"color", BACKGROUND_COLOR},
            {"tiles", BACKGROUND_TILES}
            ,{"blur", BACKGROUND_BLUR})},
        {"background-blur-radius", OPT_FLOAT(background_blur_radius)},
        {"corner-rounding", OPT_FLOAT(corner_rounding), M_RANGE(0, 1)},
        {"interpolation-preserve", OPT_BOOL(inter_preserve)},
#if PL_API_VER >= 418
        {"motion-algo", OPT_CHOICE(frame_interp_algo,
            {"gather",    PL_FRAME_INTERP_GATHER},
            {"visualize", PL_FRAME_INTERP_VISUALIZE})},
        {"motion-visualize", OPT_CHOICE(frame_interp_visualize,
            {"flow",      PL_MOTION_VISUALIZE_FLOW},
            {"quality",   PL_MOTION_VISUALIZE_QUALITY},
            {"occlusion", PL_MOTION_VISUALIZE_OCCLUSION})},
        {"motion-strength", OPT_FLOAT(frame_interp_params.strength),
            M_RANGE(-1, 1)},
        {"motion-trace-steps", OPT_INT(frame_interp_params.trace_steps),
            M_RANGE(0, 16)},
        {"motion-block-size-coarse",
            OPT_INT(frame_interp_params.motion.block_size_coarse), M_RANGE(2, 64)},
        {"motion-block-size-fine",
            OPT_INT(frame_interp_params.motion.block_size_fine), M_RANGE(1, 64)},
        {"motion-pyramid-levels",
            OPT_CHOICE(frame_interp_params.motion.pyramid_levels, {"auto", 0}), M_RANGE(1, 16)},
        {"motion-search-radius-coarse",
            OPT_INT(frame_interp_params.motion.search_radius_coarse), M_RANGE(0, 32)},
        {"motion-search-radius-fine",
            OPT_INT(frame_interp_params.motion.search_radius_fine), M_RANGE(0, 32)},
        {"motion-inpaint-threshold",
            OPT_FLOAT(frame_interp_params.motion.inpaint_threshold), M_RANGE(0, 1)},
        {"motion-scale",
            OPT_FLOAT(frame_interp_params.motion.scale), M_RANGE(0.5, 1)},
        {"motion-quality-radius",
            OPT_FLOAT(frame_interp_params.motion.quality_radius), M_RANGE(0, 1)},
#endif
        {"lut", OPT_STRING(lut.opt), .flags = M_OPT_FILE},
        {"lut-type", OPT_CHOICE_C(lut.type, lut_types)},
        {"image-lut", OPT_STRING(image_lut.opt), .flags = M_OPT_FILE},
        {"image-lut-type", OPT_CHOICE_C(image_lut.type, lut_types)},
        {"target-lut", OPT_STRING(target_lut.opt), .flags = M_OPT_FILE},
        {"target-colorspace-hint", OPT_CHOICE(target_hint, {"auto", -1}, {"no", 0}, {"yes", 1})},
        {"target-colorspace-hint-mode", OPT_CHOICE(target_hint_mode, {"target", 0}, {"source", 1}, {"source-dynamic", 2})},
        {"target-colorspace-hint-strict", OPT_BOOL(target_hint_strict)},
        // No `target-lut-type` because we don't support non-RGB targets
        {"libplacebo-opts", OPT_KEYVALUELIST(raw_opts)},
        {0},
    },
    .defaults = &(struct gl_next_opts) {
        .tone_constants = { PL_TONE_MAP_CONSTANTS },
        .border_background = BACKGROUND_COLOR,
        .background_blur_radius = 16.0f,
        .inter_preserve = true,
#if PL_API_VER >= 418
        .frame_interp_params = { PL_FRAME_INTERP_DEFAULTS },
#endif
        .image_subs_hdr_peak = 1000,
        .target_hint = -1,
        .target_hint_strict = true,
    },
    .size = sizeof(struct gl_next_opts),
    .change_flags = UPDATE_VIDEO,
};

static pl_buf get_dr_buf(struct mppl_video *p, const uint8_t *ptr)
{
    mp_mutex_lock(&p->dr_lock);

    for (int i = 0; i < p->num_dr_buffers; i++) {
        pl_buf buf = p->dr_buffers[i];
        if (ptr >= buf->data && ptr < buf->data + buf->params.size) {
            mp_mutex_unlock(&p->dr_lock);
            return buf;
        }
    }

    mp_mutex_unlock(&p->dr_lock);
    return NULL;
}

static void free_dr_buf(void *opaque, uint8_t *data)
{
    struct mppl_video *p = opaque;
    mp_mutex_lock(&p->dr_lock);

    for (int i = 0; i < p->num_dr_buffers; i++) {
        if (p->dr_buffers[i]->data == data) {
            pl_buf buf = p->dr_buffers[i];
            MP_TARRAY_REMOVE_AT(p->dr_buffers, p->num_dr_buffers, i);
            mp_mutex_unlock(&p->dr_lock);
            pl_buf_destroy(p->gpu, &buf);
            return;
        }
    }

    MP_ASSERT_UNREACHABLE();
}

struct mp_image *mppl_video_get_image(struct mppl_video *p, int imgfmt, int w, int h,
                                      int stride_align, int flags)
{
    pl_gpu gpu = p->gpu;
    if (!gpu->limits.max_mapped_size)
        return NULL;

    if ((flags & VO_DR_FLAG_HOST_CACHED) && !gpu->limits.host_cached)
        return NULL;

    stride_align = mp_lcm(stride_align, gpu->limits.align_tex_xfer_pitch);
    stride_align = mp_lcm(stride_align, gpu->limits.align_tex_xfer_offset);
    int size = mp_image_get_alloc_size(imgfmt, w, h, stride_align);
    if (size < 0)
        return NULL;

    pl_buf buf = pl_buf_create(gpu, &(struct pl_buf_params) {
        .memory_type = PL_BUF_MEM_HOST,
        .host_mapped = true,
        .size = size + stride_align,
    });

    if (!buf)
        return NULL;

    struct mp_image *mpi = mp_image_from_buffer(imgfmt, w, h, stride_align,
                                                buf->data, buf->params.size,
                                                p, free_dr_buf);
    if (!mpi) {
        pl_buf_destroy(gpu, &buf);
        return NULL;
    }

    mp_mutex_lock(&p->dr_lock);
    MP_TARRAY_APPEND(p, p->dr_buffers, p->num_dr_buffers, buf);
    mp_mutex_unlock(&p->dr_lock);

    return mpi;
}

static bool upload_overlay_tex(struct mppl_video *p, struct osd_entry *entry,
                               const struct sub_bitmaps *item, bool *tex_uploaded)
{
    *tex_uploaded = false;
    pl_fmt tex_fmt = p->osd_fmt[item->format];
    if (!entry->tex) {
        entry->change_id = 0;
        entry->bitmap_id = 0;
        MP_TARRAY_POP(p->sub_tex, p->num_sub_tex, &entry->tex);
    }
    // pl_tex_recreate() invalidates the texture even when it keeps it, so
    // only call it when the size or format has to change. Textures only
    // ever grow, so a size mismatch means the texture is too small.
    pl_tex tex = entry->tex;
    if (!tex || tex->params.w < item->packed_w ||
        tex->params.h < item->packed_h || tex->params.format != tex_fmt)
    {
        entry->change_id = 0;
        entry->bitmap_id = 0;
        int max_dim = p->gpu->limits.max_tex_2d_dim;
        int cur_w = tex ? tex->params.w : 0;
        int cur_h = tex ? tex->params.h : 0;
        int new_w = MPMAX(item->packed_w, cur_w);
        int new_h = MPMAX(item->packed_h, cur_h);
        if (cur_w > 0 && item->packed_w > cur_w)
            new_w = MPMAX(new_w, cur_w + (cur_w >> 2));
        if (cur_h > 0 && item->packed_h > cur_h)
            new_h = MPMAX(new_h, cur_h + (cur_h >> 2));
        new_w = MPMIN((new_w + 255) & ~255, max_dim);
        new_h = MPMIN((new_h + 255) & ~255, max_dim);
        bool ok = pl_tex_recreate(p->gpu, &entry->tex, &(struct pl_tex_params) {
            .format = tex_fmt,
            .w = new_w,
            .h = new_h,
            .host_writable = true,
            .sampleable = true,
        });
        if (!ok) {
            MP_ERR(p, "Failed recreating OSD texture!\n");
            return false;
        }
    }
    if ((item->bitmap_id && entry->bitmap_id == item->bitmap_id) ||
        entry->change_id == item->change_id)
    {
        entry->change_id = item->change_id;
        return true;
    }
    struct pl_tex_transfer_params upload_params = {
        .tex        = entry->tex,
        .rc         = { .x1 = item->packed_w, .y1 = item->packed_h, },
        .row_pitch  = item->packed->stride[0],
        .ptr        = item->packed->planes[0],
    };
    // Keep the image alive until it's fully read.
    if (p->gpu->limits.callbacks) {
        upload_params.callback = talloc_free;
        upload_params.priv = mp_image_new_ref(item->packed);
    }
    if (!pl_tex_upload(p->gpu, &upload_params)) {
        MP_ERR(p, "Failed uploading OSD texture!\n");
        talloc_free(upload_params.priv);
        entry->change_id = 0;
        entry->bitmap_id = 0;
        return false;
    }
    entry->change_id = item->change_id;
    entry->bitmap_id = item->bitmap_id;
    *tex_uploaded = true;
    return true;
}

// Duplicate overlay parts for each eye in stereo 3D modes
static void dup_stereo_parts(struct mppl_video *p, struct osd_entry *entry, int start,
                             struct mp_osd_res res, const int div[2])
{
    int num_eye_parts = entry->num_parts - start;
    for (int x = 0; x < div[0]; x++) {
        for (int y = 0; y < div[1]; y++) {
            if (x == 0 && y == 0)
                continue;
            float off_x = res.w * x;
            float off_y = res.h * y;
            for (int i = 0; i < num_eye_parts; i++) {
                struct pl_overlay_part duped = entry->parts[start + i];
                duped.dst.x0 += off_x;
                duped.dst.x1 += off_x;
                duped.dst.y0 += off_y;
                duped.dst.y1 += off_y;
                MP_TARRAY_APPEND(p, entry->parts, entry->num_parts, duped);
            }
        }
    }
}

static float get_ref_luma(struct mppl_video *p);

#if HAVE_COCOA
static bool is_macvk_edr(const struct mppl_video *p, const struct pl_color_space *csp);
static float mac_edr_adjust_sub_peak(struct mppl_video *p, float peak_nits,
                                     bool scale_to_ui_ref,
                                     enum pl_overlay_coords coords,
                                     const struct pl_color_space *frame_csp);
#endif

static struct pl_color_space bgra_overlay_color(struct mppl_video *p,
                                                const struct sub_bitmaps *item,
                                                const struct sub_bitmap *b,
                                                const struct mp_image *src,
                                                float ref_luma,
                                                enum pl_overlay_coords coords,
                                                const struct pl_color_space *frame_csp,
                                                bool edr_hook_active)
{
    struct pl_color_space color = pl_color_space_srgb;

    if (src && (item->video_color_space || b->bgra.video_color_space)) {
        // Muxed image subtitles and overlays tagged with video_colorspace
        // are in the video's colorspace
        color = src->params.color;
        if (pl_color_transfer_is_hdr(color.transfer)) {
            // Don't apply `image_subs_hdr_peak` for overlays.
            if (!b->bgra.video_color_space) {
                bool use_static = p->next_opts->image_subs_hdr_peak == -2;
                if (use_static || p->next_opts->image_subs_hdr_peak == -3) {
                    float max;
                    pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
                        .color      = &color,
                        .metadata   = use_static ? PL_HDR_METADATA_HDR10 : PL_HDR_METADATA_ANY,
                        .scaling    = PL_HDR_NITS,
                        .out_max    = &max,
                    ));
                    color.hdr = (struct pl_hdr_metadata) {
                        .max_luma = max,
                    };
                } else if (p->next_opts->image_subs_hdr_peak != -1) {
                    float sub_peak = p->next_opts->image_subs_hdr_peak;
#if HAVE_COCOA
                    if (edr_hook_active && sub_peak > 0.0f) {
                        sub_peak = mac_edr_adjust_sub_peak(p, sub_peak, false, coords, frame_csp);
                    }
#endif
                    color.hdr = (struct pl_hdr_metadata) {
                        .max_luma = sub_peak,
                    };
                }
            }
        } else if (ref_luma) {
            color.hdr.max_luma = ref_luma;
        }
    } else {
        // sRGB, unless tagged explicitly
        if (b->bgra.primaries)
            color.primaries = b->bgra.primaries;
        if (b->bgra.transfer)
            color.transfer = b->bgra.transfer;
        if (!pl_color_transfer_is_hdr(color.transfer) && ref_luma)
            color.hdr.max_luma = ref_luma;
    }

    // Explicit luminance peak overrides every other metadata
    if (b->bgra.max_luma) {
        color.hdr = (struct pl_hdr_metadata) {
            .max_luma = b->bgra.max_luma,
        };
    }

    return color;
}

static struct pl_color_space libass_overlay_color(struct mppl_video *p,
                                                  const struct sub_bitmaps *item,
                                                  const struct mp_image *src,
                                                  float ref_luma,
                                                  enum pl_overlay_coords coords,
                                                  const struct pl_color_space *frame_csp,
                                                  bool edr_hook_active)
{
    struct pl_color_space color = pl_color_space_srgb;
    bool is_sub = item->render_index == OSDTYPE_SUB ||
                  item->render_index == OSDTYPE_SUB2;

    if (src && item->video_color_space && !pl_color_transfer_is_hdr(src->params.color.transfer))
        color = src->params.color;
    if (is_sub && src && pl_color_transfer_is_hdr(src->params.color.transfer) &&
        p->next_opts->sub_hdr_peak)
    {
        float sub_peak = p->next_opts->sub_hdr_peak;
#if HAVE_COCOA
        if (edr_hook_active && sub_peak > 0.0f) {
            sub_peak = mac_edr_adjust_sub_peak(p, sub_peak, false, coords, frame_csp);
        }
#endif
        color.hdr = (struct pl_hdr_metadata) {
            .max_luma = sub_peak,
        };
    } else if (ref_luma && !pl_color_transfer_is_hdr(color.transfer)) {
        color.hdr.max_luma = ref_luma;
    }

    return color;
}

static void add_run_overlay(struct mppl_video *p, struct overlay_state *state,
                            const struct osd_entry *entry, pl_tex tex,
                            const struct sub_bitmaps *item,
                            const struct pl_color_space *color, int start,
                            enum pl_overlay_coords coords)
{
    MP_TARRAY_GROW(p, state->overlays, state->num_overlays);
    struct pl_overlay *ol = &state->overlays[state->num_overlays++];
    *ol = (struct pl_overlay) {
        .tex = tex,
        .parts = entry->parts + start,
        .num_parts = entry->num_parts - start,
        .color = *color,
        .coords = coords,
    };

    switch (item->format) {
    case SUBBITMAP_BGRA:
        ol->mode = PL_OVERLAY_NORMAL;
        ol->repr.alpha = PL_ALPHA_PREMULTIPLIED;
        break;
    case SUBBITMAP_LIBASS:
        ol->mode = PL_OVERLAY_MONOCHROME;
        ol->repr.alpha = PL_ALPHA_INDEPENDENT;
        break;
    }
}

static bool dispatch_overlay_alpha_rect(struct mppl_video *p, pl_tex src_tex,
                                        pl_tex dst_tex, pl_rect2d rc,
                                        float alpha_val, float dst_w,
                                        float dst_h, float corner_radius_px)
{
    pl_fmt uv_fmt = pl_find_vertex_fmt(p->gpu, PL_FMT_FLOAT, 2);
    if (!uv_fmt)
        return false;

    float src_w = (float)src_tex->params.w;
    float src_h = (float)src_tex->params.h;
    float u0 = (float)rc.x0 / src_w;
    float v0 = (float)rc.y0 / src_h;
    float u1 = (float)rc.x1 / src_w;
    float v1 = (float)rc.y1 / src_h;
    float uvs[4][2] = {
        { u0, v0 },
        { u1, v0 },
        { u0, v1 },
        { u1, v1 },
    };
    float local_uvs[4][2] = {
        { 0.0f, 0.0f },
        { 1.0f, 0.0f },
        { 0.0f, 1.0f },
        { 1.0f, 1.0f },
    };
    const struct pl_shader_va vas[2] = {
        {
            .attr = {
                .name = "ov_uv",
                .fmt = uv_fmt,
            },
            .data = { &uvs[0], &uvs[1], &uvs[2], &uvs[3] },
        },
        {
            .attr = {
                .name = "ov_local",
                .fmt = uv_fmt,
            },
            .data = { &local_uvs[0], &local_uvs[1], &local_uvs[2], &local_uvs[3] },
        },
    };
    const struct pl_shader_desc src_desc = {
        .desc = {
            .name = "ov_src",
            .type = PL_DESC_SAMPLED_TEX,
        },
        .binding = {
            .object = src_tex,
            .address_mode = PL_TEX_ADDRESS_CLAMP,
            .sample_mode = PL_TEX_SAMPLE_NEAREST,
        },
    };
    float part_src_sz[2] = {
        MPMAX(1.0f, (float)(rc.x1 - rc.x0)),
        MPMAX(1.0f, (float)(rc.y1 - rc.y0)),
    };
    float part_dst_sz[2] = {
        dst_w > 0.5f ? dst_w : part_src_sz[0],
        dst_h > 0.5f ? dst_h : part_src_sz[1],
    };
    float radius_val = fabsf(corner_radius_px) > 0.01f ? corner_radius_px : 0.0f;
    const struct pl_shader_var vars[4] = {
        {
            .var = pl_var_float("ov_alpha"),
            .data = &alpha_val,
            .dynamic = true,
        },
        {
            .var = pl_var_float("ov_radius"),
            .data = &radius_val,
            .dynamic = true,
        },
        {
            .var = pl_var_vec2("ov_src_size"),
            .data = part_src_sz,
            .dynamic = true,
        },
        {
            .var = pl_var_vec2("ov_dst_size"),
            .data = part_dst_sz,
            .dynamic = true,
        },
    };

    static const char body[] =
        "vec4 c = textureLod(ov_src, ov_uv, 0.0);\n"
        "float cov = 1.0;\n"
        "if (abs(ov_radius) > 0.0) {\n"
        "    vec2 half_dst = 0.5 * ov_dst_size;\n"
        "    vec2 p_dst = ov_local * ov_dst_size;\n"
        "    if (ov_radius > 0.0 || p_dst.y < half_dst.y) {\n"
        "        float r = clamp(abs(ov_radius), 0.0, min(half_dst.x, half_dst.y));\n"
        "        vec2 q = abs(p_dst - half_dst) - (half_dst - vec2(r));\n"
        "        float d = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;\n"
        "        vec2 scale = ov_dst_size / max(ov_src_size, vec2(1.0));\n"
        "        float aa = max(1.0, max(scale.x, scale.y));\n"
        "        cov = clamp(0.5 - d / aa, 0.0, 1.0);\n"
        "    }\n"
        "}\n"
        "color = c * (ov_alpha * cov);\n";

    pl_shader sh = pl_dispatch_begin(p->overlay_alpha_dp);
    if (!pl_shader_custom(sh, &(struct pl_custom_shader) {
            .description = "BGRA overlay premultiplied alpha + rounded SDF",
            .body = body,
            .input = PL_SHADER_SIG_NONE,
            .output = PL_SHADER_SIG_COLOR,
            .descriptors = &src_desc,
            .num_descriptors = 1,
            .variables = vars,
            .num_variables = 4,
            .vertex_attribs = vas,
            .num_vertex_attribs = 2,
        }))
    {
        pl_dispatch_abort(p->overlay_alpha_dp, &sh);
        return false;
    }

    return pl_dispatch_finish(p->overlay_alpha_dp, pl_dispatch_params(
        .shader = &sh,
        .target = dst_tex,
        .rect = rc,
    ));
}

static pl_tex prepare_overlay_alpha_tex(struct mppl_video *p,
                                        struct osd_entry *entry,
                                        const struct sub_bitmaps *item,
                                        bool tex_uploaded,
                                        bool *alpha_updated)
{
    *alpha_updated = false;
    if (item->format != SUBBITMAP_BGRA || !entry->tex ||
        item->packed_w <= 0 || item->packed_h <= 0)
    {
        return entry->tex;
    }

    bool any_faded = false;
    bool any_rounded = false;
    bool uniform_alpha = true;
    int first_tr = -1;
    uint64_t sig = 14695981039346656037ULL;
#define HASH_U32(v) do { sig ^= (uint32_t)(v); sig *= 1099511628211ULL; } while (0)
    HASH_U32(item->bitmap_id);
    HASH_U32(item->bitmap_id ? 0 : item->change_id);
    HASH_U32(item->packed_w);
    HASH_U32(item->packed_h);
    HASH_U32(item->num_parts);

    for (int i = 0; i < item->num_parts; i++) {
        const struct sub_bitmap *b = &item->parts[i];
        if (b->dw == 0 || b->dh == 0 || b->bgra.transparency >= 255)
            continue;
        int tr = b->bgra.transparency;
        if (tr > 0)
            any_faded = true;
        float r_px = b->bgra.corner_radius_px;
        bool rounded = fabsf(r_px) > 0.01f;
        if (rounded)
            any_rounded = true;
        if (first_tr < 0)
            first_tr = tr;
        else if (first_tr != tr)
            uniform_alpha = false;
        HASH_U32(b->src_x);
        HASH_U32(b->src_y);
        HASH_U32(b->w);
        HASH_U32(b->h);
        HASH_U32(tr);
        if (rounded) {
            float dw = b->bgra.has_frect ? fabsf(b->bgra.dx1 - b->bgra.dx0) : (float)b->dw;
            float dh = b->bgra.has_frect ? fabsf(b->bgra.dy1 - b->bgra.dy0) : (float)b->dh;
            HASH_U32((uint32_t)(int32_t)lrintf(r_px * 10.0f));
            HASH_U32((uint32_t)lrintf(dw * 4.0f));
            HASH_U32((uint32_t)lrintf(dh * 4.0f));
        } else {
            HASH_U32(0);
        }
    }
#undef HASH_U32

    if (!any_faded && !any_rounded)
        return entry->tex;

    if (!tex_uploaded && entry->alpha_tex &&
        entry->alpha_tex->params.w >= item->packed_w &&
        entry->alpha_tex->params.h >= item->packed_h &&
        entry->alpha_sig == sig)
    {
        return entry->alpha_tex;
    }

    pl_fmt alpha_fmt = pl_find_fmt(p->gpu, PL_FMT_UNORM, 4, 8, 8,
                                   PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE |
                                   PL_FMT_CAP_BLITTABLE);
    if (!alpha_fmt)
        return entry->tex;

    if (!entry->alpha_tex || entry->alpha_tex->params.w < item->packed_w ||
        entry->alpha_tex->params.h < item->packed_h ||
        entry->alpha_tex->params.format != alpha_fmt)
    {
        entry->alpha_sig = 0;
        if (!pl_tex_recreate(p->gpu, &entry->alpha_tex, pl_tex_params(
                .format = alpha_fmt,
                .w = MPMAX(item->packed_w, entry->alpha_tex ? entry->alpha_tex->params.w : 0),
                .h = MPMAX(item->packed_h, entry->alpha_tex ? entry->alpha_tex->params.h : 0),
                .sampleable = true,
                .renderable = true,
                .blit_dst = true,
            )))
        {
            return entry->tex;
        }
    }

    if (!p->overlay_alpha_dp) {
        p->overlay_alpha_dp = pl_dispatch_create(p->pllog, p->gpu);
        if (!p->overlay_alpha_dp)
            return entry->tex;
    }

    pl_dispatch_reset_frame(p->overlay_alpha_dp);

    if (!any_rounded && uniform_alpha && first_tr >= 0) {
        pl_rect2d rc = { 0, 0, item->packed_w, item->packed_h };
        float a = (255 - first_tr) / 255.0f;
        if (!dispatch_overlay_alpha_rect(p, entry->tex, entry->alpha_tex, rc,
                                         a, 0.0f, 0.0f, 0.0f))
            return entry->tex;
    } else {
        pl_tex_clear(p->gpu, entry->alpha_tex, (float[4]){ 0.0f, 0.0f, 0.0f, 0.0f });
        for (int i = 0; i < item->num_parts; i++) {
            const struct sub_bitmap *b = &item->parts[i];
            if (b->dw == 0 || b->dh == 0 || b->bgra.transparency >= 255)
                continue;
            pl_rect2d rc = { b->src_x, b->src_y, b->src_x + b->w, b->src_y + b->h };
            float a = (255 - b->bgra.transparency) / 255.0f;
            float dw = b->bgra.has_frect ? fabsf(b->bgra.dx1 - b->bgra.dx0) : (float)b->dw;
            float dh = b->bgra.has_frect ? fabsf(b->bgra.dy1 - b->bgra.dy0) : (float)b->dh;
            if (!dispatch_overlay_alpha_rect(p, entry->tex, entry->alpha_tex, rc,
                                             a, dw, dh, b->bgra.corner_radius_px))
                return entry->tex;
        }
    }

    entry->alpha_sig = sig;
    *alpha_updated = true;
    return entry->alpha_tex;
}

#if HAVE_COCOA
static bool is_macvk_edr(const struct mppl_video *p, const struct pl_color_space *csp)
{
    return p->ra_ctx && p->ra_ctx->fns &&
           strcmp(p->ra_ctx->fns->name, "macvk") == 0 &&
           (csp->transfer == PL_COLOR_TRC_PQ || csp->transfer == PL_COLOR_TRC_LINEAR) &&
           csp->hdr.max_luma > PL_COLOR_SDR_WHITE;
}

// Compute pre-mac_edr_hook luminance (in nits) so blended source-frame overlays
// land at exact target_nits after mac_edr_hook runs.
static float mac_edr_inverse_ootf_nits(float target_nits, float peak_nits,
                                       bool ref_mode, bool is_hlg)
{
    if (target_nits <= 0.0f)
        return 0.0f;

    if (ref_mode)
        return target_nits;

    float max_nits = MPMAX(peak_nits, PL_COLOR_SDR_WHITE);
    float peak_edr = MPMAX(max_nits / PL_COLOR_SDR_WHITE, 1.5f);
    float y = target_nits / PL_COLOR_SDR_WHITE;

    float knee = MPMIN(is_hlg ? 1.0f : 1.8f, peak_edr * 0.5f);
    bool need_rolloff = !is_hlg || max_nits < 1020.0f;
    float mx = y;
    if (need_rolloff && y > knee) {
        float hr = MPMAX(peak_edr - knee, 0.5f);
        float dy = MPMIN(y - knee, hr * 0.98f);
        mx = knee + (dy * hr) / (hr - dy);
    }

    if (is_hlg)
        return mx * (PL_COLOR_SDR_WHITE * PL_COLOR_SDR_WHITE / 206.0f);

    return 100.0f * powf(MPMAX(mx * (PL_COLOR_SDR_WHITE / 206.0f), 1e-8f),
                         1.0f / 1.045f);
}

static float mac_edr_adjust_sub_peak(struct mppl_video *p, float peak_nits,
                                     bool scale_to_ui_ref,
                                     enum pl_overlay_coords coords,
                                     const struct pl_color_space *frame_csp)
{
    float desired = peak_nits;
    if (scale_to_ui_ref) {
        float ui_ref = get_ref_luma(p);
        if (ui_ref > 0.0f)
            desired = peak_nits * (ui_ref / 100.0f);
    }
    if (coords == PL_OVERLAY_COORDS_DST_FRAME)
        return desired;

    bool is_hlg = frame_csp && frame_csp->transfer == PL_COLOR_TRC_HLG;
    return mac_edr_inverse_ootf_nits(desired, p->mac_edr.peak_nits,
                                     p->mac_edr.ref_mode, is_hlg);
}

static struct pl_hook_res mac_edr_hook_fn(void *priv, const struct pl_hook_params *params)
{
    struct mac_edr_state *st = priv;
    float max_nits = MPMAX(st ? st->peak_nits : params->color.hdr.max_luma,
                           PL_COLOR_SDR_WHITE);
    float peak_edr = MPMAX(max_nits / PL_COLOR_SDR_WHITE, 1.5f);
    bool is_hlg = params->orig_color &&
                  params->orig_color->transfer == PL_COLOR_TRC_HLG;

    float knee, hr;
    if (is_hlg) {
        bool need_rolloff = max_nits < 1020.0f;
        knee = need_rolloff ? MPMIN(1.0f, peak_edr * 0.5f) : 1e9f;
        hr = need_rolloff ? MPMAX(peak_edr - knee, 0.5f) : 1.0f;
    } else {
        knee = MPMIN(1.8f, peak_edr * 0.5f);
        hr = MPMAX(peak_edr - knee, 0.5f);
    }

    if (st) {
        st->peak_edr = peak_edr;
        st->knee = knee;
        st->hr = hr;
    }

    const struct pl_shader_var vars[3] = {
        {
            .var = pl_var_float("edr_peak"),
            .data = st ? &st->peak_edr : &peak_edr,
            .dynamic = true,
        },
        {
            .var = pl_var_float("edr_knee"),
            .data = st ? &st->knee : &knee,
            .dynamic = true,
        },
        {
            .var = pl_var_float("edr_hr"),
            .data = st ? &st->hr : &hr,
            .dynamic = true,
        },
    };

    pl_shader_linearize(params->sh, &params->color);

    static const char hlg_body[] =
        "{\n"
        "    vec3 ootf = max(color.rgb, vec3(0.0)) * (206.0 / 203.0);\n"
        "    float mx = max(ootf.r, max(ootf.g, ootf.b));\n"
        "    if (mx > edr_knee) {\n"
        "        float ex = mx - edr_knee;\n"
        "        float mx_new = edr_knee + (ex * edr_hr) / (ex + edr_hr);\n"
        "        ootf *= mx_new / mx;\n"
        "    }\n"
        "    color.rgb = clamp(ootf, vec3(0.0), vec3(edr_peak));\n"
        "}\n";

    static const char pq_body[] =
        "{\n"
        "    vec3 c = max(color.rgb, vec3(0.0));\n"
        "    float Y = dot(c, vec3(0.2627, 0.6780, 0.0593));\n"
        "    if (Y > 1e-7) {\n"
        "        float Y_100 = Y * (203.0 / 100.0);\n"
        "        float Y_boost = (206.0 / 203.0) * pow(Y_100, 1.045);\n"
        "        if (Y_boost > edr_knee) {\n"
        "            float ex = Y_boost - edr_knee;\n"
        "            Y_boost = edr_knee + (ex * edr_hr) / (ex + edr_hr);\n"
        "        }\n"
        "        float sc = min(Y_boost, edr_peak) / Y;\n"
        "        float mx = max(c.r, max(c.g, c.b));\n"
        "        if (mx * sc > edr_peak) {\n"
        "            sc = edr_peak / mx;\n"
        "        }\n"
        "        color.rgb = clamp(c * sc, vec3(0.0), vec3(edr_peak));\n"
        "    } else {\n"
        "        color.rgb = vec3(0.0);\n"
        "    }\n"
        "}\n";

    int out_w = 0, out_h = 0;
    if (!pl_shader_output_size(params->sh, &out_w, &out_h)) {
        out_w = abs(pl_rect_w(params->dst_rect));
        out_h = abs(pl_rect_h(params->dst_rect));
        if (out_w <= 0 || out_h <= 0) {
            out_w = (int)roundf(fabsf(pl_rect_w(params->rect)));
            out_h = (int)roundf(fabsf(pl_rect_h(params->rect)));
        }
    }

    if (!pl_shader_custom(params->sh, &(struct pl_custom_shader) {
            .description = "macOS EDR Infuse OOTF",
            .body = is_hlg ? hlg_body : pq_body,
            .input = PL_SHADER_SIG_COLOR,
            .output = PL_SHADER_SIG_COLOR,
            .variables = vars,
            .num_variables = MP_ARRAY_SIZE(vars),
            .output_w = out_w,
            .output_h = out_h,
        }))
    {
        return (struct pl_hook_res) { .failed = true };
    }

    pl_shader_delinearize(params->sh, &params->color);

    return (struct pl_hook_res) {
        .output = PL_HOOK_SIG_COLOR,
        .sh = params->sh,
        .repr = params->repr,
        .color = params->color,
        .components = params->components,
        .rect = params->rect,
    };
}

static pl_fmt mac_edr_find_vid_fmt(pl_gpu gpu)
{
    pl_fmt vid_fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 10, 0,
                                 PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE |
                                 PL_FMT_CAP_BLITTABLE);
    if (!vid_fmt) {
        vid_fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 16,
                              PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE |
                              PL_FMT_CAP_BLITTABLE);
    }
    return vid_fmt;
}

static bool mac_edr_dispatch_composite(pl_dispatch dp, pl_gpu gpu,
                                       pl_tex vid_tex, pl_tex osd_tex,
                                       pl_tex dst_fbo, int dst_w, int dst_h,
                                       int tex_w, int tex_h, bool dst_flipped,
                                       float ui_ref)
{
    pl_fmt uv_fmt = pl_find_vertex_fmt(gpu, PL_FMT_FLOAT, 2);
    if (!uv_fmt)
        return false;

    float u1 = (float)dst_w / (float)tex_w;
    float v1 = (float)dst_h / (float)tex_h;
    float uvs[4][2] = {
        { 0.0f, dst_flipped ? v1 : 0.0f },
        { u1,   dst_flipped ? v1 : 0.0f },
        { 0.0f, dst_flipped ? 0.0f : v1 },
        { u1,   dst_flipped ? 0.0f : v1 },
    };
    const struct pl_shader_va uv_va = {
        .attr = {
            .name = "edr_uv",
            .fmt = uv_fmt,
        },
        .data = { &uvs[0], &uvs[1], &uvs[2], &uvs[3] },
    };
    const struct pl_shader_desc descs[2] = {
        {
            .desc = {
                .name = "edr_vid_tex",
                .type = PL_DESC_SAMPLED_TEX,
            },
            .binding = {
                .object = vid_tex,
                .address_mode = PL_TEX_ADDRESS_CLAMP,
                .sample_mode = PL_TEX_SAMPLE_NEAREST,
            },
        },
        {
            .desc = {
                .name = "edr_osd_tex",
                .type = PL_DESC_SAMPLED_TEX,
            },
            .binding = {
                .object = osd_tex,
                .address_mode = PL_TEX_ADDRESS_CLAMP,
                .sample_mode = PL_TEX_SAMPLE_NEAREST,
            },
        },
    };
    const struct pl_shader_var ref_var = {
        .var = pl_var_float("edr_ref_nits"),
        .data = &ui_ref,
        .dynamic = true,
    };

    static const char composite_body[] =
        "vec4 vid = textureLod(edr_vid_tex, edr_uv, 0.0);\n"
        "vec4 osd = textureLod(edr_osd_tex, edr_uv, 0.0);\n"
        "if (osd.a <= (1.0 / 4096.0)) {\n"
        "    color = vid;\n"
        "} else {\n"
        "    vec3 pq = clamp(vid.rgb, vec3(0.0), vec3(1.0));\n"
        "    vec3 p = pow(max(pq, vec3(1e-12)), vec3(1.0 / 78.84375)) * step(vec3(1e-12), pq);\n"
        "    vec3 num = max(p - vec3(0.8359375), vec3(0.0));\n"
        "    vec3 den = max(vec3(18.8515625) - vec3(18.6875) * p, vec3(1e-6));\n"
        "    vec3 ratio = num / den;\n"
        "    vec3 nits = 10000.0 * pow(max(ratio, vec3(1e-12)), vec3(1.0 / 0.1593017578125)) * step(vec3(1e-12), ratio);\n"
        "    float ref_nits = max(edr_ref_nits, 1.0);\n"
        "    vec3 rel = max(nits / ref_nits, vec3(0.0));\n"
        "    vec3 vid_g = pow(max(rel, vec3(1e-12)), vec3(1.0 / 2.2)) * step(vec3(1e-12), rel);\n"
        "    float inv_a = 1.0 - clamp(osd.a, 0.0, 1.0);\n"
        "    vec3 out_g = max(osd.rgb + inv_a * vid_g, vec3(0.0));\n"
        "    vec3 out_nits = ref_nits * pow(max(out_g, vec3(1e-12)), vec3(2.2)) * step(vec3(1e-12), out_g);\n"
        "    vec3 y = clamp(out_nits / 10000.0, vec3(0.0), vec3(1.0));\n"
        "    vec3 ym = pow(max(y, vec3(1e-12)), vec3(0.1593017578125)) * step(vec3(1e-12), y);\n"
        "    vec3 pq_out = pow(clamp((vec3(0.8359375) + vec3(18.8515625) * ym)\n"
        "                            / (vec3(1.0) + vec3(18.6875) * ym),\n"
        "                            vec3(0.0), vec3(1.0)),\n"
        "                      vec3(78.84375)) * step(vec3(1e-12), y);\n"
        "    float d1 = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));\n"
        "    float d2 = fract(52.9829189 * fract(dot(gl_FragCoord.xy + vec2(1.0, 0.0), vec2(0.06711056, 0.00583715))));\n"
        "    pq_out = clamp(pq_out + (d1 + d2 - 1.0) / 1023.0, vec3(0.0), vec3(1.0));\n"
        "    color = vec4(pq_out, vid.a);\n"
        "}\n";

    pl_dispatch_reset_frame(dp);
    pl_shader sh = pl_dispatch_begin(dp);
    if (!pl_shader_custom(sh, &(struct pl_custom_shader) {
            .description = "macOS EDR Gamma-2.2 OSD composite",
            .body = composite_body,
            .input = PL_SHADER_SIG_NONE,
            .output = PL_SHADER_SIG_COLOR,
            .descriptors = descs,
            .num_descriptors = 2,
            .variables = &ref_var,
            .num_variables = 1,
            .vertex_attribs = &uv_va,
            .num_vertex_attribs = 1,
        }))
    {
        pl_dispatch_abort(dp, &sh);
        return false;
    }

    return pl_dispatch_finish(dp, pl_dispatch_params(
        .shader = &sh,
        .target = dst_fbo,
    ));
}

static pl_fmt mac_edr_find_osd_fmt(pl_gpu gpu)
{
    pl_fmt osd_fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 16,
                                 PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLENDABLE |
                                 PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_BLITTABLE);
    if (!osd_fmt) {
        osd_fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
                              PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLENDABLE |
                              PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_BLITTABLE);
    }
    return osd_fmt;
}

// Composite OSD overlays in extended Gamma 2.2 (normalized to ui_ref) over
// rendered PQ video so translucent dark shadows attenuate subtitles and video
// perceptually identically to SDR without clipping HDR highlights.
static bool mac_edr_render_srgb_osd(struct mppl_video *p,
                                    pl_renderer rr,
                                    const struct pl_frame_mix *mix,
                                    const struct pl_frame *render_target,
                                    const struct pl_render_params *params,
                                    pl_tex dst_fbo, bool dst_flipped,
                                    float ref_luma, bool osd_changed)
{
    pl_gpu gpu = p->gpu;
    int dst_w = dst_fbo->params.w;
    int dst_h = dst_fbo->params.h;
    if (dst_w <= 0 || dst_h <= 0)
        return false;

    pl_fmt vid_fmt = mac_edr_find_vid_fmt(gpu);
    pl_fmt osd_fmt = mac_edr_find_osd_fmt(gpu);
    if (!vid_fmt || !osd_fmt)
        return false;

    int q_w = MP_ALIGN_UP(dst_w, 256);
    int q_h = MP_ALIGN_UP(dst_h, 256);
    int cur_w = p->edr_video_tex ? p->edr_video_tex->params.w : 0;
    int cur_h = p->edr_video_tex ? p->edr_video_tex->params.h : 0;
    bool shrink = !p->live_resize && (cur_w > q_w * 2 || cur_h > q_h * 2);
    int tex_w = shrink ? q_w : MPMAX(q_w, cur_w);
    int tex_h = shrink ? q_h : MPMAX(q_h, cur_h);

    if (!p->edr_video_tex || p->edr_video_tex->params.w < dst_w ||
        p->edr_video_tex->params.h < dst_h ||
        p->edr_video_tex->params.format != vid_fmt ||
        p->edr_video_tex->params.w != tex_w || p->edr_video_tex->params.h != tex_h)
    {
        if (!pl_tex_recreate(gpu, &p->edr_video_tex, pl_tex_params(
                .w = tex_w,
                .h = tex_h,
                .format = vid_fmt,
                .sampleable = true,
                .renderable = true,
                .storable = !!(vid_fmt->caps & PL_FMT_CAP_STORABLE),
                .blit_src = true,
                .blit_dst = true,
            )))
        {
            return false;
        }
    }

    bool osd_tex_recreated = false;
    if (!p->edr_osd_tex || p->edr_osd_tex->params.w != tex_w ||
        p->edr_osd_tex->params.h != tex_h ||
        p->edr_osd_tex->params.format != osd_fmt)
    {
        if (!pl_tex_recreate(gpu, &p->edr_osd_tex, pl_tex_params(
                .w = tex_w,
                .h = tex_h,
                .format = osd_fmt,
                .sampleable = true,
                .renderable = true,
                .storable = !!(osd_fmt->caps & PL_FMT_CAP_STORABLE),
                .blit_dst = true,
            )))
        {
            return false;
        }
        osd_tex_recreated = true;
    }

    if (!p->edr_osd_rr) {
        p->edr_osd_rr = pl_renderer_create(p->pllog, gpu);
        if (!p->edr_osd_rr)
            return false;
    }
    if (!p->edr_osd_dp) {
        p->edr_osd_dp = pl_dispatch_create(p->pllog, gpu);
        if (!p->edr_osd_dp)
            return false;
    }

    struct pl_frame vid_target = *render_target;
    vid_target.planes[0] = (struct pl_plane) {
        .texture = p->edr_video_tex,
        .components = 4,
        .component_mapping = {0, 1, 2, 3},
        .flipped = false,
    };
    vid_target.repr.bits = (struct pl_bit_encoding) {0};
    vid_target.overlays = NULL;
    vid_target.num_overlays = 0;

    if (!pl_render_image_mix(rr, mix, &vid_target, params))
        return false;

    float ui_ref = ref_luma > 0.0f ? ref_luma : PL_COLOR_SDR_WHITE;

    bool crop_changed = !p->edr_osd_cache_valid ||
        p->edr_osd_last_w != dst_w || p->edr_osd_last_h != dst_h ||
        p->edr_osd_last_rot != vid_target.rotation ||
        fabsf(p->edr_osd_last_ref_luma - ui_ref) > 0.5f ||
        memcmp(&p->edr_osd_last_crop, &vid_target.crop, sizeof(vid_target.crop)) != 0;

    if (osd_changed || osd_tex_recreated || crop_changed) {
        struct pl_frame osd_target = {
            .repr = pl_color_repr_rgb,
            .num_planes = 1,
            .planes[0] = {
                .texture = p->edr_osd_tex,
                .components = 4,
                .component_mapping = {0, 1, 2, 3},
                .flipped = false,
            },
            .color = {
                .primaries = PL_COLOR_PRIM_BT_2020,
                .transfer  = PL_COLOR_TRC_GAMMA22,
                .hdr = {
                    .max_luma = ui_ref,
                },
            },
            .crop = vid_target.crop,
            .rotation = vid_target.rotation,
            .overlays = render_target->overlays,
            .num_overlays = render_target->num_overlays,
        };
        struct pl_render_params osd_params = pl_render_default_params;
        osd_params.background = PL_CLEAR_COLOR;
        osd_params.border = PL_CLEAR_COLOR;
        osd_params.background_transparency = 1.0f;
        osd_params.dither_params = NULL;
        osd_params.error_diffusion = NULL;
        osd_params.info_callback = NULL;

        if (!pl_render_image(p->edr_osd_rr, NULL, &osd_target, &osd_params)) {
            p->edr_osd_cache_valid = false;
            return false;
        }
        p->edr_osd_cache_valid = true;
        p->edr_osd_last_ref_luma = ui_ref;
        p->edr_osd_last_crop = vid_target.crop;
        p->edr_osd_last_rot = vid_target.rotation;
        p->edr_osd_last_w = dst_w;
        p->edr_osd_last_h = dst_h;
    }

    p->edr_osd_warmed = true;
    return mac_edr_dispatch_composite(p->edr_osd_dp, gpu, p->edr_video_tex,
                                      p->edr_osd_tex, dst_fbo, dst_w, dst_h,
                                      tex_w, tex_h, dst_flipped, ui_ref);
}
#endif

static bool update_overlays(struct mppl_video *p, struct mp_osd_res res,
                            int flags, enum pl_overlay_coords coords,
                            struct overlay_state *state, struct pl_frame *frame,
                            struct mp_image *src, int stereo_mode,
                            float ref_luma, bool edr_hook_active)
{
    if (!p->osd) {
        frame->num_overlays = 0;
        return false;
    }

    double pts = src ? src->pts : 0;
    int div[2];
    mp_get_3d_side_by_side(stereo_mode, div);
    res.w /= div[0];
    res.h /= div[1];
    struct sub_bitmap_list *subs = osd_render(p->osd, res, pts, flags, mp_draw_sub_formats);
    if (!subs)
        return false;

    int prev_num_overlays = state->num_overlays;
    bool keep_subs = subs->subs_frozen;
    bool prev_active[MAX_OSD_PARTS];
    for (int i = 0; i < MAX_OSD_PARTS; i++) {
        prev_active[i] = state->entries[i].active;
        if (!keep_subs || (i != OSDTYPE_SUB && i != OSDTYPE_SUB2))
            state->entries[i].active = false;
    }
    bool changed = fabsf(state->last_ref_luma - ref_luma) > 0.5f;
    state->last_ref_luma = ref_luma;
    if (keep_subs) {
        state->num_overlays = MPMIN(state->num_sub_overlays, prev_num_overlays);
    } else {
        state->num_overlays = 0;
        state->num_sub_overlays = 0;
    }

    for (int n = 0; n < subs->num_items; n++) {
        const struct sub_bitmaps *item = subs->items[n];
        if (!item->num_parts || !item->packed)
            continue;
        struct osd_entry *entry = &state->entries[item->render_index];
        entry->active = true;
        int prev_id = entry->change_id;
        bool tex_uploaded = false;
        if (!upload_overlay_tex(p, entry, item, &tex_uploaded))
            break;
        bool alpha_updated = false;
        pl_tex draw_tex = prepare_overlay_alpha_tex(p, entry, item, tex_uploaded, &alpha_updated);
        if (tex_uploaded || alpha_updated || !prev_active[item->render_index])
            changed = true;
        if (entry->change_id != prev_id && !item->bitmap_id)
            changed = true;

        int prev_parts = entry->num_parts;
        bool parts_changed = false;
        MP_TARRAY_GROW(p, entry->parts, item->num_parts * div[0] * div[1]);
        entry->num_parts = 0;
        struct pl_color_space color = {0};
        int start = -1;
        for (int i = 0; i < item->num_parts; i++) {
            const struct sub_bitmap *b = &item->parts[i];
            if (b->dw == 0 || b->dh == 0)
                continue;
            if (item->format == SUBBITMAP_BGRA && b->bgra.transparency >= 255)
                continue;
            struct pl_color_space part_color = item->format == SUBBITMAP_BGRA
                                    ? bgra_overlay_color(p, item, b, src, ref_luma, coords, &frame->color, edr_hook_active)
                                    : libass_overlay_color(p, item, src, ref_luma, coords, &frame->color, edr_hook_active);
            // Emit pl_overlay per each distinct colorspace run
            if (start >= 0 && !pl_color_space_equal(&color, &part_color)) {
                int run_idx = state->num_overlays;
                if (run_idx >= prev_num_overlays ||
                    !pl_color_space_equal(&state->overlays[run_idx].color, &color) ||
                    state->overlays[run_idx].tex != draw_tex)
                {
                    changed = true;
                }
                dup_stereo_parts(p, entry, start, res, div);
                add_run_overlay(p, state, entry, draw_tex, item, &color, start, coords);
                start = -1;
            }
            if (start < 0) {
                start = entry->num_parts;
                color = part_color;
            }
            struct pl_overlay_part part = {
                .src = { b->src_x, b->src_y, b->src_x + b->w, b->src_y + b->h },
                .dst = (item->format == SUBBITMAP_BGRA && b->bgra.has_frect)
                    ? (pl_rect2df){ b->bgra.dx0, b->bgra.dy0, b->bgra.dx1, b->bgra.dy1 }
                    : (pl_rect2df){ b->x, b->y, b->x + b->dw, b->y + b->dh },
            };
            if (item->format == SUBBITMAP_LIBASS) {
                uint32_t c = b->libass.color;
                part.color[0] = (c >> 24) / 255.0f;
                part.color[1] = ((c >> 16) & 0xFF) / 255.0f;
                part.color[2] = ((c >> 8) & 0xFF) / 255.0f;
                part.color[3] = (255 - (c & 0xFF)) / 255.0f;
            }
            int idx = entry->num_parts;
            if (!parts_changed &&
                (idx >= prev_parts || memcmp(&entry->parts[idx], &part, sizeof(part)) != 0))
            {
                parts_changed = true;
            }
            entry->parts[entry->num_parts++] = part;
        }
        if (start >= 0) {
            int run_idx = state->num_overlays;
            if (run_idx >= prev_num_overlays ||
                !pl_color_space_equal(&state->overlays[run_idx].color, &color) ||
                state->overlays[run_idx].tex != draw_tex)
            {
                changed = true;
            }
            dup_stereo_parts(p, entry, start, res, div);
            add_run_overlay(p, state, entry, draw_tex, item, &color, start, coords);
        }
        if (parts_changed || entry->num_parts != prev_parts || div[0] * div[1] > 1)
            changed = true;
        if (!keep_subs &&
            (item->render_index == OSDTYPE_SUB || item->render_index == OSDTYPE_SUB2))
            state->num_sub_overlays = state->num_overlays;
    }

    for (int i = 0; i < MAX_OSD_PARTS; i++) {
        if (prev_active[i] != state->entries[i].active)
            changed = true;
    }
    if (state->num_overlays != prev_num_overlays)
        changed = true;

    frame->overlays = state->overlays;
    frame->num_overlays = state->num_overlays;

    talloc_free(subs);
    return changed;
}

struct frame_priv {
    struct mppl_video *p;
    struct overlay_state subs;
    uint64_t osd_sync;
    uint64_t reset_gen;
    struct ra_hwdec *hwdec;
    // Optional Dolby Vision FEL.
    struct ra_hwdec *el_hwdec;
    pl_tex el_tex[4];
    struct pl_frame el_frame;
};

static int plane_data_from_imgfmt(struct pl_plane_data out_data[4],
                                  struct pl_bit_encoding *out_bits,
                                  enum mp_imgfmt imgfmt, bool use_uint)
{
    struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(imgfmt);
    if (!desc.num_planes || !(desc.flags & MP_IMGFLAG_HAS_COMPS))
        return 0;

    if (desc.flags & MP_IMGFLAG_HWACCEL)
        return 0; // HW-accelerated frames need to be mapped differently

    if (!(desc.flags & MP_IMGFLAG_NE))
        return 0; // GPU endianness follows the host's

    if (desc.flags & MP_IMGFLAG_PAL)
        return 0; // Palette formats (currently) not supported in libplacebo

    if ((desc.flags & MP_IMGFLAG_TYPE_FLOAT) && (desc.flags & MP_IMGFLAG_YUV))
        return 0; // Floating-point YUV (currently) unsupported

    bool has_bits = false;
    bool any_padded = false;

    for (int p = 0; p < desc.num_planes; p++) {
        struct pl_plane_data *data = &out_data[p];
        struct mp_imgfmt_comp_desc sorted[MP_NUM_COMPONENTS];
        int num_comps = 0;
        if (desc.bpp[p] % 8)
            return 0; // Pixel size is not byte-aligned

        for (int c = 0; c < mp_imgfmt_desc_get_num_comps(&desc); c++) {
            if (desc.comps[c].plane != p)
                continue;

            data->component_map[num_comps] = c;
            sorted[num_comps] = desc.comps[c];
            num_comps++;

            // Sort components by offset order, while keeping track of the
            // semantic mapping in `data->component_map`
            for (int i = num_comps - 1; i > 0; i--) {
                if (sorted[i].offset >= sorted[i - 1].offset)
                    break;
                MPSWAP(struct mp_imgfmt_comp_desc, sorted[i], sorted[i - 1]);
                MPSWAP(int, data->component_map[i], data->component_map[i - 1]);
            }
        }

        uint64_t total_bits = 0;

        // Fill in the pl_plane_data fields for each component
        memset(data->component_size, 0, sizeof(data->component_size));
        for (int c = 0; c < num_comps; c++) {
            data->component_size[c] = sorted[c].size;
            data->component_pad[c] = sorted[c].offset - total_bits;
            total_bits += data->component_pad[c] + data->component_size[c];
            any_padded |= sorted[c].pad;

            // Ignore bit encoding of alpha channel
            if (!out_bits || data->component_map[c] == PL_CHANNEL_A)
                continue;

            struct pl_bit_encoding bits = {
                .sample_depth = data->component_size[c],
                .color_depth = sorted[c].size - abs(sorted[c].pad),
                .bit_shift = MPMAX(sorted[c].pad, 0),
            };

            if (!has_bits) {
                *out_bits = bits;
                has_bits = true;
            } else {
                if (!pl_bit_encoding_equal(out_bits, &bits)) {
                    // Bit encoding differs between components/planes,
                    // cannot handle this
                    *out_bits = (struct pl_bit_encoding) {0};
                    out_bits = NULL;
                }
            }
        }

        data->pixel_stride = desc.bpp[p] / 8;
        data->type = (desc.flags & MP_IMGFLAG_TYPE_FLOAT)
                            ? PL_FMT_FLOAT
                            : (use_uint ? PL_FMT_UINT : PL_FMT_UNORM);
    }

    if (any_padded && !out_bits)
        return 0; // can't handle padded components without `pl_bit_encoding`

    return desc.num_planes;
}

static void slot_unmap(struct mppl_video *p, struct hwdec_slot *s)
{
    mp_assert(!s->acquired);
    if (!s->mapper)
        return;
    for (int n = 0; n < MP_ARRAY_SIZE(s->tex); n++)
        gpu_ctx_unwrap_ra_tex(p->gpu, s->mapper->ra, &s->tex[n]);
    ra_hwdec_mapper_unmap(s->mapper);
    s->owner = NULL;
}

static bool slot_reconfig(struct mppl_video *p, struct hwdec_slot *s,
                          struct ra_hwdec *hwdec,
                          const struct mp_image_params *par)
{
    if (s->mapper) {
        if (mp_image_params_static_equal(par, &s->mapper->src_params)) {
            s->mapper->src_params.repr.dovi = par->repr.dovi;
            s->mapper->dst_params.repr.dovi = par->repr.dovi;
            s->mapper->src_params.color.hdr = par->color.hdr;
            s->mapper->dst_params.color.hdr = par->color.hdr;
            return true;
        }
        slot_unmap(p, s);
        s->cached_planes_valid = false;
        memset(s->cached_planes, 0, sizeof(s->cached_planes));
        ra_hwdec_mapper_free(&s->mapper);
        timer_pool_destroy(s->timer);
        s->timer = NULL;
    }

    s->mapper = ra_hwdec_mapper_create(hwdec, par);
    if (!s->mapper) {
        MP_ERR(p, "Initializing texture for hardware decoding failed.\n");
        return false;
    }
    s->cached_planes_valid = false;
    memset(s->cached_planes, 0, sizeof(s->cached_planes));
    s->timer = timer_pool_create(p->ra_ctx->ra);

    return true;
}

// The queue dropped this entry. Release the mapping if the entry owns it.
static void slot_release_owner(struct mppl_video *p, struct hwdec_slot *s,
                               struct mp_image *owner)
{
    if (s->owner == owner)
        slot_unmap(p, s);
}

static void slot_uninit(struct mppl_video *p, struct hwdec_slot *s)
{
    slot_unmap(p, s);
    s->cached_planes_valid = false;
    memset(s->cached_planes, 0, sizeof(s->cached_planes));
    ra_hwdec_mapper_free(&s->mapper);
    timer_pool_destroy(s->timer);
    s->timer = NULL;
}

// Fill `frame->num_planes` and per-plane component_mapping from an
// hwdec-mapped imgfmt description.
static void setup_hwdec_plane_mapping(struct pl_frame *frame,
                                      const struct mp_imgfmt_desc *desc)
{
    frame->num_planes = desc->num_planes;
    for (int n = 0; n < frame->num_planes; n++) {
        struct pl_plane *plane = &frame->planes[n];
        int *map = plane->component_mapping;
        for (int c = 0; c < mp_imgfmt_desc_get_num_comps(desc); c++) {
            if (desc->comps[c].plane != n)
                continue;
            // Sort by component offset
            uint8_t offset = desc->comps[c].offset;
            int index = plane->components++;
            while (index > 0 && desc->comps[map[index - 1]].offset > offset) {
                map[index] = map[index - 1];
                index--;
            }
            map[index] = c;
        }
    }
}

static bool slot_acquire(struct mppl_video *p, struct hwdec_slot *s,
                         struct mp_image *owner, struct mp_image *mpi,
                         struct pl_frame *frame)
{
    if (s->owner != owner) {
        // With one frame per role acquired at a time the previous owner is
        // not in use and can be evicted. Interlaced sources would break this
        // (prev and next are acquired alongside the image), see hwdec_slot.
        if (s->acquired) {
            MP_ERR(p, "Hardware frame of this role is still in use.\n");
            return false;
        }
        slot_unmap(p, s);

        stats_time_start(p->stats, "hwdec-map");
        timer_pool_start(s->timer);
        int ret = ra_hwdec_mapper_map(s->mapper, mpi);
        timer_pool_stop(s->timer);
        stats_time_end(p->stats, "hwdec-map");
        if (ret < 0) {
            MP_ERR(p, "Mapping hardware decoded surface failed.\n");
            return false;
        }
        s->perf = timer_pool_measure(s->timer);
        s->owner = owner;
    }

    if (ra_hwdec_mapper_begin_access(s->mapper) < 0)
        return false;
    // Set before handing out textures so that the release libplacebo issues
    // after a failed acquire ends the access again.
    s->acquired = true;

    s->cached_planes_valid = false;
    memset(s->cached_planes, 0, sizeof(s->cached_planes));
    for (int n = 0; n < frame->num_planes; n++) {
        if (!s->tex[n])
            s->tex[n] = gpu_ctx_wrap_ra_tex(p->gpu, s->mapper->ra, s->mapper->tex[n]);
        if (!s->tex[n]) {
            MP_ERR(p, "Failed mapping hwdec frame? Open a bug!\n");
            return false;
        }
        frame->planes[n].texture = s->tex[n];
        if (n < MP_ARRAY_SIZE(s->cached_planes)) {
            s->cached_planes[n] = (struct hwdec_plane_cache){
                .format   = s->tex[n]->params.format,
                .w        = s->tex[n]->params.w,
                .h        = s->tex[n]->params.h,
                .storable = s->tex[n]->params.storable,
                .blit_dst = s->tex[n]->params.blit_dst,
            };
        }
    }
    s->cached_planes_valid = true;

    return true;
}

static void slot_release(struct hwdec_slot *s)
{
    if (!s->acquired)
        return;
    ra_hwdec_mapper_end_access(s->mapper);
    s->acquired = false;
}

static bool hwdec_acquire(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *mpi = frame->user_data;
    struct frame_priv *fp = mpi->priv;
    struct mppl_video *p = fp->p;
    return slot_reconfig(p, &p->hwdec, fp->hwdec, &mpi->params) &&
           slot_acquire(p, &p->hwdec, mpi, mpi, frame);
}

static void hwdec_release(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *mpi = frame->user_data;
    struct frame_priv *fp = mpi->priv;
    struct mppl_video *p = fp->p;
    slot_release(&p->hwdec);
}

static bool hwdec_acquire_el(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *bl_mpi = frame->user_data;
    struct mp_image *el_mpi = bl_mpi->enhancement_layer;
    struct frame_priv *fp = bl_mpi->priv;
    struct mppl_video *p = fp->p;
    // The EL image belongs to the BL queue entry, which therefore owns the slot.
    return slot_reconfig(p, &p->el_hwdec, fp->el_hwdec, &el_mpi->params) &&
           slot_acquire(p, &p->el_hwdec, bl_mpi, el_mpi, frame);
}

static void hwdec_release_el(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *bl_mpi = frame->user_data;
    struct frame_priv *fp = bl_mpi->priv;
    struct mppl_video *p = fp->p;
    slot_release(&p->el_hwdec);
}

static bool format_supported(struct mppl_video *p, int format, bool use_uint)
{
    struct pl_bit_encoding bits;
    struct pl_plane_data data[4] = {0};
    int planes = plane_data_from_imgfmt(data, &bits, format, use_uint);
    if (!planes)
        return false;

    for (int i = 0; i < planes; i++) {
        if (!pl_plane_find_fmt(p->gpu, NULL, &data[i]))
            return false;
    }

    return true;
}

// Effective reference white luminance in nits to assume for SDR content.
static float get_ref_luma(struct mppl_video *p)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    if (opts->hdr_reference_white)
        return opts->hdr_reference_white;

    // auto: follow the system reference white, if available
    return p->display_ref_luma;
}

// The sRGB EOTF is a pure gamma 2.2 function. See reference display in
// IEC 61966-2-1-1999.
static enum pl_color_transfer get_srgb_input_trc(struct mppl_video *p, pl_icc_object icc)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    // The display profile delinearizes with its own curve, match it.
    if (opts->treat_srgb_as_power22 & 4 && icc && icc->csp.transfer == PL_COLOR_TRC_SRGB)
        return PL_COLOR_TRC_SRGB;

    return opts->treat_srgb_as_power22 & 1 ? PL_COLOR_TRC_GAMMA22 : PL_COLOR_TRC_SRGB;
}

static bool use_ref_luma(const struct pl_color_space *csp, const struct pl_color_space *target_csp)
{
    if (!pl_color_transfer_is_hdr(csp->transfer))
        return true;
    if (csp->transfer == PL_COLOR_TRC_SCRGB && target_csp && !pl_color_transfer_is_hdr(target_csp->transfer))
        return true;
    return false;
}

static bool upload_planes_sw(struct mppl_video *p, pl_gpu gpu, struct mp_image *mpi,
                             struct pl_frame *frame, pl_tex tex[4])
{
    struct pl_plane_data data[4] = {0};

    // At this point, we know that the format is supported, query_format()
    // makes sure of that. Just check if we should use UINT as a fallback.
    bool use_uint = !format_supported(p, mpi->imgfmt, false);
    int planes = plane_data_from_imgfmt(data, &frame->repr.bits, mpi->imgfmt,
                                        use_uint);
    if (!planes)
        return false;

    frame->num_planes = planes;
    for (int n = 0; n < planes; n++) {
        struct pl_plane *plane = &frame->planes[n];
        data[n].width = mp_image_plane_w(mpi, n);
        data[n].height = mp_image_plane_h(mpi, n);
        if (mpi->stride[n] < 0) {
            data[n].pixels = mpi->planes[n] + (data[n].height - 1) * mpi->stride[n];
            data[n].row_stride = -mpi->stride[n];
            plane->flipped = true;
        } else {
            data[n].pixels = mpi->planes[n];
            data[n].row_stride = mpi->stride[n];
        }

        pl_buf buf = get_dr_buf(p, data[n].pixels);
        if (buf) {
            data[n].buf = buf;
            data[n].buf_offset = (uint8_t *) data[n].pixels - buf->data;
            data[n].pixels = NULL;
        }
        // Keep the image alive until it's fully read.
        if (gpu->limits.callbacks) {
            data[n].callback = talloc_free;
            data[n].priv = mp_image_new_ref(mpi);
        }

        if (!pl_upload_plane(gpu, plane, &tex[n], &data[n])) {
            talloc_free(data[n].priv);
            return false;
        }

        // Without async callback support, we have to poll...
        if (!gpu->limits.callbacks && data[n].buf)
            while (pl_buf_poll(gpu, data[n].buf, UINT64_MAX));
    }

    return true;
}

static struct pl_icc_profile get_image_profile(struct mppl_video *p, const struct mp_image *mpi)
{
    if (!p->use_embedded_icc || !mpi->icc_profile)
        return (struct pl_icc_profile){0};

    struct pl_icc_profile profile = {
        .data = mpi->icc_profile->data,
        .len = mpi->icc_profile->size,
    };

    // Compute a unique signature for any attached ICC profile. Wasteful in
    // theory if the ICC profile is the same for multiple frames, but in
    // practice ICC profiles are overwhelmingly going to be attached to
    // still images so it shouldn't matter.
    pl_icc_profile_compute_signature(&profile);
    return profile;
}

static pl_icc_object get_image_icc(struct mppl_video *p, const struct pl_icc_profile *profile)
{
    if (profile->signature != p->image_icc_signature) {
        pl_icc_update(p->pllog, &p->image_icc, profile, NULL);
        p->image_icc_signature = profile->signature;
    }
    return p->image_icc;
}

static bool image_icc_srgb(struct mppl_video *p, const struct mp_image *mpi)
{
    struct pl_icc_profile profile = get_image_profile(p, mpi);
    pl_icc_object icc = get_image_icc(p, &profile);
    return icc && icc->csp.transfer == PL_COLOR_TRC_SRGB;
}

static struct pl_color_space get_image_csp(struct mppl_video *p, const struct mp_image *mpi)
{
    struct pl_color_space csp = mpi->params.color;
    struct pl_icc_profile profile = get_image_profile(p, mpi);
    pl_icc_object icc = get_image_icc(p, &profile);
    if (icc) {
        csp.primaries = icc->containing_primaries;
        if (icc->csp.transfer)
            csp.transfer = icc->csp.transfer;
    }
    return csp;
}

static bool map_frame(pl_gpu gpu, pl_tex *tex, const struct pl_source_frame *src,
                      struct pl_frame *frame)
{
    struct mp_image *mpi = src->frame_data;
    struct mp_image_params par = mpi->params;
    struct frame_priv *fp = mpi->priv;
    struct mppl_video *p = fp->p;

    fp->hwdec = ra_hwdec_get(&p->hwdec_ctx, mpi->imgfmt);
    if (fp->hwdec) {
        // Note: We don't actually need the mapper to map the frame yet, we
        // only reconfig the mapper here (potentially creating it) to access
        // `dst_params`. In practice, though, this should not matter unless the
        // image format changes mid-stream.
        if (!slot_reconfig(p, &p->hwdec, fp->hwdec, &mpi->params)) {
            talloc_free(mpi);
            return false;
        }

        par = p->hwdec.mapper->dst_params;
    }

    mp_image_params_guess_csp(&par);

    *frame = (struct pl_frame) {
        .color = par.color,
        .repr = par.repr,
        .profile = get_image_profile(p, mpi),
        .rotation = par.rotate / 90,
        .user_data = mpi,
    };

    float ref_luma;
    if (!pl_color_transfer_is_hdr(frame->color.transfer) && (ref_luma = get_ref_luma(p)))
        frame->color.hdr.max_luma = ref_luma;

    if (frame->color.transfer == PL_COLOR_TRC_SRGB)
        frame->color.transfer = p->srgb_input_trc;

    if (fp->hwdec) {
        p->sw_upload_perf.count = 0;

        struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(par.imgfmt);
        frame->acquire = hwdec_acquire;
        frame->release = hwdec_release;
        setup_hwdec_plane_mapping(frame, &desc);
    } else { // swdec
        p->hwdec.perf.count = 0;

        if (!p->sw_upload_timer)
            p->sw_upload_timer = timer_pool_create(p->ra_ctx->ra);

        stats_time_start(p->stats, "swdec-upload");
        timer_pool_start(p->sw_upload_timer);
        bool ok = upload_planes_sw(p, gpu, mpi, frame, tex);
        timer_pool_stop(p->sw_upload_timer);
        stats_time_end(p->stats, "swdec-upload");
        if (!ok) {
            MP_ERR(p, "Failed uploading frame!\n");
            talloc_free(mpi);
            return false;
        }
        p->sw_upload_perf = timer_pool_measure(p->sw_upload_timer);
    }

    // Update chroma location, must be done after initializing planes
    pl_frame_set_chroma_location(frame, par.chroma_location);

    if (mpi->enhancement_layer) {
        struct mp_image *el = mpi->enhancement_layer;
        fp->el_hwdec = ra_hwdec_get(&p->hwdec_ctx, el->imgfmt);

        struct mp_image_params el_par = el->params;
        bool el_ok = true;
        if (fp->el_hwdec) {
            if (slot_reconfig(p, &p->el_hwdec, fp->el_hwdec, &el->params)) {
                el_par = p->el_hwdec.mapper->dst_params;
            } else {
                fp->el_hwdec = NULL;
                el_ok = false;
            }
        }
        mp_image_params_guess_csp(&el_par);

        fp->el_frame = (struct pl_frame) {
            .color = el_par.color,
            .repr  = el_par.repr,
            .user_data = mpi, // BL mpi
        };

        if (el_ok && fp->el_hwdec) {
            struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(el_par.imgfmt);
            fp->el_frame.acquire = hwdec_acquire_el;
            fp->el_frame.release = hwdec_release_el;
            setup_hwdec_plane_mapping(&fp->el_frame, &desc);
        } else if (el_ok) {
            el_ok = upload_planes_sw(p, gpu, el, &fp->el_frame, fp->el_tex);
        }

        if (el_ok) {
            pl_frame_set_chroma_location(&fp->el_frame, el_par.chroma_location);
            frame->enhancement_layer = &fp->el_frame;
        } else {
            MP_WARN(p, "Failed setting up enhancement layer; "
                    "rendering base layer only.\n");
        }
    }

    if (mpi->film_grain)
        pl_film_grain_from_av(&frame->film_grain, (AVFilmGrainParams *) mpi->film_grain->data);

    // Update LUT attached to this frame
    if (!bg_warmup_active(p))
        update_lut(p, &p->next_opts->image_lut);
    frame->lut = p->next_opts->image_lut.lut;
    frame->lut_type = p->next_opts->image_lut.type;
    return true;
}

static void unmap_frame(pl_gpu gpu, struct pl_frame *frame,
                        const struct pl_source_frame *src)
{
    struct mp_image *mpi = src->frame_data;
    struct frame_priv *fp = mpi->priv;
    struct mppl_video *p = fp->p;
    for (int i = 0; i < MP_ARRAY_SIZE(fp->subs.entries); i++) {
        pl_tex tex = fp->subs.entries[i].tex;
        if (tex)
            MP_TARRAY_APPEND(p, p->sub_tex, p->num_sub_tex, tex);
        if (fp->subs.entries[i].alpha_tex)
            pl_tex_destroy(gpu, &fp->subs.entries[i].alpha_tex);
    }
    for (int i = 0; i < MP_ARRAY_SIZE(fp->el_tex); i++) {
        if (fp->el_tex[i])
            pl_tex_destroy(gpu, &fp->el_tex[i]);
    }
    slot_release_owner(p, &p->hwdec, mpi);
    slot_release_owner(p, &p->el_hwdec, mpi);
    talloc_free(mpi);
}

static void discard_frame(const struct pl_source_frame *src)
{
    struct mp_image *mpi = src->frame_data;
    talloc_free(mpi);
}

static void info_callback(void *priv, const struct pl_render_info *info)
{
    struct mppl_video *p = priv;
    if (info->index >= VO_PASS_PERF_MAX)
        return; // silently ignore clipped passes, whatever

    struct frame_info *frame;
    switch (info->stage) {
    case PL_RENDER_STAGE_FRAME: frame = &p->perf_fresh; break;
    case PL_RENDER_STAGE_BLEND: frame = &p->perf_redraw; break;
#if PL_API_VER >= 391
    case PL_RENDER_STAGE_MOTION: frame = &p->perf_motion; break;
#endif
    default: return;
    }

    // The motion estimation of a frame runs after its own passes.
    if (frame == &p->perf_fresh && !info->index)
        p->perf_motion.count = 0;

    frame->count = info->index + 1;
    pl_dispatch_info_move(&frame->info[info->index], info->pass);
}

static void fnv1a_bytes(uint64_t *h, const void *data, size_t len)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < len; i++) {
        *h ^= p[i];
        *h *= 1099511628211ULL;
    }
}

static void fnv1a_u64(uint64_t *h, uint64_t v)
{
    fnv1a_bytes(h, &v, sizeof(v));
}

static void fnv1a_f32(uint64_t *h, float f)
{
    uint32_t bits = 0;
    if (f != 0.0f) // normalize -0.0f to +0.0f
        memcpy(&bits, &f, sizeof(bits));
    fnv1a_u64(h, bits);
}

static void fnv1a_filter(uint64_t *h, const struct pl_filter_config *f)
{
    if (!f) {
        fnv1a_u64(h, 0);
        return;
    }
    fnv1a_u64(h, 1);
    fnv1a_u64(h, (uintptr_t)f->kernel);
    fnv1a_u64(h, (uintptr_t)f->window);
    fnv1a_f32(h, f->radius);
    fnv1a_f32(h, f->clamp);
    fnv1a_f32(h, f->blur);
    fnv1a_f32(h, f->taper);
    fnv1a_u64(h, f->polar ? 1 : 0);
    fnv1a_u64(h, f->antiring > 0.0f ? 1 : 0);
    for (int i = 0; i < PL_FILTER_MAX_PARAMS; i++) {
        fnv1a_f32(h, f->params[i]);
        fnv1a_f32(h, f->wparams[i]);
    }
}

static bool bg_filter_is_heavy(const struct pl_filter_config *f)
{
    return f && f != &pl_filter_bilinear && f != &pl_filter_nearest;
}

static bool needs_async_warmup(const struct pl_render_params *params)
{
    if (params->num_hooks > 0)
        return true;
    if (bg_filter_is_heavy(params->upscaler) ||
        bg_filter_is_heavy(params->downscaler) ||
        bg_filter_is_heavy(params->plane_upscaler))
        return true;
    if (params->deband_params || params->error_diffusion || params->peak_detect_params)
        return true;
    return false;
}

static const enum pl_hook_stage fallback_skip_hook_stages =
    PL_HOOK_LUMA_INPUT | PL_HOOK_CHROMA_INPUT | PL_HOOK_CHROMA_SCALED |
    PL_HOOK_PRE_KERNEL | PL_HOOK_POST_KERNEL | PL_HOOK_SCALED;

static const struct pl_hook *find_fallback_hook(struct mppl_video *p,
                                                const struct pl_hook *h)
{
    if (!h)
        return NULL;
#if HAVE_COCOA
    if (h == &p->mac_edr_hook_inst)
        return h;
#endif
    for (int i = 0; i < p->num_user_hooks; i++) {
        if (p->user_hooks[i].hook == h)
            return p->user_hooks[i].fallback_hook;
    }
    return NULL;
}

static void bg_make_fallback_params(struct mppl_video *p,
                                    struct pl_render_params *params)
{
    params->upscaler = &pl_filter_bilinear;
    params->downscaler = &pl_filter_bilinear;
    params->plane_upscaler = &pl_filter_bilinear;
    params->frame_mixer = NULL;
#if PL_API_VER >= 418
    params->frame_interp_params = NULL;
#endif
    params->sigmoid_params = NULL;
    params->disable_linear_scaling = true;
    params->skip_anti_aliasing = true;
    params->skip_caching_single_frame = true;
    params->preserve_mixing_cache = false;
    params->deband_params = NULL;
    params->peak_detect_params = NULL;
    params->dither_params = NULL;
    params->error_diffusion = NULL;
    params->info_callback = NULL;
    params->info_priv = NULL;
    // Preserve lightweight tone/post hooks (e.g. PL_HOOK_MAIN ShadowLift and
    // PL_HOOK_PRE_OUTPUT mac_edr_hook) via independent fallback_hook instances
    // so fallback_rr never shares mutable pl_hook state with the background
    // warm-up worker AND never flashes dark/flat on cold warm-ups.
    if (params->num_hooks > 0) {
        int kept = 0;
        MP_TARRAY_GROW(p, p->fallback_hooks, params->num_hooks);
        for (int i = 0; i < params->num_hooks; i++) {
            const struct pl_hook *fh = find_fallback_hook(p, params->hooks[i]);
            if (fh)
                p->fallback_hooks[kept++] = fh;
        }
        params->hooks = kept ? p->fallback_hooks : NULL;
        params->num_hooks = kept;
    } else {
        params->hooks = NULL;
        params->num_hooks = 0;
    }
}

static bool bg_resolve_plane_desc(const struct pl_frame *frame,
                                  const struct hwdec_slot *slot,
                                  const struct mp_image *mpi, int n,
                                  struct hwdec_plane_cache *out)
{
    pl_tex tex = frame->planes[n].texture;
    if (!tex && slot && slot->mapper && n < MP_ARRAY_SIZE(slot->tex) &&
        slot->tex[n] && mpi &&
        mp_image_params_static_equal(&mpi->params, &slot->mapper->src_params))
    {
        tex = slot->tex[n];
    }
    if (tex && tex->params.format && tex->params.w > 0 && tex->params.h > 0) {
        *out = (struct hwdec_plane_cache){
            .format   = tex->params.format,
            .w        = tex->params.w,
            .h        = tex->params.h,
            .storable = tex->params.storable,
            .blit_dst = tex->params.blit_dst,
        };
        return true;
    }
    // After a seek (VOCTRL_RESET -> slot_unmap()), slot->tex[] is NULL until
    // lazy hwdec_acquire() runs, even though the mapper's plane formats are
    // unchanged. Use the cached descriptors so bg_compute_pipeline_key() hits
    // bg_warmed_keys[] on post-seek Frame 1 without touching fallback_rr.
    if (slot && slot->mapper && slot->cached_planes_valid &&
        n < MP_ARRAY_SIZE(slot->cached_planes) &&
        slot->cached_planes[n].format &&
        slot->cached_planes[n].w > 0 && slot->cached_planes[n].h > 0 &&
        mpi && mp_image_params_static_equal(&mpi->params, &slot->mapper->src_params))
    {
        *out = slot->cached_planes[n];
        return true;
    }
    return false;
}

static bool bg_warmed_contains(struct mppl_video *p, uint64_t key)
{
    for (int i = 0; i < p->bg_warmed_count; i++) {
        if (p->bg_warmed_keys[i] == key) {
            if (i > 0) {
                memmove(&p->bg_warmed_keys[1], &p->bg_warmed_keys[0],
                        i * sizeof(p->bg_warmed_keys[0]));
                p->bg_warmed_keys[0] = key;
            }
            return true;
        }
    }
    return false;
}

static void bg_warmed_insert(struct mppl_video *p, uint64_t key)
{
    if (!key)
        return;
    if (bg_warmed_contains(p, key))
        return;
    int max_entries = MP_ARRAY_SIZE(p->bg_warmed_keys);
    int move = MPMIN(p->bg_warmed_count, max_entries - 1);
    if (move > 0) {
        memmove(&p->bg_warmed_keys[1], &p->bg_warmed_keys[0],
                move * sizeof(p->bg_warmed_keys[0]));
    }
    p->bg_warmed_keys[0] = key;
    if (p->bg_warmed_count < max_entries)
        p->bg_warmed_count++;
}

static void bg_warmup_job_clear(struct bg_warmup_job *job)
{
#if HAVE_COCOA
    pl_dispatch_destroy(&job->warmed_edr_osd_dp);
    pl_renderer_destroy(&job->warmed_edr_osd_rr);
#endif
    talloc_free(job->src.profile_copy);
    talloc_free(job->el.profile_copy);
    talloc_free(job->hooks);
    *job = (struct bg_warmup_job){0};
}

static bool bg_warmup_active(struct mppl_video *p)
{
    mp_mutex_lock(&p->bg_lock);
    bool active = p->bg_state == BG_WARMUP_RUNNING;
    mp_mutex_unlock(&p->bg_lock);
    return active;
}

static bool bg_warmup_poll(struct mppl_video *p)
{
    mp_mutex_lock(&p->bg_lock);
    if (p->bg_state == BG_WARMUP_DONE) {
        uint64_t key = p->bg_job.key;
        bool ok = p->bg_last_ok;
        int64_t dur_ns = p->bg_last_dur_ns;
#if HAVE_COCOA
        uint64_t edr_osd_key = p->bg_job.warm_edr_osd_video ? p->bg_job.edr_osd_video_key : 0;
        pl_renderer warmed_osd_rr = p->bg_job.warmed_edr_osd_rr;
        pl_dispatch warmed_osd_dp = p->bg_job.warmed_edr_osd_dp;
        p->bg_job.warmed_edr_osd_rr = NULL;
        p->bg_job.warmed_edr_osd_dp = NULL;
#endif
        bg_warmup_job_clear(&p->bg_job);
        p->bg_state = BG_WARMUP_IDLE;
        mp_mutex_unlock(&p->bg_lock);

        bg_warmed_insert(p, key);
        p->last_render_used_fallback = false;
#if HAVE_COCOA
        if (edr_osd_key)
            bg_warmed_insert(p, edr_osd_key);
        if (warmed_osd_rr) {
            if (!p->edr_osd_rr)
                p->edr_osd_rr = warmed_osd_rr;
            else
                pl_renderer_destroy(&warmed_osd_rr);
        }
        if (warmed_osd_dp) {
            if (!p->edr_osd_dp)
                p->edr_osd_dp = warmed_osd_dp;
            else
                pl_dispatch_destroy(&warmed_osd_dp);
        }
        if (p->edr_osd_rr && p->edr_osd_dp)
            p->edr_osd_warmed = true;
#endif
        if (ok) {
            MP_VERBOSE(p, "Async shader warm-up completed in %.1f ms (key %016" PRIx64 ").\n",
                       MP_TIME_NS_TO_MS(dur_ns), key);
        } else {
            MP_WARN(p, "Async shader warm-up failed after %.1f ms; resuming primary renderer.\n",
                    MP_TIME_NS_TO_MS(dur_ns));
        }

        if (p->bg_pending_opts_update) {
            p->bg_pending_opts_update = false;
            mppl_video_reload_options(p);
            if (p->ra_ctx && p->ra_ctx->vo)
                mppl_video_configure_queue(p, p->ra_ctx->vo);
        }
        return false;
    }
    bool running = p->bg_state == BG_WARMUP_RUNNING;
    mp_mutex_unlock(&p->bg_lock);
    return running;
}

static void bg_warmup_wait(struct mppl_video *p)
{
    mp_mutex_lock(&p->bg_lock);
    while (p->bg_state == BG_WARMUP_RUNNING)
        mp_cond_wait(&p->bg_done_cond, &p->bg_lock);
    mp_mutex_unlock(&p->bg_lock);
    bg_warmup_poll(p);
}

static bool bg_hash_frame_planes(uint64_t *h, const struct pl_frame *frame,
                                 const struct hwdec_slot *slot,
                                 const struct mp_image *mpi)
{
    fnv1a_u64(h, frame->num_planes);
    for (int i = 0; i < frame->num_planes; i++) {
        struct hwdec_plane_cache pd;
        if (!bg_resolve_plane_desc(frame, slot, mpi, i, &pd))
            return false;
        fnv1a_u64(h, (uintptr_t)pd.format);
        fnv1a_u64(h, pd.w);
        fnv1a_u64(h, pd.h);
        fnv1a_u64(h, pd.storable ? 1 : 0);
        fnv1a_u64(h, frame->planes[i].components);
        for (int c = 0; c < 4; c++)
            fnv1a_u64(h, (uint64_t)(int64_t)frame->planes[i].component_mapping[c]);
        fnv1a_u64(h, frame->planes[i].flipped ? 1 : 0);
        fnv1a_u64(h, frame->planes[i].address_mode);
    }
    fnv1a_u64(h, frame->repr.sys);
    fnv1a_u64(h, frame->repr.levels);
    fnv1a_u64(h, frame->repr.alpha);
    fnv1a_u64(h, frame->repr.bits.sample_depth);
    fnv1a_u64(h, frame->repr.bits.color_depth);
    fnv1a_u64(h, frame->repr.bits.bit_shift);
    fnv1a_u64(h, frame->repr.dovi ? 1 : 0);
    fnv1a_u64(h, frame->color.primaries);
    fnv1a_u64(h, frame->color.transfer);
    fnv1a_u64(h, pl_color_transfer_is_hdr(frame->color.transfer) ? 1 : 0);
    fnv1a_u64(h, frame->rotation);
    fnv1a_u64(h, frame->icc ? 1 : 0);
    fnv1a_u64(h, frame->profile.signature);
    fnv1a_u64(h, frame->lut ? 1 : 0);
    fnv1a_u64(h, frame->lut_type);
    fnv1a_u64(h, frame->film_grain.type);
    fnv1a_u64(h, (uint64_t)lrintf(fabsf(pl_rect_w(frame->crop))));
    fnv1a_u64(h, (uint64_t)lrintf(fabsf(pl_rect_h(frame->crop))));
    return true;
}

static int bg_scale_regime(float ratio)
{
    if (ratio <= 0.5005f)
        return 0; // <= 0.5x (4:2:0 chroma not upscaled)
    if (ratio < 0.999f)
        return 1; // downscale (SSimDownscaler)
    if (ratio <= 1.001f)
        return 2; // 1:1 bypass
    if (ratio <= 1.400f)
        return 3; // mild upscale (SSimSuperRes)
    return 4;     // strong upscale (ArtCNN / FSRCNNX)
}

static bool bg_compute_pipeline_key(struct mppl_video *p,
                                    const struct pl_frame *src,
                                    const struct pl_frame *target,
                                    const struct pl_render_params *params,
                                    pl_fmt dst_fmt, bool dst_storable,
                                    bool dst_renderable, bool dst_flipped,
                                    struct pl_bit_encoding dst_bits,
                                    bool edr_use_hook, bool mix_two,
                                    uint64_t *out_key)
{
    if (!src || !target || !dst_fmt)
        return false;

    uint64_t h = 14695981039346656037ULL;
    const struct mp_image *mpi = src->user_data;
    if (!bg_hash_frame_planes(&h, src, &p->hwdec, mpi))
        return false;

    fnv1a_u64(&h, src->enhancement_layer ? 1 : 0);
    if (src->enhancement_layer) {
        const struct mp_image *el_mpi = mpi ? mpi->enhancement_layer : NULL;
        if (!bg_hash_frame_planes(&h, src->enhancement_layer, &p->el_hwdec, el_mpi))
            return false;
    }

    fnv1a_u64(&h, (uintptr_t)dst_fmt);
    fnv1a_u64(&h, dst_storable ? 1 : 0);
    fnv1a_u64(&h, dst_renderable ? 1 : 0);
    fnv1a_u64(&h, dst_flipped ? 1 : 0);
    fnv1a_u64(&h, target->repr.sys);
    fnv1a_u64(&h, target->repr.levels);
    fnv1a_u64(&h, target->repr.alpha);
    fnv1a_u64(&h, dst_bits.sample_depth);
    fnv1a_u64(&h, dst_bits.color_depth);
    fnv1a_u64(&h, dst_bits.bit_shift);
    fnv1a_u64(&h, target->color.primaries);
    fnv1a_u64(&h, target->color.transfer);
    fnv1a_u64(&h, target->rotation);
    fnv1a_u64(&h, target->icc ? 1 : 0);
    fnv1a_u64(&h, target->lut ? 1 : 0);
    fnv1a_u64(&h, target->lut_type);
    // Hash shader-recompilation scale regimes instead of exact pixel target->crop
    // so ordinary window resizes inside the same WHEN regime never miss cache.
    float src_w = MPMAX(1.0f, fabsf(pl_rect_w(src->crop)));
    float src_h = MPMAX(1.0f, fabsf(pl_rect_h(src->crop)));
    float dst_w = fabsf(pl_rect_w(target->crop));
    float dst_h = fabsf(pl_rect_h(target->crop));
    fnv1a_u64(&h, (uint64_t)bg_scale_regime(dst_w / src_w));
    fnv1a_u64(&h, (uint64_t)bg_scale_regime(dst_h / src_h));
    fnv1a_u64(&h, (dst_w * dst_h > src_w * src_h) ? 1 : 0);
    fnv1a_u64(&h, edr_use_hook ? 1 : 0);
    fnv1a_u64(&h, mix_two ? 1 : 0);

    fnv1a_filter(&h, params->upscaler);
    fnv1a_filter(&h, params->downscaler);
    fnv1a_filter(&h, params->plane_upscaler);
    fnv1a_filter(&h, params->frame_mixer);
    fnv1a_u64(&h, params->skip_anti_aliasing ? 1 : 0);
    fnv1a_u64(&h, params->disable_linear_scaling ? 1 : 0);
    fnv1a_u64(&h, params->disable_builtin_scalers ? 1 : 0);
    fnv1a_u64(&h, params->correct_subpixel_offsets ? 1 : 0);
    fnv1a_u64(&h, params->skip_caching_single_frame ? 1 : 0);
    fnv1a_u64(&h, params->disable_fbos ? 1 : 0);
    fnv1a_u64(&h, params->force_low_bit_depth_fbos ? 1 : 0);
    fnv1a_u64(&h, params->dynamic_constants ? 1 : 0);
    fnv1a_u64(&h, params->deband_params ? (uint64_t)(params->deband_params->iterations + 1) : 0);
    fnv1a_u64(&h, params->sigmoid_params ? 1 : 0);
    fnv1a_u64(&h, params->peak_detect_params ? (params->peak_detect_params->allow_delayed ? 2 : 1) : 0);
    if (params->dither_params) {
        fnv1a_u64(&h, 1);
        fnv1a_u64(&h, params->dither_params->method);
        fnv1a_u64(&h, params->dither_params->lut_size);
        fnv1a_u64(&h, params->dither_params->temporal ? 1 : 0);
    } else {
        fnv1a_u64(&h, 0);
    }
    fnv1a_u64(&h, (uintptr_t)params->error_diffusion);
    if (params->color_map_params) {
        fnv1a_u64(&h, 1);
        fnv1a_u64(&h, (uintptr_t)params->color_map_params->tone_mapping_function);
        fnv1a_u64(&h, (uintptr_t)params->color_map_params->gamut_mapping);
        fnv1a_u64(&h, params->color_map_params->inverse_tone_mapping ? 1 : 0);
        fnv1a_u64(&h, params->color_map_params->contrast_recovery > 0.0f ? 1 : 0);
        fnv1a_u64(&h, params->color_map_params->visualize_lut ? 1 : 0);
    } else {
        fnv1a_u64(&h, 0);
    }
    fnv1a_u64(&h, params->lut ? 1 : 0);
    fnv1a_u64(&h, params->lut_type);
    fnv1a_u64(&h, params->distort_params ? 1 : 0);
    fnv1a_u64(&h, params->blend_params ? 1 : 0);
    fnv1a_u64(&h, params->deinterlace_params ? (uint64_t)(params->deinterlace_params->algo + 1) : 0);
#if PL_API_VER >= 418
    if (params->frame_interp_params) {
        fnv1a_u64(&h, 1);
        fnv1a_u64(&h, params->frame_interp_params->algo);
    } else {
        fnv1a_u64(&h, 0);
    }
#endif
    fnv1a_u64(&h, params->corner_rounding > 0.0f ? 1 : 0);
    fnv1a_u64(&h, params->num_hooks);
    for (int i = 0; i < params->num_hooks; i++) {
        if (params->hooks[i]) {
            fnv1a_u64(&h, params->hooks[i]->signature);
            fnv1a_u64(&h, params->hooks[i]->stages);
        }
    }

    *out_key = h ? h : 1;
    return true;
}

static bool bg_snapshot_frame(struct bg_frame_desc *dst,
                              const struct pl_frame *src,
                              const struct hwdec_slot *slot,
                              const struct mp_image *mpi)
{
    *dst = (struct bg_frame_desc){
        .num_planes = src->num_planes,
        .repr = src->repr,
        .color = src->color,
        .icc = src->icc,
        .profile = src->profile,
        .lut = src->lut,
        .lut_type = src->lut_type,
        .crop = src->crop,
        .rotation = src->rotation,
        .pixel_aspect_ratio = src->pixel_aspect_ratio,
        .film_grain = src->film_grain,
    };

    if (src->repr.dovi) {
        dst->dovi = *src->repr.dovi;
        dst->has_dovi = true;
        dst->repr.dovi = NULL; // bound on worker stack
    }

    if (src->profile.len > 0 && src->profile.data) {
        dst->profile_copy = talloc_memdup(NULL, (void *)src->profile.data, src->profile.len);
        if (!dst->profile_copy)
            return false;
        dst->profile.data = dst->profile_copy;
    } else {
        dst->profile.data = NULL;
        dst->profile.len = 0;
    }

    for (int i = 0; i < src->num_planes; i++) {
        struct hwdec_plane_cache pd;
        if (!bg_resolve_plane_desc(src, slot, mpi, i, &pd))
            return false;
        dst->planes[i] = (struct bg_plane_desc){
            .format = pd.format,
            .w = pd.w,
            .h = pd.h,
            .storable = pd.storable,
            .blit_dst = pd.blit_dst,
            .components = src->planes[i].components,
            .shift_x = src->planes[i].shift_x,
            .shift_y = src->planes[i].shift_y,
            .flipped = src->planes[i].flipped,
            .address_mode = src->planes[i].address_mode,
        };
        memcpy(dst->planes[i].component_mapping, src->planes[i].component_mapping,
               sizeof(dst->planes[i].component_mapping));
    }

    return true;
}

static const struct pl_filter_config *bg_copy_filter(struct mppl_video *p,
                                                     struct pl_filter_config *slot,
                                                     const struct pl_filter_config *f)
{
    if (!f)
        return NULL;
    // Preserve static built-in filter pointer addresses (libplacebo checks
    // pointer equality against pl_filter_bilinear/bicubic/nearest/oversample).
    for (int i = 0; i < SCALER_COUNT; i++) {
        if (f == &p->scalers[i].config) {
            *slot = *f;
            return slot;
        }
    }
    return f;
}

static bool bg_alloc_frame_texs(pl_gpu gpu, const struct bg_frame_desc *desc,
                                pl_tex texs[PL_MAX_PLANES],
                                struct pl_frame *out_frame)
{
    *out_frame = (struct pl_frame){
        .num_planes = desc->num_planes,
        .repr = desc->repr,
        .color = desc->color,
        .icc = desc->icc,
        .profile = desc->profile,
        .lut = desc->lut,
        .lut_type = desc->lut_type,
        .crop = desc->crop,
        .rotation = desc->rotation,
        .pixel_aspect_ratio = desc->pixel_aspect_ratio,
        .film_grain = desc->film_grain,
    };
    if (desc->has_dovi)
        out_frame->repr.dovi = &desc->dovi;

    for (int i = 0; i < desc->num_planes; i++) {
        const struct bg_plane_desc *pd = &desc->planes[i];
        texs[i] = pl_tex_create(gpu, pl_tex_params(
            .w = pd->w,
            .h = pd->h,
            .format = pd->format,
            .sampleable = true,
            .storable = pd->storable && !!(pd->format->caps & PL_FMT_CAP_STORABLE),
            .blit_dst = !!(pd->format->caps & PL_FMT_CAP_BLITTABLE),
        ));
        if (!texs[i])
            return false;
        if (texs[i]->params.blit_dst)
            pl_tex_clear(gpu, texs[i], (float[4]){0});
        out_frame->planes[i] = (struct pl_plane){
            .texture = texs[i],
            .address_mode = pd->address_mode,
            .flipped = pd->flipped,
            .components = pd->components,
            .shift_x = pd->shift_x,
            .shift_y = pd->shift_y,
        };
        memcpy(out_frame->planes[i].component_mapping, pd->component_mapping,
               sizeof(out_frame->planes[i].component_mapping));
    }
    return true;
}

static bool bg_warmup_run_job(struct mppl_video *p, struct bg_warmup_job *job)
{
    pl_gpu gpu = p->gpu;
    pl_tex src_tex[PL_MAX_PLANES] = {0};
    pl_tex el_tex[PL_MAX_PLANES] = {0};
    pl_tex dst_tex = NULL;
    bool ok = false;

    struct pl_frame src_frame = {0};
    struct pl_frame el_frame = {0};
    if (!bg_alloc_frame_texs(gpu, &job->src, src_tex, &src_frame))
        goto cleanup;

    if (job->has_el) {
        if (!bg_alloc_frame_texs(gpu, &job->el, el_tex, &el_frame))
            goto cleanup;
        src_frame.enhancement_layer = &el_frame;
    }

    const struct bg_plane_desc *dpd = &job->dst.planes[0];
    dst_tex = pl_tex_create(gpu, pl_tex_params(
        .w = dpd->w,
        .h = dpd->h,
        .format = dpd->format,
        .renderable = job->dst_renderable && !!(dpd->format->caps & PL_FMT_CAP_RENDERABLE),
        .storable = dpd->storable && !!(dpd->format->caps & PL_FMT_CAP_STORABLE),
        .sampleable = job->dst_sampleable && !!(dpd->format->caps & PL_FMT_CAP_SAMPLEABLE),
        .blit_dst = dpd->blit_dst && !!(dpd->format->caps & PL_FMT_CAP_BLITTABLE),
    ));
    if (!dst_tex)
        goto cleanup;

    struct pl_frame dst_frame = {
        .num_planes = 1,
        .planes[0] = {
            .texture = dst_tex,
            .components = dpd->components,
            .flipped = dpd->flipped,
        },
        .repr = job->dst.repr,
        .color = job->dst.color,
        .icc = job->dst.icc,
        .lut = job->dst.lut,
        .lut_type = job->dst.lut_type,
        .crop = job->dst.crop,
        .rotation = job->dst.rotation,
    };
    memcpy(dst_frame.planes[0].component_mapping, dpd->component_mapping,
           sizeof(dst_frame.planes[0].component_mapping));

    const struct pl_frame *frames[2] = { &src_frame, &src_frame };
    const uint64_t sigs[2] = { 0xB6000001ULL, 0xB6000002ULL };
    const double ts_one[1] = { 0.0 };
    const double ts_two[2] = { -0.1, 0.1 };
    struct pl_frame_mix mix = job->mix_two_frames ? (struct pl_frame_mix){
        .num_frames = 2,
        .frames = frames,
        .signatures = sigs,
        .timestamps = ts_two,
        .vsync_duration = 0.3,
    } : (struct pl_frame_mix){
        .num_frames = 1,
        .frames = frames,
        .signatures = sigs,
        .timestamps = ts_one,
        .vsync_duration = 0.25,
    };

    ok = pl_render_image_mix(p->rr, &mix, &dst_frame, &job->params);
#if HAVE_COCOA
    if (ok && job->warm_edr_osd && job->edr_vid_fmt) {
        if (job->warm_edr_osd_video) {
            pl_tex edr_vid_tex = pl_tex_create(gpu, pl_tex_params(
                .w = dpd->w,
                .h = dpd->h,
                .format = job->edr_vid_fmt,
                .sampleable = true,
                .renderable = true,
                .storable = !!(job->edr_vid_fmt->caps & PL_FMT_CAP_STORABLE),
                .blit_src = true,
                .blit_dst = true,
            ));
            if (edr_vid_tex) {
                struct pl_frame edr_vid_target = dst_frame;
                edr_vid_target.planes[0] = (struct pl_plane){
                    .texture = edr_vid_tex,
                    .components = 4,
                    .component_mapping = {0, 1, 2, 3},
                    .flipped = false,
                };
                edr_vid_target.repr.bits = (struct pl_bit_encoding){0};
                pl_render_image_mix(p->rr, &mix, &edr_vid_target, &job->params);
                pl_tex_destroy(gpu, &edr_vid_tex);
            }
        }
        if (job->warm_edr_osd_passes && job->edr_osd_fmt) {
            pl_renderer osd_rr = pl_renderer_create(p->pllog, gpu);
            pl_dispatch osd_dp = pl_dispatch_create(p->pllog, gpu);
            pl_tex d_vid = pl_tex_create(gpu, pl_tex_params(
                .w = 16, .h = 16, .format = job->edr_vid_fmt,
                .sampleable = true, .renderable = true,
                .blit_dst = !!(job->edr_vid_fmt->caps & PL_FMT_CAP_BLITTABLE),
            ));
            pl_tex d_osd = pl_tex_create(gpu, pl_tex_params(
                .w = 16, .h = 16, .format = job->edr_osd_fmt,
                .sampleable = true, .renderable = true,
                .blit_dst = !!(job->edr_osd_fmt->caps & PL_FMT_CAP_BLITTABLE),
            ));
            pl_tex d_dst = pl_tex_create(gpu, pl_tex_params(
                .w = 16, .h = 16, .format = dpd->format,
                .renderable = !!(dpd->format->caps & PL_FMT_CAP_RENDERABLE),
                .blit_dst = !!(dpd->format->caps & PL_FMT_CAP_BLITTABLE),
            ));
            pl_fmt bgra_fmt = p->osd_fmt[SUBBITMAP_BGRA];
            pl_fmt r8_fmt = p->osd_fmt[SUBBITMAP_LIBASS];
            pl_tex d_bgra = bgra_fmt ? pl_tex_create(gpu, pl_tex_params(
                .w = 16, .h = 16, .format = bgra_fmt,
                .sampleable = true,
                .blit_dst = !!(bgra_fmt->caps & PL_FMT_CAP_BLITTABLE),
            )) : NULL;
            pl_tex d_r8 = r8_fmt ? pl_tex_create(gpu, pl_tex_params(
                .w = 16, .h = 16, .format = r8_fmt,
                .sampleable = true,
                .blit_dst = !!(r8_fmt->caps & PL_FMT_CAP_BLITTABLE),
            )) : NULL;

            if (osd_rr && osd_dp && d_vid && d_osd && d_dst) {
                struct pl_overlay_part part = {
                    .src = {0, 0, 16, 16},
                    .dst = {0, 0, 16, 16},
                    .color = {1.0f, 1.0f, 1.0f, 1.0f},
                };
                struct pl_overlay ovs[2];
                int num_ovs = 0;
                if (d_r8) {
                    ovs[num_ovs++] = (struct pl_overlay){
                        .tex = d_r8,
                        .mode = PL_OVERLAY_MONOCHROME,
                        .repr = { .alpha = PL_ALPHA_INDEPENDENT },
                        .color = {
                            .primaries = PL_COLOR_PRIM_DISPLAY_P3,
                            .transfer = PL_COLOR_TRC_SRGB,
                            .hdr = { .max_luma = PL_COLOR_SDR_WHITE },
                        },
                        .parts = &part,
                        .num_parts = 1,
                        .coords = PL_OVERLAY_COORDS_DST_FRAME,
                    };
                }
                if (d_bgra) {
                    ovs[num_ovs++] = (struct pl_overlay){
                        .tex = d_bgra,
                        .mode = PL_OVERLAY_NORMAL,
                        .repr = { .alpha = PL_ALPHA_PREMULTIPLIED },
                        .color = {
                            .primaries = PL_COLOR_PRIM_DISPLAY_P3,
                            .transfer = PL_COLOR_TRC_SRGB,
                            .hdr = { .max_luma = PL_COLOR_SDR_WHITE },
                        },
                        .parts = &part,
                        .num_parts = 1,
                        .coords = PL_OVERLAY_COORDS_DST_FRAME,
                    };
                }
                struct pl_frame osd_target = {
                    .repr = pl_color_repr_rgb,
                    .num_planes = 1,
                    .planes[0] = {
                        .texture = d_osd,
                        .components = 4,
                        .component_mapping = {0, 1, 2, 3},
                    },
                    .color = {
                        .primaries = PL_COLOR_PRIM_BT_2020,
                        .transfer = PL_COLOR_TRC_GAMMA22,
                        .hdr = { .max_luma = PL_COLOR_SDR_WHITE },
                    },
                    .crop = {0, 0, 16, 16},
                    .overlays = ovs,
                    .num_overlays = num_ovs,
                };
                struct pl_render_params osd_params = pl_render_default_params;
                osd_params.background = PL_CLEAR_COLOR;
                osd_params.border = PL_CLEAR_COLOR;
                osd_params.background_transparency = 1.0f;
                osd_params.dither_params = NULL;
                osd_params.error_diffusion = NULL;
                osd_params.info_callback = NULL;
                pl_render_image(osd_rr, NULL, &osd_target, &osd_params);
                pl_renderer_flush_cache(osd_rr);
                mac_edr_dispatch_composite(osd_dp, gpu, d_vid, d_osd, d_dst,
                                           16, 16, 16, 16, false, PL_COLOR_SDR_WHITE);
                job->warmed_edr_osd_rr = osd_rr;
                job->warmed_edr_osd_dp = osd_dp;
                osd_rr = NULL;
                osd_dp = NULL;
            }
            pl_tex_destroy(gpu, &d_r8);
            pl_tex_destroy(gpu, &d_bgra);
            pl_tex_destroy(gpu, &d_dst);
            pl_tex_destroy(gpu, &d_osd);
            pl_tex_destroy(gpu, &d_vid);
            pl_dispatch_destroy(&osd_dp);
            pl_renderer_destroy(&osd_rr);
        }
    }
#endif
    // Drop the dummy frame from the frame-mix FBO cache and reset peak detect,
    // while keeping all compiled pl_pass shaders hot in p->rr's pl_dispatch.
    pl_renderer_flush_cache(p->rr);

cleanup:
    pl_tex_destroy(gpu, &dst_tex);
    for (int i = 0; i < PL_MAX_PLANES; i++) {
        pl_tex_destroy(gpu, &src_tex[i]);
        pl_tex_destroy(gpu, &el_tex[i]);
    }
    pl_gpu_flush(gpu);
    return ok;
}

static MP_THREAD_VOID bg_warmup_worker(void *arg)
{
    struct mppl_video *p = arg;
    mp_thread_set_name("vo/shader-warm");

    mp_mutex_lock(&p->bg_lock);
    while (!p->bg_shutdown) {
        while (!p->bg_shutdown && p->bg_state != BG_WARMUP_RUNNING)
            mp_cond_wait(&p->bg_cond, &p->bg_lock);
        if (p->bg_shutdown)
            break;
        mp_mutex_unlock(&p->bg_lock);

        int64_t t0 = mp_time_ns();
        bool ok = bg_warmup_run_job(p, &p->bg_job);
        int64_t t1 = mp_time_ns();

        mp_mutex_lock(&p->bg_lock);
        p->bg_last_ok = ok;
        p->bg_last_dur_ns = t1 - t0;
        p->bg_state = BG_WARMUP_DONE;
        mp_cond_broadcast(&p->bg_done_cond);
        bool notify = !p->bg_shutdown && p->ra_ctx && p->ra_ctx->vo;
        mp_mutex_unlock(&p->bg_lock);

        if (notify)
            vo_event(p->ra_ctx->vo, VO_EVENT_EXPOSE);

        mp_mutex_lock(&p->bg_lock);
    }
    mp_mutex_unlock(&p->bg_lock);
    MP_THREAD_RETURN();
}

static bool bg_warmup_start(struct mppl_video *p, uint64_t key,
                            const struct pl_frame *src,
                            const struct pl_frame *target,
                            const struct pl_render_params *params,
                            pl_tex real_dst_tex, bool dst_flipped,
                            struct pl_bit_encoding dst_bits,
                            bool edr_active, bool edr_use_hook,
                            bool use_edr_srgb_osd, bool mix_two)
{
    if (!src || !target || !real_dst_tex || !real_dst_tex->params.format ||
        real_dst_tex->params.w <= 0 || real_dst_tex->params.h <= 0)
        return false;

    if (!p->bg_thread_started) {
        if (mp_thread_create(&p->bg_thread, bg_warmup_worker, p) != 0)
            return false;
        p->bg_thread_started = true;
    }

    struct bg_warmup_job job = {
        .key = key,
        .dst_renderable = real_dst_tex->params.renderable,
        .dst_sampleable = real_dst_tex->params.sampleable,
        .mix_two_frames = mix_two,
        .params = *params,
    };

    const struct mp_image *mpi = src->user_data;
    if (!bg_snapshot_frame(&job.src, src, &p->hwdec, mpi)) {
        bg_warmup_job_clear(&job);
        return false;
    }

    if (src->enhancement_layer) {
        const struct mp_image *el_mpi = mpi ? mpi->enhancement_layer : NULL;
        if (!bg_snapshot_frame(&job.el, src->enhancement_layer, &p->el_hwdec, el_mpi)) {
            bg_warmup_job_clear(&job);
            return false;
        }
        job.has_el = true;
    }

    job.dst = (struct bg_frame_desc){
        .num_planes = 1,
        .planes[0] = {
            .format = real_dst_tex->params.format,
            .w = real_dst_tex->params.w,
            .h = real_dst_tex->params.h,
            .storable = real_dst_tex->params.storable,
            .blit_dst = real_dst_tex->params.blit_dst,
            .components = target->planes[0].components ? target->planes[0].components : 4,
            .flipped = dst_flipped,
        },
        .repr = target->repr,
        .color = target->color,
        .icc = target->icc,
        .lut = target->lut,
        .lut_type = target->lut_type,
        .crop = target->crop,
        .rotation = target->rotation,
    };
    job.dst.repr.bits = dst_bits;
    memcpy(job.dst.planes[0].component_mapping, target->planes[0].component_mapping,
           sizeof(job.dst.planes[0].component_mapping));
    if (!target->planes[0].components) {
        for (int c = 0; c < 4; c++)
            job.dst.planes[0].component_mapping[c] = c;
    }

    // Detach all pointers inside job.params from VO-owned mutable storage
    job.params.info_callback = NULL;
    job.params.info_priv = NULL;
    job.params.upscaler = bg_copy_filter(p, &job.scalers[0], params->upscaler);
    job.params.downscaler = bg_copy_filter(p, &job.scalers[1], params->downscaler);
    job.params.plane_upscaler = bg_copy_filter(p, &job.scalers[2], params->plane_upscaler);
    job.params.frame_mixer = bg_copy_filter(p, &job.scalers[3], params->frame_mixer);

    if (params->deband_params)
        job.deband_params = *params->deband_params;
    if (params->sigmoid_params)
        job.sigmoid_params = *params->sigmoid_params;
    if (params->color_adjustment)
        job.color_adjustment = *params->color_adjustment;
    if (params->peak_detect_params)
        job.peak_detect_params = *params->peak_detect_params;
    if (params->color_map_params)
        job.color_map_params = *params->color_map_params;
    if (params->dither_params)
        job.dither_params = *params->dither_params;
    if (params->blend_params)
        job.blend_params = *params->blend_params;
    if (params->deinterlace_params)
        job.deinterlace_params = *params->deinterlace_params;
    if (params->distort_params)
        job.distort_params = *params->distort_params;
#if PL_API_VER >= 418
    if (params->frame_interp_params)
        job.frame_interp_params = *params->frame_interp_params;
#endif

    if (params->num_hooks > 0) {
        job.hooks = talloc_array(NULL, const struct pl_hook *, params->num_hooks);
        if (!job.hooks) {
            bg_warmup_job_clear(&job);
            return false;
        }
        job.num_hooks = params->num_hooks;
        for (int i = 0; i < params->num_hooks; i++)
            job.hooks[i] = params->hooks[i];
    }

#if HAVE_COCOA
    if (edr_use_hook) {
        job.edr_state = p->mac_edr;
        job.edr_hook_inst = p->mac_edr_hook_inst;
    }
    if (edr_active && target->color.transfer == PL_COLOR_TRC_PQ) {
        pl_fmt vid_fmt = mac_edr_find_vid_fmt(p->gpu);
        pl_fmt osd_fmt = mac_edr_find_osd_fmt(p->gpu);
        if (vid_fmt && osd_fmt) {
            job.warm_edr_osd = true;
            job.edr_vid_fmt = vid_fmt;
            job.edr_osd_fmt = osd_fmt;
            job.warm_edr_osd_passes = !p->edr_osd_warmed;
            if (!use_edr_srgb_osd) {
                uint64_t osd_vid_key = 0;
                if (bg_compute_pipeline_key(p, src, target, params, vid_fmt,
                                            !!(vid_fmt->caps & PL_FMT_CAP_STORABLE),
                                            true, false, (struct pl_bit_encoding){0},
                                            edr_use_hook, mix_two, &osd_vid_key) &&
                    osd_vid_key != key && !bg_warmed_contains(p, osd_vid_key))
                {
                    job.warm_edr_osd_video = true;
                    job.edr_osd_video_key = osd_vid_key;
                }
            }
        }
    }
#endif

    mp_mutex_lock(&p->bg_lock);
    p->bg_job = job;
    // Rebind internal self-pointers now that job lives at &p->bg_job
    if (p->bg_job.src.has_dovi)
        p->bg_job.src.repr.dovi = &p->bg_job.src.dovi;
    if (p->bg_job.has_el && p->bg_job.el.has_dovi)
        p->bg_job.el.repr.dovi = &p->bg_job.el.dovi;
    if (p->bg_job.params.upscaler == &job.scalers[0])
        p->bg_job.params.upscaler = &p->bg_job.scalers[0];
    if (p->bg_job.params.downscaler == &job.scalers[1])
        p->bg_job.params.downscaler = &p->bg_job.scalers[1];
    if (p->bg_job.params.plane_upscaler == &job.scalers[2])
        p->bg_job.params.plane_upscaler = &p->bg_job.scalers[2];
    if (p->bg_job.params.frame_mixer == &job.scalers[3])
        p->bg_job.params.frame_mixer = &p->bg_job.scalers[3];
    if (params->deband_params)
        p->bg_job.params.deband_params = &p->bg_job.deband_params;
    if (params->sigmoid_params)
        p->bg_job.params.sigmoid_params = &p->bg_job.sigmoid_params;
    if (params->color_adjustment)
        p->bg_job.params.color_adjustment = &p->bg_job.color_adjustment;
    if (params->peak_detect_params)
        p->bg_job.params.peak_detect_params = &p->bg_job.peak_detect_params;
    if (params->color_map_params)
        p->bg_job.params.color_map_params = &p->bg_job.color_map_params;
    if (params->dither_params)
        p->bg_job.params.dither_params = &p->bg_job.dither_params;
    if (params->blend_params)
        p->bg_job.params.blend_params = &p->bg_job.blend_params;
    if (params->deinterlace_params)
        p->bg_job.params.deinterlace_params = &p->bg_job.deinterlace_params;
    if (params->distort_params)
        p->bg_job.params.distort_params = &p->bg_job.distort_params;
#if PL_API_VER >= 418
    if (params->frame_interp_params)
        p->bg_job.params.frame_interp_params = &p->bg_job.frame_interp_params;
#endif
    if (p->bg_job.hooks) {
#if HAVE_COCOA
        if (edr_use_hook) {
            p->bg_job.edr_hook_inst.priv = &p->bg_job.edr_state;
            for (int i = 0; i < p->bg_job.num_hooks; i++) {
                if (p->bg_job.hooks[i] == &p->mac_edr_hook_inst)
                    p->bg_job.hooks[i] = &p->bg_job.edr_hook_inst;
            }
        }
#endif
        p->bg_job.params.hooks = p->bg_job.hooks;
        p->bg_job.params.num_hooks = p->bg_job.num_hooks;
    } else {
        p->bg_job.params.hooks = NULL;
        p->bg_job.params.num_hooks = 0;
    }

    p->bg_state = BG_WARMUP_RUNNING;
    mp_cond_signal(&p->bg_cond);
    mp_mutex_unlock(&p->bg_lock);

    MP_VERBOSE(p, "Started async shader warm-up (key %016" PRIx64 ", %dx%d -> %dx%d, %d hooks).\n",
               key, (int)lrintf(fabsf(pl_rect_w(src->crop))),
               (int)lrintf(fabsf(pl_rect_h(src->crop))),
               (int)lrintf(fabsf(pl_rect_w(target->crop))),
               (int)lrintf(fabsf(pl_rect_h(target->crop))),
               params->num_hooks);
    return true;
}

static void bg_warmup_uninit(struct mppl_video *p)
{
    if (p->bg_thread_started) {
        mp_mutex_lock(&p->bg_lock);
        p->bg_shutdown = true;
        mp_cond_broadcast(&p->bg_cond);
        mp_mutex_unlock(&p->bg_lock);
        mp_thread_join(p->bg_thread);
        p->bg_thread_started = false;
    }
    bg_warmup_job_clear(&p->bg_job);
    mp_cond_destroy(&p->bg_done_cond);
    mp_cond_destroy(&p->bg_cond);
    mp_mutex_destroy(&p->bg_lock);
}

static void update_options(struct mppl_video *p)
{
    if (bg_warmup_active(p)) {
        p->bg_pending_opts_update = true;
        return;
    }

    pl_options pars = p->pars;
    bool changed = m_config_cache_update(p->opts_cache);
    changed = m_config_cache_update(p->next_opts_cache) || changed;
    if (changed)
        update_render_options(p);

    update_lut(p, &p->next_opts->lut);
    pars->params.lut = p->next_opts->lut.lut;
    pars->params.lut_type = p->next_opts->lut.type;

    // Update equalizer state
    struct mp_csp_params cparams = MP_CSP_PARAMS_DEFAULTS;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    mp_csp_equalizer_state_get(p->video_eq, &cparams);
    pars->color_adjustment.brightness = cparams.brightness;
    pars->color_adjustment.contrast = cparams.contrast;
    pars->color_adjustment.hue = cparams.hue;
    pars->color_adjustment.saturation = cparams.saturation;
    pars->color_adjustment.gamma = cparams.gamma * opts->gamma;
    p->output_levels = cparams.levels_out;

    for (char **kv = p->next_opts->raw_opts; kv && kv[0]; kv += 2)
        pl_options_set_str(pars, kv[0], kv[1]);
}

static void apply_target_contrast(struct mppl_video *p, struct pl_color_space *color,
                                  float min_luma)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;

    // Auto mode, use target value if available
    if (!opts->target_contrast) {
        color->hdr.min_luma = min_luma;
        return;
    }

    // Infinite contrast
    if (opts->target_contrast == -1) {
        color->hdr.min_luma = 1e-7;
        mp_assert(color->hdr.min_luma > 0);
        return;
    }

    // Infer max_luma for current pl_color_space
    pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
        .color = color,
        // with HDR10 meta to respect value if already set
        .metadata = PL_HDR_METADATA_HDR10,
        .scaling = PL_HDR_NITS,
        .out_max = &color->hdr.max_luma
    ));

    color->hdr.min_luma = color->hdr.max_luma / opts->target_contrast;
}

static void apply_target_options(struct mppl_video *p, struct pl_frame *target,
                                 float min_luma, bool hint, float target_ref_luma,
                                 const struct pl_color_space *target_csp)
{
    if (!bg_warmup_active(p))
        update_lut(p, &p->next_opts->target_lut);
    target->lut = p->next_opts->target_lut.lut;
    target->lut_type = p->next_opts->target_lut.type;

    // Colorspace overrides
    const struct gl_video_opts *opts = p->opts_cache->opts;
    // If swapchain returned a value use this, override is used in hint
    if (p->output_levels)
        target->repr.levels = p->output_levels;
    if (opts->target_prim && (!target->color.primaries || !hint))
        target->color.primaries = opts->target_prim;
    if (opts->target_trc && (!target->color.transfer || !hint))
        target->color.transfer = opts->target_trc;
    if (opts->target_peak && (!target->color.hdr.max_luma || !hint))
        target->color.hdr.max_luma = opts->target_peak;
    if (target_ref_luma && (!target->color.hdr.max_luma || !hint) &&
        use_ref_luma(&target->color, target_csp)) {
        target->color.hdr.max_luma = target_ref_luma;
    }
    if ((!target->color.hdr.min_luma || !hint))
        apply_target_contrast(p, &target->color, min_luma);
    if (opts->target_gamut)
        mp_parse_raw_primaries(mp_null_log, opts->target_gamut, &target->color.hdr.prim);
    int dither_depth = opts->dither_depth;
    if (dither_depth == 0)
        dither_depth = p->fb_depth;
    // Don't dither scRGB, assume downstream will handle quantization properly.
    if (target->color.transfer == PL_COLOR_TRC_SCRGB)
        dither_depth = -1;
    if (dither_depth > 0) {
        struct pl_bit_encoding *tbits = &target->repr.bits;
        tbits->color_depth += dither_depth - tbits->sample_depth;
        tbits->sample_depth = dither_depth;
    }

    if (opts->icc_opts->icc_use_luma) {
        p->icc_params.max_luma = 0.0f;
    } else {
        pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
            .color    = &target->color,
            .metadata = PL_HDR_METADATA_HDR10, // use only static HDR nits
            .scaling  = PL_HDR_NITS,
            .out_max  = &p->icc_params.max_luma,
        ));
    }

    if (!bg_warmup_active(p))
        pl_icc_update(p->pllog, &p->icc_profile, NULL, &p->icc_params);
    target->icc = p->icc_profile;
}

static void apply_crop(struct pl_frame *frame, struct mp_rect crop,
                       int width, int height)
{
    frame->crop = (struct pl_rect2df) {
        .x0 = crop.x0,
        .y0 = crop.y0,
        .x1 = crop.x1,
        .y1 = crop.y1,
    };

    // mpv gives us rotated/flipped rects, libplacebo expects unrotated
    pl_rect2df_rotate(&frame->crop, -frame->rotation);
    if (frame->crop.x1 < frame->crop.x0) {
        frame->crop.x0 = width - frame->crop.x0;
        frame->crop.x1 = width - frame->crop.x1;
    }

    if (frame->crop.y1 < frame->crop.y0) {
        frame->crop.y0 = height - frame->crop.y0;
        frame->crop.y1 = height - frame->crop.y1;
    }
}

enum pl_color_levels mppl_video_get_output_levels(struct mppl_video *p)
{
    return p->output_levels ? p->output_levels : PL_COLOR_LEVELS_FULL;
}

static void update_tm_viz(struct pl_color_map_params *params,
                          const struct pl_frame *target)
{
    if (!params->visualize_lut)
        return;

    // Use right half of screen for TM visualization, constrain to 1:1 AR
    const float out_w = fabsf(pl_rect_w(target->crop));
    const float out_h = fabsf(pl_rect_h(target->crop));
    const float size = MPMIN(out_w / 2.0f, out_h);
    params->visualize_rect = (pl_rect2df) {
        .x0 = 1.0f - size / out_w,
        .x1 = 1.0f,
        .y0 = 0.0f,
        .y1 = size / out_h,
    };

    // Visualize red-blue plane
    params->visualize_hue = M_PI / 4.0;
}

static void update_hook_opts_dynamic(struct mppl_video *p, const struct pl_hook *hook,
                                     const struct mp_image *mpi);

// Render parameters and timing of a frame
struct frame_params {
    struct pl_render_params params;
    bool can_interpolate;
    double pts_offset;
};

static struct frame_params get_frame_params(struct mppl_video *p, struct vo_frame *frame)
{
    pl_options pars = p->pars;
    struct pl_render_params params = pars->params;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    // Always cache single frames outside live_resize (including the last
    // display-synced vsync where num_vsyncs <= 1) so libplacebo keeps a
    // consistent split-pass pipeline and never compiles throwaway fused
    // downscale + EDR OOTF shaders right after live resize ends.
    bool cache_frame = true;
    bool can_interpolate = opts->interpolation && frame->display_synced &&
                           !frame->still && frame->num_frames > 1 && !p->paused;
    double pts_offset = can_interpolate ? frame->ideal_frame_vsync : 0;
    params.info_callback = info_callback;
    params.info_priv = p;
    params.skip_caching_single_frame = !cache_frame;
    params.preserve_mixing_cache = p->next_opts->inter_preserve && !frame->still;
    if (frame->still || p->paused)
        params.frame_mixer = NULL;
#if PL_API_VER >= 418
    if (!can_interpolate)
        params.frame_interp_params = NULL;
#endif

    // use cheap scaling while the window is being interactively resized or scrubbed,
    // full quality is restored immediately afterwards.
    if (p->live_resize || (p->scrub_active && p->paused)) {
        params.upscaler = &pl_filter_bilinear;
        params.downscaler = &pl_filter_bilinear;
        params.plane_upscaler = &pl_filter_bilinear;
        params.sigmoid_params = NULL;
        params.disable_linear_scaling = true;
        params.skip_anti_aliasing = true;
        params.skip_caching_single_frame = p->live_resize;
        params.deband_params = NULL;
        params.peak_detect_params = NULL;
        if (params.num_hooks > 0) {
            const enum pl_hook_stage resize_skip_stages =
                PL_HOOK_LUMA_INPUT | PL_HOOK_CHROMA_INPUT | PL_HOOK_CHROMA_SCALED |
                PL_HOOK_PRE_KERNEL | PL_HOOK_POST_KERNEL | PL_HOOK_SCALED;
            int kept = 0;
            MP_TARRAY_GROW(p, p->live_resize_hooks, params.num_hooks);
            for (int i = 0; i < params.num_hooks; i++) {
                const struct pl_hook *h = params.hooks[i];
                if (h && !(h->stages & resize_skip_stages))
                    p->live_resize_hooks[kept++] = h;
            }
            params.hooks = kept ? p->live_resize_hooks : NULL;
            params.num_hooks = kept;
        }
    }

    if (frame->current && frame->current->params.vflip) {
        pl_matrix2x2 m = { .m = {{1, 0}, {0, -1}}, };
        pars->distort_params.transform.mat = m;
        params.distort_params = &pars->distort_params;
    } else {
        params.distort_params = NULL;
    }

    return (struct frame_params){ params, can_interpolate, pts_offset };
}

// PTS of the current frame in the queue. A frame that was not pushed yet is
// assumed to have the same offset as the last pushed one, unless it marks a
// discontinuous jump (e.g. scrub fast path) where the old offset is invalid.
static double frame_queue_pts(struct mppl_video *p, struct vo_frame *frame)
{
    if (frame->frame_id > p->last_id) {
        if (frame->discontinuous || !p->last_id ||
            (frame->frame_id - p->last_id) > VO_MAX_REQ_FRAMES)
            return frame->current->pts;
        return frame->current->pts + p->queue_pts_offset;
    }
    return p->queue_pts[frame->frame_id % VO_MAX_REQ_FRAMES];
}

static void reset_queue(struct mppl_video *p, bool flush_cache)
{
    pl_queue_reset(p->queue);
    p->reset_gen++;
    p->last_pts = 0.0;
    p->last_id = 0;
    p->queue_pts_offset = 0.0;
    p->want_reset = false;
    if (flush_cache)
        p->flush_cache = true;
}

void mppl_video_begin_frame(struct mppl_video *p, struct vo_frame *frame,
                            struct pl_color_space display_csp, float display_ref_luma)
{
    bool bg_active = bg_warmup_poll(p);
    update_options(p);
    p->display_csp = display_csp;
    p->display_ref_luma = display_ref_luma;

    struct frame_params fpar = get_frame_params(p, frame);
    bool can_interpolate = fpar.can_interpolate;
    double pts_offset = fpar.pts_offset;

    // Reset the queue to map the frame again with new value, except for HDR
    // frames where live macOS EDR headroom shifts only affect UI/subtitles
    // (handled by last_sub_ref_luma) and shouldn't flush the frame queue.
    float ref_luma = get_ref_luma(p);
    bool hdr_frame = frame->current &&
                     pl_color_transfer_is_hdr(frame->current->params.color.transfer);
    enum pl_color_transfer srgb_trc = get_srgb_input_trc(p, p->icc_profile);
    p->want_reset = p->want_reset || (!hdr_frame && p->last_ref_luma != ref_luma) || p->srgb_input_trc != srgb_trc;
    p->last_ref_luma = ref_luma;
    p->srgb_input_trc = srgb_trc;

    // Frames up to last_id were pushed before the seek. Redraws of them keep
    // the queue as it is, the reset happens with the first new frame.
    if (p->want_seek_reset && frame->num_frames && frame->frame_id > p->last_id) {
        p->want_seek_reset = false;
        p->want_reset = true;
    }

    // pl_queue advances its internal virtual PTS and culls available frames
    // based on this value and the VPS/FPS ratio. Requesting a non-monotonic PTS
    // is an invalid use of pl_queue. Reset it if this happens in an attempt to
    // recover as much as possible. Ideally, this should never occur, and if it
    // does, it should be corrected. The ideal_frame_vsync may be negative if
    // the last draw did not align perfectly with the vsync. In this case, we
    // should have the previous frame available in pl_queue, or a reset is
    // already requested. Clamp the check to 0, as we don't have the previous
    // frame in vo_frame anyway.
    struct pl_source_frame vpts;
    if (frame->current && !p->want_reset && !p->want_seek_reset) {
        if (pl_queue_peek(p->queue, 0, &vpts) &&
            frame_queue_pts(p, frame) + MPMAX(0, pts_offset) < vpts.pts)
        {
            MP_VERBOSE(p, "Forcing queue refill, PTS(%f + %f | %f) < VPTS(%f)\n",
                       frame_queue_pts(p, frame), pts_offset,
                       frame->ideal_frame_vsync_duration, vpts.pts);
            p->want_reset = true;
        }
    }

    // Push all incoming frames into the frame queue
    for (int n = 0; n < frame->num_frames; n++) {
        uint64_t id = frame->frame_id + n;

        if (p->want_reset)
            reset_queue(p, !(p->scrub_active && p->paused));

        if (p->flush_cache && !bg_active) {
            pl_renderer_flush_cache(p->rr);
            p->flush_cache = false;
        }

        if (id <= p->last_id)
            continue; // ignore already seen frames

        struct mp_image *mpi = mp_image_new_ref(frame->frames[n]);
        struct frame_priv *fp = talloc_zero(mpi, struct frame_priv);
        mpi->priv = fp;
        fp->p = p;
        fp->reset_gen = p->reset_gen;

        // Un-round the PTS relative to the last pushed frame, which may be
        // more than one frame back. Skip unrounding across discontinuous jumps
        // (e.g. scrub fast paths that bumped frame_id by VO_MAX_REQ_FRAMES + 1).
        double pts = mpi->pts;
        if (p->last_id && !frame->discontinuous && (id - p->last_id) <= VO_MAX_REQ_FRAMES) {
            double prev = p->queue_pts[p->last_id % VO_MAX_REQ_FRAMES];
            if (!mp_pts_unround(prev, frame->approx_duration * (id - p->last_id), &pts))
                pts += p->queue_pts_offset;
            p->queue_pts_offset = pts - mpi->pts;
        } else {
            p->queue_pts_offset = 0.0;
        }
        p->queue_pts[id % VO_MAX_REQ_FRAMES] = pts;

        pl_queue_push(p->queue, &(struct pl_source_frame) {
            .pts = pts,
            .duration = can_interpolate ? frame->approx_duration : 0,
            .frame_data = mpi,
            .map = map_frame,
            .unmap = unmap_frame,
            .discard = discard_frame,
        });

        p->last_id = id;
    }
}

static struct pl_color_space get_target_csp(struct mppl_video *p, bool *unknown, float *ref_luma)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    struct pl_color_space target_csp = p->display_csp;
    if (target_csp.primaries == PL_COLOR_PRIM_UNKNOWN)
        target_csp.primaries = mp_get_best_prim_container(&target_csp.hdr.prim);
    if (!pl_color_transfer_is_hdr(target_csp.transfer)) {
        // limit min_luma to 1000:1 contrast ratio in SDR mode
        if (target_csp.hdr.min_luma > PL_COLOR_SDR_WHITE / PL_COLOR_SDR_CONTRAST)
            target_csp.hdr.min_luma = 0;
    }
    // maxFALL in display metadata is in fact MaxFullFrameLuminance. Wayland
    // reports it as maxFALL directly, but this doesn't mean the same thing.
    target_csp.hdr.max_fall = 0;

    // Assume HDR is supported, if target_csp() is not available
    // TODO: Remove this fallback when all backends support target_csp()
    bool target_unknown = target_csp.transfer == PL_COLOR_TRC_UNKNOWN;
    float target_ref_luma = 0;
    if (target_unknown) {
        target_csp = (struct pl_color_space){
            .transfer = opts->target_trc ? opts->target_trc : pl_color_space_hdr10.transfer };
    } else {
        target_ref_luma = get_ref_luma(p);
    }

    *unknown = target_unknown;
    *ref_luma = target_ref_luma;
    return target_csp;
}

enum mppl_video_hint mppl_video_get_target_hint(struct mppl_video *p, struct vo_frame *frame,
                                                struct pl_color_space *out_hint)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    bool target_unknown;
    float target_ref_luma;
    struct pl_color_space target_csp = get_target_csp(p, &target_unknown, &target_ref_luma);

    struct pl_color_space hint = {0};
    bool target_hint = p->next_opts->target_hint == 1 ||
                       (p->next_opts->target_hint == -1 && !target_unknown);
    if (target_hint && frame->current) {
        struct pl_color_space image_csp = get_image_csp(p, frame->current);
        const struct pl_color_space *source = &image_csp;
        const struct pl_color_space *target = &target_csp;
        hint = *source;
        // Apply target contrast to the hint, this is important for SDR, because
        // libplacebo defaults to 1000:1 contrast ratio otherwise.
        if (!hint.hdr.min_luma)
            hint.hdr.min_luma = target->hdr.min_luma;
#if HAVE_COCOA
        // macOS uses per-layer opt-in EDR on an SDR desktop; keep SDR sources
        // in SDR unless HDR output or inverse tone-mapping was explicitly requested.
        bool macvk_sdr_source = p->ra_ctx && p->ra_ctx->fns &&
                                strcmp(p->ra_ctx->fns->name, "macvk") == 0 &&
                                !pl_color_transfer_is_hdr(source->transfer) &&
                                !opts->tone_map.inverse && !opts->target_trc;
#else
        bool macvk_sdr_source = false;
#endif
        if (p->next_opts->target_hint_mode == 0 && !macvk_sdr_source) {
            hint = *target;
            if (pl_color_transfer_is_hdr(hint.transfer) && !pl_primaries_valid(&hint.hdr.prim))
                pl_color_space_merge(&hint, source);
            if (target_unknown && !opts->target_trc && !pl_color_transfer_is_hdr(source->transfer))
                hint = *source;
            // Restore target luminance if it was present, note that we check
            // max_luma only, this make sure that max_cll/max_fall is not take
            // from source.
            if (target->hdr.max_luma) {
                hint.hdr.max_luma = target->hdr.max_luma;
                hint.hdr.min_luma = target->hdr.min_luma;
                hint.hdr.max_cll  = target->hdr.max_cll;
                hint.hdr.max_fall = target->hdr.max_fall;
            }
        }
        if (p->next_opts->target_hint_mode == 2) { // source-dynamic
            pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
                .color      = &hint,
                .metadata   = PL_HDR_METADATA_ANY,
                .scaling    = PL_HDR_NITS,
                .out_min    = !hint.hdr.min_luma ? &hint.hdr.min_luma : NULL,
                .out_max    = &hint.hdr.max_luma,
            ));
            // Set maxCLL to dynamic max luminance. Note that libplacebo uses
            // max luminace as maxCLL in practice.
            hint.hdr.max_cll = hint.hdr.max_luma;
            // Keep maxFALL from static metadata, unless its value is too high.
            // Could be set to 0, but let's keep it for now.
            if (hint.hdr.max_fall > hint.hdr.max_cll)
                hint.hdr.max_fall = 0;
        }
        // Infer missing bits now. This is important so that we don't lose
        // information after user option overrides. For example, if the user
        // sets target_trc to PQ, but the hint(source) is SDR, we want to fill
        // in SDR luminance values instead of the default PQ range.
        struct pl_color_space source_csp = *source;
        bool min_luma_known = hint.hdr.min_luma > 0;
        pl_color_space_infer_map(&source_csp, &hint);
        // Always prefer target luminance and transfer for inverse tone mapping
        if (pl_color_transfer_is_hdr(target->transfer) && opts->tone_map.inverse) {
            hint.transfer     = target->transfer;
            hint.hdr.max_luma = target->hdr.max_luma;
            hint.hdr.min_luma = target->hdr.min_luma;
            hint.hdr.max_cll  = target->hdr.max_cll;
            hint.hdr.max_fall = target->hdr.max_fall;
        }
        if (opts->target_prim)
            hint.primaries = opts->target_prim;
        if (opts->target_gamut)
            mp_parse_raw_primaries(mp_null_log, opts->target_gamut, &hint.hdr.prim);
        if (opts->target_trc)
            hint.transfer = opts->target_trc;
        if (opts->target_peak)
            hint.hdr.max_luma = opts->target_peak;
        if (target_ref_luma && use_ref_luma(&hint, &target_csp))
            hint.hdr.max_luma = target_ref_luma;
        // The SDR black point was inferred from the peak known before the
        // overrides above, keep the assumed contrast relative to the final
        // peak instead of the one it was inferred from.
        if (!min_luma_known && !pl_color_transfer_is_hdr(hint.transfer))
            hint.hdr.min_luma = hint.hdr.max_luma / PL_COLOR_SDR_CONTRAST;
        // Always set maxCLL, display uses this metadata and we shouldn't let it
        // fallback to default value.
        if (!hint.hdr.max_cll)
            hint.hdr.max_cll = hint.hdr.max_luma;
        // If tone mapping is required, adjust maxCLL and maxFALL
        if (source->hdr.max_luma > hint.hdr.max_luma || opts->tone_map.inverse) {
            // Set maxCLL to the target luminance if it's not already lower
            if (!hint.hdr.max_cll || hint.hdr.max_luma < hint.hdr.max_cll || opts->tone_map.inverse)
                hint.hdr.max_cll = hint.hdr.max_luma;
            // There's no reliable way to estimate maxFALL here
            hint.hdr.max_fall = 0;
        }
        if (hint.hdr.max_cll && hint.hdr.max_fall > hint.hdr.max_cll)
            hint.hdr.max_fall = 0;
        apply_target_contrast(p, &hint, hint.hdr.min_luma);
        if (p->icc_profile)
            hint = p->icc_profile->csp;
        if (opts->icc_opts->icc_use_luma) {
            p->icc_params.max_luma = 0.0f;
        } else {
            pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
                .color    = &hint,
                .metadata = PL_HDR_METADATA_HDR10, // use only static HDR nits
                .scaling  = PL_HDR_NITS,
                .out_max  = &p->icc_params.max_luma,
            ));
        }
        if (!bg_warmup_active(p))
            pl_icc_update(p->pllog, &p->icc_profile, NULL, &p->icc_params);
        // Update again after possible max_luma change
        if (p->icc_profile) {
            hint = p->icc_profile->csp;
#if HAVE_COCOA
            if (p->ra_ctx && p->ra_ctx->fns &&
                strcmp(p->ra_ctx->fns->name, "macvk") == 0) {
                // Avoid double color management when an ICC profile is active:
                // mac_vk_set_color tags CAMetalLayer as Display P3 for SDR hints.
                return MPPL_VIDEO_HINT_NONE;
            }
#endif
        }
        *out_hint = hint;
        return MPPL_VIDEO_HINT_SET;
    }

#if HAVE_COCOA
    if (target_hint && p->ra_ctx && p->ra_ctx->fns &&
        strcmp(p->ra_ctx->fns->name, "macvk") == 0) {
        // Release macOS per-layer EDR when returning to idle with no video frame
        return MPPL_VIDEO_HINT_NONE;
    }
#endif

    return target_hint ? MPPL_VIDEO_HINT_KEEP : MPPL_VIDEO_HINT_NONE;
}

bool mppl_video_get_hdr_metadata(struct mppl_video *p, struct pl_hdr_metadata *out)
{
    if (bg_warmup_active(p))
        return p->fallback_rr ? pl_renderer_get_hdr_metadata(p->fallback_rr, out) : false;
    return pl_renderer_get_hdr_metadata(p->rr, out);
}

void mppl_video_skip_frame(struct mppl_video *p, struct vo_frame *frame)
{
    struct frame_params fpar = get_frame_params(p, frame);
    if (frame->current) {
        // Advance the queue state to the current PTS to discard unused frames
        struct pl_queue_params qparams = *pl_queue_params(
            .pts = frame_queue_pts(p, frame) + fpar.pts_offset,
            .radius = pl_frame_mix_radius(&fpar.params),
            .vsync_duration = fpar.can_interpolate ? frame->ideal_frame_vsync_duration : 0,
            .drift_compensation = 0,
        );
        pl_queue_update(p->queue, NULL, &qparams);
    }
}

// Render a frame to a target. hint is the color space requested for the
// target when hinting is in use, NULL otherwise.
bool mppl_video_render_frame(struct mppl_video *p, struct vo_frame *frame,
                             const struct pl_swapchain_frame *swframe, int fb_depth,
                             const struct pl_color_space *hint,
                             struct mp_image_params *target_params)
{
    bool bg_active = bg_warmup_poll(p);
    if (p->flush_cache && !bg_active) {
        pl_renderer_flush_cache(p->rr);
        p->flush_cache = false;
    }

    p->fb_depth = fb_depth;
    pl_options pars = p->pars;
    pl_gpu gpu = p->gpu;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    struct frame_params fpar = get_frame_params(p, frame);
    struct pl_render_params params = fpar.params;
    bool can_interpolate = fpar.can_interpolate;
    double pts_offset = fpar.pts_offset;

#if HAVE_COCOA
    if (p->ra_ctx && p->ra_ctx->swapchain && p->ra_ctx->swapchain->fns->target_ref_luma)
        p->display_ref_luma = p->ra_ctx->swapchain->fns->target_ref_luma(p->ra_ctx->swapchain);
#endif

    bool target_unknown;
    float target_ref_luma;
    struct pl_color_space target_csp = get_target_csp(p, &target_unknown, &target_ref_luma);

    bool valid = false;
    p->is_interpolated = false;

    // Calculate target
    struct pl_frame target;
    pl_frame_from_swapchain(&target, swframe);
    bool strict_sw_params = hint && p->next_opts->target_hint_strict;
    apply_target_options(p, &target, hint ? hint->hdr.min_luma : target_csp.hdr.min_luma,
                         strict_sw_params, target_ref_luma, &target_csp);
    bool clip_gamut = pl_primaries_valid(&target.color.hdr.prim);
    clip_gamut = clip_gamut && target.color.transfer != PL_COLOR_TRC_SCRGB;
    if (clip_gamut) {
        // Ensure resulting gamut still fits inside container
        target.color.hdr.prim = pl_primaries_clip(&target.color.hdr.prim,
                                    pl_raw_primaries_get(target.color.primaries));
    }
    if (target.color.transfer == PL_COLOR_TRC_SRGB && frame->current &&
        ((opts->sdr_adjust_gamma == 0 && opts->target_trc == PL_COLOR_TRC_UNKNOWN) ||
         opts->sdr_adjust_gamma == -1))
    {
        enum pl_color_transfer image_trc = get_image_csp(p, frame->current).transfer;
        switch (image_trc) {
        case PL_COLOR_TRC_BT_1886:
        case PL_COLOR_TRC_GAMMA22:
        case PL_COLOR_TRC_SRGB:
            target.color.transfer = image_trc;
        }
    }
    if (target.color.transfer == PL_COLOR_TRC_SRGB) {
        // sRGB reference display is pure 2.2 power function, see IEC 61966-2-1-1999.
        if (opts->treat_srgb_as_power22 & 2)
            target.color.transfer = PL_COLOR_TRC_GAMMA22;
        if (opts->treat_srgb_as_power22 & 4 && frame->current && image_icc_srgb(p, frame->current))
            target.color.transfer = PL_COLOR_TRC_SRGB;

        // TODO: Vulkan on Wayland currently interprets VK_COLOR_SPACE_SRGB_NONLINEAR_KHR
        // in ambiguous way, depending if compositor advertises sRGB support.
        // There is currently no clear path forward to resolve this ambiguity.
        // Depending how it's resolved in Wayland Protocol, Mesa, things will
        // change.
        // See: <https://gitlab.freedesktop.org/wayland/wayland-protocols/-/merge_requests/456>
#ifdef _WIN32
        // Windows uses the sRGB piecewise function. Send piecewise sRGB to
        // Windows in HDR mode so that it can be converted to PQ, the same way
        // as mpv does internally. Note that in SDR mode, even with ACM enabled,
        // Windows assumes the display is sRGB. It doesn't perform gamma
        // conversion, or any conversions would roundtrip back to sRGB.
        // In which case the EOTF depends on the display.
        // Ideally, compositors would agree on how to handle sRGB, but I’ll
        // leave that part of the story for the reader to explore.
        // Note: Older Windows versions, without ACM, were not able to convert
        // sRGB to PQ output. We are not concerned about this case, as it would
        // look wrong anyway.
        bool target_pq = !target_unknown && target_csp.transfer == PL_COLOR_TRC_PQ;
        if (opts->treat_srgb_as_power22 & 4 && target_pq)
            target.color.transfer = PL_COLOR_TRC_SRGB;
#endif
    }
#if HAVE_COCOA
    bool edr_active = is_macvk_edr(p, &target.color);
    float edr_sys_ref = edr_active ? p->display_ref_luma : 0.0f;
    bool edr_ref_mode = edr_active && edr_sys_ref > 0.0f && edr_sys_ref <= 105.0f;
    float edr_peak_nits = edr_active ? MPMAX(target.color.hdr.max_luma, PL_COLOR_SDR_WHITE) : 0.0f;
    bool edr_use_hook = edr_active && !edr_ref_mode && opts->tone_map.curve == TONE_MAPPING_AUTO;
    if ((edr_use_hook && (!p->mac_edr.active || p->mac_edr.ref_mode != edr_ref_mode)) ||
        (!edr_use_hook && p->mac_edr.active))
    {
        if (bg_active)
            p->flush_cache = true;
        else
            pl_renderer_flush_cache(p->rr);
        if (p->fallback_rr)
            pl_renderer_flush_cache(p->fallback_rr);
    }
    p->mac_edr.active = edr_use_hook;
    p->mac_edr.peak_nits = edr_peak_nits;
    p->mac_edr.ref_mode = edr_ref_mode;
    if (!edr_active && (p->edr_video_tex || p->edr_osd_tex)) {
        pl_tex_destroy(gpu, &p->edr_video_tex);
        pl_tex_destroy(gpu, &p->edr_osd_tex);
        p->edr_osd_cache_valid = false;
    }
#else
    bool edr_use_hook = false;
#endif
    int target_osd_flags = (frame->current && opts->blend_subs) ? OSD_DRAW_OSD_ONLY : 0;
    if (!target_osd_flags && frame->current && frame->redraw)
        target_osd_flags |= OSD_DRAW_SKIP_FROZEN_SUBS;
    stats_time_start(p->stats, "osd-update");
    bool osd_changed = update_overlays(p, p->osd_res, target_osd_flags,
                    PL_OVERLAY_COORDS_DST_FRAME, &p->osd_state, &target, frame->current,
                    frame->current ? frame->current->params.stereo3d : 0,
                    get_ref_luma(p), edr_use_hook);
    stats_time_end(p->stats, "osd-update");
    apply_crop(&target, p->dst, swframe->fbo->params.w, swframe->fbo->params.h);
    update_tm_viz(&pars->color_map_params, &target);

    struct pl_frame_mix mix = {0};
    if (frame->current) {
        // Update queue state
        double pts = frame_queue_pts(p, frame);
        struct pl_queue_params qparams = *pl_queue_params(
            .pts = pts + pts_offset,
            .radius = pl_frame_mix_radius(&params),
            .vsync_duration = can_interpolate ? frame->ideal_frame_vsync_duration : 0,
            .interpolation_threshold = opts->interpolation_threshold,
            .drift_compensation = 0,
        );

        // Depending on the vsync ratio, we may be up to half of the vsync
        // duration before the current frame time. This works fine because
        // pl_queue will have this frame, unless it's after a reset event. In
        // this case, start from the first available frame.
        struct pl_source_frame first;
        if (pl_queue_peek(p->queue, 0, &first) && qparams.pts < first.pts) {
            if (first.pts != pts)
                MP_VERBOSE(p, "Current PTS(%f) != VPTS(%f)\n", pts, first.pts);
            MP_VERBOSE(p, "Clamping first frame PTS from %f to %f\n", qparams.pts, first.pts);
            qparams.pts = first.pts;
        }
        p->last_pts = qparams.pts;

        switch (pl_queue_update(p->queue, &mix, &qparams)) {
        case PL_QUEUE_ERR:
            MP_ERR(p, "Failed updating frames!\n");
            goto done;
        case PL_QUEUE_EOF:
            abort(); // we never signal EOF
        case PL_QUEUE_MORE:
            // This is expected to happen semi-frequently near the start and
            // end of a file, so only log it at high verbosity and move on.
            if (!frame->still)
                MP_DBG(p, "Render queue underrun.\n");
            break;
        case PL_QUEUE_OK:
            break;
        }

        // Update source crop and overlays on all existing frames. We
        // technically own the `pl_frame` struct so this is kosher. This could
        // be partially avoided by instead flushing the queue on resizes, but
        // doing it this way avoids unnecessarily re-uploading frames.
        for (int i = 0; i < mix.num_frames; i++) {
            struct pl_frame *image = (struct pl_frame *) mix.frames[i];
            struct mp_image *mpi = image->user_data;
            struct frame_priv *fp = mpi->priv;
            apply_crop(image, p->src, p->image_params.w, p->image_params.h);
            if (opts->blend_subs) {
                if (!p->osd_sync)
                    p->osd_sync = 1;
                enum pl_overlay_coords rel = opts->blend_subs == BLEND_SUBS_VIDEO
                    ? PL_OVERLAY_COORDS_SRC_CROP : PL_OVERLAY_COORDS_DST_CROP;
                float sub_ref_luma = get_ref_luma(p);
#if HAVE_COCOA
                if (edr_use_hook)
                    sub_ref_luma = mac_edr_adjust_sub_peak(p, 100.0f, true, rel, &image->color);
                if (fabsf(p->last_sub_ref_luma - sub_ref_luma) > 0.5f) {
                    p->last_sub_ref_luma = sub_ref_luma;
                    p->osd_sync++;
                }
#endif
                bool hold_subs = frame->redraw && fp->osd_sync > 0 &&
                                 osd_get_force_video_pts(p->osd) == MP_NOPTS_VALUE;
                if (!(hold_subs && osd_get_subs_frozen(p->osd)) &&
                    (frame->redraw || fp->osd_sync < p->osd_sync))
                {
                    float w = pl_rect_w(opts->blend_subs == BLEND_SUBS_VIDEO ? image->crop : target.crop);
                    float h = pl_rect_h(opts->blend_subs == BLEND_SUBS_VIDEO ? image->crop : target.crop);
                    float rx = w / pl_rect_w(image->crop);
                    float ry = h / pl_rect_h(image->crop);
                    struct mp_osd_res res = {
                        .w = w,
                        .h = h,
                        .ml = -image->crop.x0 * rx,
                        .mr = (image->crop.x1 - p->image_params.w) * rx,
                        .mt = -image->crop.y0 * ry,
                        .mb = (image->crop.y1 - p->image_params.h) * ry,
                        .display_par = 1.0,
                    };
                    int sub_flags = OSD_DRAW_SUB_ONLY |
                                    (hold_subs ? OSD_DRAW_SKIP_FROZEN_SUBS : 0);
                    stats_time_start(p->stats, "osd-blend-update");
                    bool subs_changed = update_overlays(p, res, sub_flags,
                                                        rel, &fp->subs, image, mpi,
                                                        mpi->params.stereo3d,
                                                        sub_ref_luma, edr_use_hook);
                    stats_time_end(p->stats, "osd-blend-update");
                    if (frame->redraw && subs_changed)
                        p->osd_sync++;
                    if (!hold_subs || !osd_get_subs_frozen(p->osd))
                        fp->osd_sync = p->osd_sync;
                }
            } else {
                // Disable overlays when blend_subs is disabled
                image->num_overlays = 0;
                fp->osd_sync = 0;
            }

            // Update the frame signature to include the current OSD sync and
            // queue reset generation, in order to disambiguate between
            // identical frames with modified OSD or across scrub queue resets
            // where the renderer cache is kept warm.
            //
            // This is safe to do because `pl_frame_mix.signature` lives in
            // temporary memory that is only valid for this `pl_queue_update`.
            ((uint64_t *) mix.signatures)[i] ^=
                (fp->osd_sync << 48) ^ ((fp->reset_gen & 0xFFFFULL) << 32);
        }

        // Update dynamic hook parameters (avoid mutating primary hook params while worker reads them)
        if (!bg_active) {
            for (int i = 0; i < pars->params.num_hooks; i++)
                update_hook_opts_dynamic(p, p->hooks[i], frame->current);
        }
        for (int i = 0; i < p->num_user_hooks; i++) {
            if (p->user_hooks[i].fallback_hook)
                update_hook_opts_dynamic(p, p->user_hooks[i].fallback_hook, frame->current);
        }
    }

    // Render frame
    struct pl_frame render_target = target;
#if HAVE_COCOA
    struct pl_color_map_params edr_cmap;
    if (edr_active) {
        edr_cmap = params.color_map_params ? *params.color_map_params : pars->color_map_params;
        edr_cmap.mastering_clip = 0.0f;
        params.color_map_params = &edr_cmap;

        if (edr_use_hook) {
            p->mac_edr_hook_inst = (struct pl_hook) {
                .stages    = PL_HOOK_PRE_OUTPUT,
                .input     = PL_HOOK_SIG_COLOR,
                .priv      = &p->mac_edr,
                .hook      = mac_edr_hook_fn,
                .signature = 0x6d70766564723231ULL,
            };
            int n = params.num_hooks;
            MP_TARRAY_GROW(p, p->edr_hooks, n + 1);
            if (n > 0)
                memcpy(p->edr_hooks, params.hooks, n * sizeof(p->edr_hooks[0]));
            p->edr_hooks[n] = &p->mac_edr_hook_inst;
            params.hooks = p->edr_hooks;
            params.num_hooks = n + 1;
        }
    }
#endif

    bool use_edr_srgb_osd = false;
#if HAVE_COCOA
    use_edr_srgb_osd = edr_active &&
        render_target.color.transfer == PL_COLOR_TRC_PQ &&
        render_target.num_planes == 1 && render_target.num_overlays > 0 &&
        swframe->fbo;
#endif

    // Check if this frame enters an unwarmed heavy pipeline configuration.
    // On thread-safe backends (e.g. Vulkan), keep playback smooth on fallback_rr
    // while p->rr compiles the exact needed passes on a background thread.
    bool start_warmup = false;
    uint64_t warmup_key = 0;
    bool mix_two = can_interpolate && params.frame_mixer && mix.num_frames > 1;
    bool can_wakeup = p->ra_ctx && p->ra_ctx->vo;
    bool can_async = !bg_active && gpu->limits.thread_safe &&
                     !p->live_resize && !(p->scrub_active && p->paused) &&
                     !p->osd_refresh_only &&
                     frame->current && mix.num_frames > 0 &&
                     (can_wakeup || (!frame->still && !p->paused)) &&
                     needs_async_warmup(&params);

    if (can_async) {
        const struct pl_frame *src0 = pl_frame_mix_current(&mix);
        if (!src0)
            src0 = mix.frames[0];
        pl_fmt dst_fmt = swframe->fbo ? swframe->fbo->params.format : NULL;
        bool dst_storable = swframe->fbo ? swframe->fbo->params.storable : false;
        bool dst_renderable = swframe->fbo ? swframe->fbo->params.renderable : true;
        bool dst_flipped = render_target.planes[0].flipped;
        struct pl_bit_encoding dst_bits = render_target.repr.bits;
#if HAVE_COCOA
        if (use_edr_srgb_osd) {
            pl_fmt vid_fmt = p->edr_video_tex ? p->edr_video_tex->params.format
                                              : mac_edr_find_vid_fmt(gpu);
            if (vid_fmt) {
                dst_fmt = vid_fmt;
                dst_storable = !!(vid_fmt->caps & PL_FMT_CAP_STORABLE);
                dst_renderable = true;
                dst_flipped = false;
                dst_bits = (struct pl_bit_encoding){0};
            }
        }
#endif
        if (bg_compute_pipeline_key(p, src0, &render_target, &params,
                                    dst_fmt, dst_storable, dst_renderable,
                                    dst_flipped, dst_bits, edr_use_hook,
                                    mix_two, &warmup_key))
        {
            if (!bg_warmed_contains(p, warmup_key))
                start_warmup = true;
        } else {
            // Unmapped hwdec frame: render once on fallback_rr to populate
            // p->hwdec.tex[] with exact plane formats, then start warm-up.
            start_warmup = true;
        }
    }

    bool use_fallback = bg_active || start_warmup ||
                        (p->osd_refresh_only && p->last_render_used_fallback);
    pl_renderer active_rr = p->rr;
    struct pl_render_params active_params = params;
    if (use_fallback) {
        if (!p->fallback_rr)
            p->fallback_rr = pl_renderer_create(p->pllog, gpu);
        if (p->fallback_rr) {
            MP_DBG(p, "Rendering frame via fallback_rr (bg_active=%d, start_warmup=%d, osd_refresh=%d)\n",
                   bg_active, start_warmup, p->osd_refresh_only);
            active_rr = p->fallback_rr;
            bg_make_fallback_params(p, &active_params);
        } else {
            if (bg_active)
                bg_warmup_wait(p);
            start_warmup = false;
            use_fallback = false;
            active_rr = p->rr;
        }
    }
    if (!p->osd_refresh_only)
        p->last_render_used_fallback = use_fallback;

    stats_time_start(p->stats, "render");
    bool render_ok = false;
#if HAVE_COCOA
    if (use_edr_srgb_osd) {
        render_ok = mac_edr_render_srgb_osd(p, active_rr, &mix, &render_target,
                                            &active_params, swframe->fbo,
                                            render_target.planes[0].flipped,
                                            get_ref_luma(p), osd_changed);
        if (!render_ok)
            MP_WARN(p, "EDR Gamma-2.2 OSD composite failed, falling back.\n");
    } else if (osd_changed) {
        p->edr_osd_cache_valid = false;
    }
#endif
    if (!render_ok)
        render_ok = pl_render_image_mix(active_rr, &mix, &render_target, &active_params);
    stats_time_end(p->stats, "render");
    if (!render_ok) {
        MP_ERR(p, "Failed rendering frame!\n");
        goto done;
    }

    if (!use_fallback && !p->paused && !frame->still && !p->live_resize &&
        p->ra_ctx && p->ra_ctx->vo)
    {
        int64_t gpu_ns = 0;
        for (int i = 0; i < p->perf_fresh.count; i++)
            gpu_ns += (int64_t)p->perf_fresh.info[i].last;
        for (int i = 0; i < p->perf_redraw.count; i++)
            gpu_ns += (int64_t)p->perf_redraw.info[i].last;
        if (gpu_ns > 0)
            vo_report_gpu_time(p->ra_ctx->vo, gpu_ns);
    }

    struct pl_frame ref_frame;
    pl_frames_infer_mix(active_rr, &mix, &target, &ref_frame);

    if (start_warmup && mix.num_frames > 0) {
        const struct pl_frame *src0 = pl_frame_mix_current(&mix);
        if (!src0)
            src0 = mix.frames[0];
        pl_tex real_dst_tex = swframe->fbo;
        bool dst_flipped = render_target.planes[0].flipped;
        struct pl_bit_encoding dst_bits = render_target.repr.bits;
#if HAVE_COCOA
        if (use_edr_srgb_osd && p->edr_video_tex) {
            real_dst_tex = p->edr_video_tex;
            dst_flipped = false;
            dst_bits = (struct pl_bit_encoding){0};
        }
#endif
        uint64_t key = warmup_key;
        bool have_key = key != 0;
        if (!have_key && real_dst_tex) {
            have_key = bg_compute_pipeline_key(p, src0, &render_target, &params,
                                               real_dst_tex->params.format,
                                               real_dst_tex->params.storable,
                                               real_dst_tex->params.renderable,
                                               dst_flipped, dst_bits, edr_use_hook,
                                               mix_two, &key);
        }
        if (have_key && !bg_warmed_contains(p, key) && real_dst_tex) {
            if (!bg_warmup_start(p, key, src0, &render_target, &params,
                                 real_dst_tex, dst_flipped, dst_bits,
                                 edr_active, edr_use_hook, use_edr_srgb_osd,
                                 mix_two))
            {
                bg_warmed_insert(p, key);
            }
        }
    } else if (!use_fallback && !bg_active && !p->live_resize &&
               !(p->scrub_active && p->paused) && mix.num_frames > 0 &&
               needs_async_warmup(&params))
    {
        // Record pipeline keys compiled synchronously by p->rr (e.g. redraw after
        // scrub exit or resize) so the next fresh frame doesn't drop to fallback_rr.
        const struct pl_frame *src0 = pl_frame_mix_current(&mix);
        if (!src0)
            src0 = mix.frames[0];
        pl_tex real_dst_tex = swframe->fbo;
        bool dst_flipped = render_target.planes[0].flipped;
        struct pl_bit_encoding dst_bits = render_target.repr.bits;
#if HAVE_COCOA
        if (use_edr_srgb_osd && p->edr_video_tex) {
            real_dst_tex = p->edr_video_tex;
            dst_flipped = false;
            dst_bits = (struct pl_bit_encoding){0};
        }
#endif
        uint64_t key = 0;
        if (real_dst_tex &&
            bg_compute_pipeline_key(p, src0, &render_target, &params,
                                    real_dst_tex->params.format,
                                    real_dst_tex->params.storable,
                                    real_dst_tex->params.renderable,
                                    dst_flipped, dst_bits, edr_use_hook,
                                    mix_two, &key))
        {
            bg_warmed_insert(p, key);
        }
    }

    *target_params = (struct mp_image_params){
        .imgfmt_name = swframe->fbo->params.format
                        ? swframe->fbo->params.format->name : NULL,
        .w = mp_rect_w(p->dst),
        .h = mp_rect_h(p->dst),
        .color = target.color,
        .repr = target.repr,
        .rotate = target.rotation,
    };

    p->is_interpolated = pts_offset != 0 && mix.num_frames > 1;
    valid = true;
    // fall through

done:
    if (!valid) // clear with purple to indicate error
        pl_tex_clear(gpu, swframe->fbo, (float[4]){ 0.5, 0.0, 1.0, 1.0 });

    pl_gpu_flush(gpu);
    return valid;
}

bool mppl_video_refresh_pending_osd(struct mppl_video *p, struct vo_frame *frame,
                                    const struct pl_swapchain_frame *swframe, int fb_depth,
                                    const struct pl_color_space *hint,
                                    struct mp_image_params *target_params)
{
    p->osd_refresh_only = true;
    bool ok = mppl_video_render_frame(p, frame, swframe, fb_depth, hint, target_params);
    p->osd_refresh_only = false;
    return ok;
}

bool mppl_video_check_format(struct mppl_video *p, int format)
{
    if (ra_hwdec_get(&p->hwdec_ctx, format))
        return true;

    bool supported = format_supported(p, format, false);
    if (!supported)
        supported = format_supported(p, format, true);

    return supported;
}

void mppl_video_resize(struct mppl_video *p, struct mp_rect src, struct mp_rect dst,
                       struct mp_osd_res osd)
{
    if (mp_rect_equals(&p->src, &src) &&
        mp_rect_equals(&p->dst, &dst) &&
        osd_res_equals(p->osd_res, osd))
        return;

    p->osd_sync++;
    p->osd_res = osd;
    p->src = src;
    p->dst = dst;
}

void mppl_video_config(struct mppl_video *p, struct mp_image_params *params)
{
    p->image_params = *params;
}

// Takes over ownership of `icc`. Can be used to unload profile (icc.len == 0)
bool mppl_video_set_icc_profile(struct mppl_video *p, struct bstr icc)
{
    bg_warmup_wait(p);

    struct pl_icc_profile profile = {
        .data = icc.start,
        .len  = icc.len,
    };

    pl_icc_profile_compute_signature(&profile);

    bool ok = pl_icc_update(p->pllog, &p->icc_profile, &profile, &p->icc_params);
    talloc_free(icc.start);
    return ok;
}

bool mppl_video_icc_auto_enabled(struct mppl_video *p)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    return opts->icc_opts && opts->icc_opts->profile_auto && !p->icc_path;
}

void mppl_video_screenshot(struct mppl_video *p, struct voctrl_screenshot *args)
{
    pl_options pars = p->pars;
    pl_gpu gpu = p->gpu;
    pl_tex fbo = NULL;
    args->res = NULL;

    pl_renderer shot_rr = p->rr;
    if (args->max_dim > 0 && bg_warmup_poll(p)) {
        if (!p->fallback_rr)
            p->fallback_rr = pl_renderer_create(p->pllog, gpu);
        if (p->fallback_rr)
            shot_rr = p->fallback_rr;
        else
            bg_warmup_wait(p);
    } else if (args->max_dim <= 0) {
        bg_warmup_wait(p);
    }

    update_options(p);
    struct pl_render_params params = pars->params;
    params.info_callback = NULL;
    params.skip_caching_single_frame = true;
    params.preserve_mixing_cache = false;
    params.frame_mixer = NULL;

    struct pl_peak_detect_params peak_params;
    if (args->max_dim > 0) {
        // Lightweight GPU thumbnail path: skip heavy user shaders/deband/dither/peak-detect
        // while keeping libplacebo color management & HDR->SDR tone-mapping intact.
        params.hooks = NULL;
        params.num_hooks = 0;
        params.deband_params = NULL;
        params.dither_params = NULL;
        params.peak_detect_params = NULL;
        params.upscaler = NULL;
        params.downscaler = &pl_filter_bilinear;
    } else if (params.peak_detect_params) {
        peak_params = *params.peak_detect_params;
        params.peak_detect_params = &peak_params;
        peak_params.allow_delayed = false;
    }

    // Retrieve the current frame from the frame queue
    struct pl_frame_mix mix;
    enum pl_queue_status status;
    struct pl_queue_params qparams = *pl_queue_params(
        .pts = p->last_pts,
        .drift_compensation = 0,
    );
    status = pl_queue_update(p->queue, &mix, &qparams);
    mp_assert(status != PL_QUEUE_EOF);
    if (status == PL_QUEUE_ERR) {
        MP_ERR(p, "Unknown error occurred while trying to take screenshot!\n");
        return;
    }
    if (!mix.num_frames) {
        if (args->max_dim > 0) {
            MP_VERBOSE(p, "No frames available for thumbnail yet.\n");
        } else {
            MP_ERR(p, "No frames available to take screenshot of, is a file loaded?\n");
        }
        return;
    }

    // Passing an interpolation radius of 0 guarantees that the first frame in
    // the resulting mix is the correct frame for this PTS
    struct pl_frame image = *(struct pl_frame *) mix.frames[0];
    struct mp_image *mpi = image.user_data;

    // Clear reference luminance before taking a screenshot, we want screenshot
    // to be independent of the system reference luminance.
    if (!pl_color_transfer_is_hdr(image.color.transfer))
        image.color.hdr.max_luma = 0;

    // The display profile does not apply to video screenshots either.
    if (!args->scaled && image.color.transfer == PL_COLOR_TRC_SRGB)
        image.color.transfer = get_srgb_input_trc(p, NULL);

    struct mp_rect src = p->src, dst = p->dst;
    struct mp_osd_res osd = p->osd_res;
    if (!args->scaled) {
        int w, h;
        mp_image_params_get_dsize(&mpi->params, &w, &h);
        if (w < 1 || h < 1)
            return;

        if (args->max_dim > 0 && (w > args->max_dim || h > args->max_dim)) {
            if (w >= h) {
                h = MPMAX(2, (int)((int64_t)h * args->max_dim / w) & ~1);
                w = args->max_dim;
            } else {
                w = MPMAX(2, (int)((int64_t)w * args->max_dim / h) & ~1);
                h = args->max_dim;
            }
        }

        int src_w = mpi->params.w;
        int src_h = mpi->params.h;
        src = (struct mp_rect) {0, 0, src_w, src_h};
        dst = (struct mp_rect) {0, 0, w, h};

        if (mp_image_crop_valid(&mpi->params))
            src = mpi->params.crop;

        if (mpi->params.rotate % 180 == 90) {
            MPSWAP(int, w, h);
            MPSWAP(int, src_w, src_h);
        }
        mp_rect_rotate(&src, src_w, src_h, mpi->params.rotate);
        mp_rect_rotate(&dst, w, h, mpi->params.rotate);

        osd = (struct mp_osd_res) {
            .display_par = 1.0,
            .w = mp_rect_w(dst),
            .h = mp_rect_h(dst),
        };
    }

    // Create target FBO, try high bit depth first
    int mpfmt;
    for (int depth = args->high_bit_depth ? 16 : 8; depth; depth -= 8) {
        if (depth == 16) {
            mpfmt = IMGFMT_RGBA64;
        } else {
            mpfmt = p->ra_ctx->opts.want_alpha ? IMGFMT_RGBA : IMGFMT_RGB0;
        }
        pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, depth, depth,
                                 PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
        if (!fmt)
            continue;

        fbo = pl_tex_create(gpu, pl_tex_params(
            .w = osd.w,
            .h = osd.h,
            .format = fmt,
            .blit_dst = true,
            .renderable = true,
            .host_readable = true,
            .storable = fmt->caps & PL_FMT_CAP_STORABLE,
        ));
        if (fbo)
            break;
    }

    if (!fbo) {
        MP_ERR(p, "Failed creating target FBO for screenshot!\n");
        return;
    }

    struct pl_frame target = {
        .repr = pl_color_repr_rgb,
        .num_planes = 1,
        .planes[0] = {
            .texture = fbo,
            .components = 4,
            .component_mapping = {0, 1, 2, 3},
        },
    };

    const struct gl_video_opts *opts = p->opts_cache->opts;
    if (args->scaled) {
        // Apply target LUT, ICC profile and CSP override only in window mode
        apply_target_options(p, &target, 0, false, 0, NULL);
    } else if (args->native_csp) {
        target.color = image.color;
    } else {
        target.color = pl_color_space_srgb;
    }

    // sRGB reference display is pure 2.2 power function, see IEC 61966-2-1-1999.
    // Round-trip back to sRGB if the source is also sRGB. In other cases, we
    // use piecewise sRGB transfer function, as this is likely the be expected
    // for file encoding.
    if (opts->treat_srgb_as_power22 & 1 &&
        target.color.transfer == PL_COLOR_TRC_SRGB &&
        mpi->params.color.transfer == PL_COLOR_TRC_SRGB)
    {
        target.color.transfer = PL_COLOR_TRC_GAMMA22;
    }

    apply_crop(&image, src, mpi->params.w, mpi->params.h);
    apply_crop(&target, dst, fbo->params.w, fbo->params.h);
    update_tm_viz(&pars->color_map_params, &target);

    int osd_flags = 0;
    if (!args->subs)
        osd_flags |= OSD_DRAW_OSD_ONLY;
    if (!args->osd)
        osd_flags |= OSD_DRAW_SUB_ONLY;

    struct frame_priv *fp = mpi->priv;
    if (args->max_dim > 0 && !args->subs && !args->osd) {
        image.num_overlays = 0;
        target.num_overlays = 0;
    } else if (opts->blend_subs) {
        float w = pl_rect_w(opts->blend_subs == BLEND_SUBS_VIDEO ? image.crop : target.crop);
        float h = pl_rect_h(opts->blend_subs == BLEND_SUBS_VIDEO ? image.crop : target.crop);
        float rx = w / pl_rect_w(image.crop);
        float ry = h / pl_rect_h(image.crop);
        struct mp_osd_res res = {
            .w = w,
            .h = h,
            .ml = -image.crop.x0 * rx,
            .mr = (image.crop.x1 - p->image_params.w) * rx,
            .mt = -image.crop.y0 * ry,
            .mb = (image.crop.y1 - p->image_params.h) * ry,
            .display_par = 1.0,
        };
        enum pl_overlay_coords rel = opts->blend_subs == BLEND_SUBS_VIDEO
            ? PL_OVERLAY_COORDS_SRC_CROP : PL_OVERLAY_COORDS_DST_CROP;
        update_overlays(p, res, osd_flags,
                        rel, &fp->subs, &image, mpi,
                        mpi->params.stereo3d, 0, false);
        fp->osd_sync = 0;
    } else {
        // Disable overlays when blend_subs is disabled
        update_overlays(p, osd, osd_flags, PL_OVERLAY_COORDS_DST_FRAME,
                        &p->osd_state, &target, mpi,
                        mpi->params.stereo3d, 0, false);
        image.num_overlays = 0;
    }

    if (!pl_render_image(shot_rr, &image, &target, &params)) {
        MP_ERR(p, "Failed rendering frame!\n");
        goto done;
    }

    args->res = mp_image_alloc(mpfmt, fbo->params.w, fbo->params.h);
    if (!args->res)
        goto done;

    args->res->params.color.primaries = target.color.primaries;
    args->res->params.color.transfer = target.color.transfer;
    args->res->params.repr.levels = target.repr.levels;
    args->res->params.color.hdr = target.color.hdr;
    if (args->scaled || args->max_dim > 0)
        args->res->params.p_w = args->res->params.p_h = 1;

    bool ok = pl_tex_download(gpu, pl_tex_transfer_params(
        .tex = fbo,
        .ptr = args->res->planes[0],
        .row_pitch = args->res->stride[0],
    ));

    if (!ok)
        TA_FREEP(&args->res);

    // fall through
done:
    pl_tex_destroy(gpu, &fbo);
}

static inline void copy_frame_info_to_mp(struct frame_info *pl,
                                         struct mp_frame_perf *mp,
                                         struct mp_pass_perf *hwdec_perf,
                                         struct mp_pass_perf *sw_upload_perf)
{
    static_assert(MP_ARRAY_SIZE(pl->info) == MP_ARRAY_SIZE(mp->perf), "");
    mp_assert(pl->count <= VO_PASS_PERF_MAX);

    struct mp_pass_perf *perf = mp->perf;
    char (*desc)[VO_PASS_DESC_MAX_LEN] = mp->desc;
    struct mp_pass_perf *perf_end = perf + VO_PASS_PERF_MAX;

    if (hwdec_perf && hwdec_perf->count > 0) {
        *perf++ = *hwdec_perf;
        snprintf(*desc, sizeof(*desc), "map frame (hwdec)");
        desc++;
    }

    if (sw_upload_perf && sw_upload_perf->count > 0) {
        *perf++ = *sw_upload_perf;
        snprintf(*desc, sizeof(*desc), "upload frame");
        desc++;
    }

    for (int i = 0; i < pl->count && perf < perf_end; ++i) {
        const struct pl_dispatch_info *pass = &pl->info[i];

        static_assert(VO_PERF_SAMPLE_COUNT >= MP_ARRAY_SIZE(pass->samples), "");
        mp_assert(pass->num_samples <= MP_ARRAY_SIZE(pass->samples));

        perf->count = MPMIN(pass->num_samples, VO_PERF_SAMPLE_COUNT);
        memcpy(perf->samples, pass->samples, perf->count * sizeof(pass->samples[0]));
        perf->last = pass->last;
        perf->peak = pass->peak;
        perf->avg = pass->average;

        strncpy(*desc, pass->shader->description, sizeof(*desc) - 1);
        (*desc)[sizeof(*desc) - 1] = '\0';
        perf++;
        desc++;
    }

    mp->count = perf - mp->perf;
}

static bool want_alpha(const struct gl_video_opts *gl_opts, const struct gl_next_opts *next_opts)
{
    bool border_alpha = (next_opts->border_background == BACKGROUND_COLOR &&
                         gl_opts->background_color.a != 255) ||
                         next_opts->border_background == BACKGROUND_NONE;
    return (gl_opts->background == BACKGROUND_COLOR &&
            gl_opts->background_color.a != 255) ||
            gl_opts->background == BACKGROUND_NONE ||
            border_alpha;
}

bool mppl_video_want_alpha(struct mppl_video *p)
{
    return want_alpha(p->opts_cache->opts, p->next_opts);
}

// For the context, which is created before the renderer and its option cache
bool mppl_video_opts_want_alpha(struct mpv_global *global)
{
    void *tmp = talloc_new(NULL);
    bool res = want_alpha(mp_get_config_group(tmp, global, &gl_video_conf),
                          mp_get_config_group(tmp, global, &gl_next_conf));
    talloc_free(tmp);
    return res;
}

void mppl_video_reload_options(struct mppl_video *p)
{
    // Special case for --image-lut which requires a full reset.
    int old_type = p->next_opts->image_lut.type;
    update_options(p);
    struct user_lut image_lut = p->next_opts->image_lut;
    p->want_reset |= image_lut.opt && ((!image_lut.path && image_lut.opt) ||
                     (image_lut.path && strcmp(image_lut.path, image_lut.opt)) ||
                     (old_type != image_lut.type));
}

void mppl_video_configure_queue(struct mppl_video *p, struct vo *vo)
{
    // pl_queue also retains past frames for the symmetric mixing window,
    vo_set_queue_params(vo, 0, p->req_frames, 2 * p->req_frames - 1);
}

void mppl_video_set_paused(struct mppl_video *p, bool paused)
{
    p->paused = paused;
}

void mppl_video_set_live_resize(struct mppl_video *p, bool live_resize)
{
    p->live_resize = live_resize;
}

void mppl_video_set_scrub_active(struct mppl_video *p, bool scrub_active)
{
    if (p->scrub_active && !scrub_active)
        p->flush_cache = true;
    p->scrub_active = scrub_active;
}

bool mppl_video_showing_interpolated_frame(struct mppl_video *p)
{
    return p->is_interpolated;
}

void mppl_video_reset(struct mppl_video *p)
{
    // Defer until the first new frame (unique ID) actually arrives
    p->want_seek_reset = true;
}

// Drop the queued frames and what was mapped for them.
void mppl_video_flush(struct mppl_video *p)
{
    reset_queue(p, true);
    slot_uninit(p, &p->hwdec);
    slot_uninit(p, &p->el_hwdec);
}

void mppl_video_perfdata(struct mppl_video *p, struct voctrl_performance_data *perf)
{
    copy_frame_info_to_mp(&p->perf_fresh, &perf->fresh, &p->hwdec.perf, &p->sw_upload_perf);
    copy_frame_info_to_mp(&p->perf_redraw, &perf->redraw, NULL, NULL);
    copy_frame_info_to_mp(&p->perf_motion, &perf->motion, NULL, NULL);
}

void mppl_video_load_hwdecs(struct mppl_video *p, struct mp_hwdec_devices *devs,
                            struct hwdec_imgfmt_request *params)
{
    ra_hwdec_ctx_load_fmt(&p->hwdec_ctx, devs, params);
}

static char *cache_filepath(void *ta_ctx, char *dir, const char *prefix, uint64_t key)
{
    bstr filename = {0};
    bstr_xappend_asprintf(ta_ctx, &filename, "%s_%016" PRIx64, prefix, key);
    return mp_path_join_bstr(ta_ctx, bstr0(dir), filename);
}

static pl_cache_obj cache_load_obj(void *p, uint64_t key)
{
    struct cache *c = p;
    void *ta_ctx = talloc_new(NULL);
    pl_cache_obj obj = {0};

    if (!c->dir)
        goto done;

    char *filepath = cache_filepath(ta_ctx, c->dir, c->name, key);
    if (!filepath)
        goto done;

    mp_mutex_lock(&c->lock);
    if (stat(filepath, &(struct stat){0})) {
        mp_mutex_unlock(&c->lock);
        goto done;
    }

    int64_t load_start = mp_time_ns();
    struct bstr data = stream_read_file(filepath, ta_ctx, c->global, STREAM_MAX_READ_SIZE);
    int64_t load_end = mp_time_ns();
    mp_mutex_unlock(&c->lock);
    MP_DBG(c, "%s: key(%" PRIx64 "), size(%zu), load time(%.3f ms)\n",
           __func__, key, data.len,
           MP_TIME_NS_TO_MS(load_end - load_start));

    obj = (pl_cache_obj){
        .key = key,
        .data = talloc_steal(NULL, data.start),
        .size = data.len,
        .free = talloc_free,
    };

done:
    talloc_free(ta_ctx);
    return obj;
}

static void cache_save_obj(void *p, pl_cache_obj obj)
{
    struct cache *c = p;
    void *ta_ctx = talloc_new(NULL);

    if (!c->dir)
        goto done;

    char *filepath = cache_filepath(ta_ctx, c->dir, c->name, obj.key);
    if (!filepath)
        goto done;

    mp_mutex_lock(&c->lock);
    if (!obj.data || !obj.size) {
        unlink(filepath);
        mp_mutex_unlock(&c->lock);
        goto done;
    }

    // Don't save if already exists
    struct stat st;
    if (!stat(filepath, &st) && st.st_size == obj.size) {
        mp_mutex_unlock(&c->lock);
        MP_DBG(c, "%s: key(%"PRIx64"), size(%zu)\n", __func__, obj.key, obj.size);
        goto done;
    }

    int64_t save_start = mp_time_ns();
    mp_save_to_file(filepath, obj.data, obj.size);
    int64_t save_end = mp_time_ns();
    mp_mutex_unlock(&c->lock);
    MP_DBG(c, "%s: key(%" PRIx64 "), size(%zu), save time(%.3f ms)\n",
           __func__, obj.key, obj.size,
           MP_TIME_NS_TO_MS(save_end - save_start));

done:
    talloc_free(ta_ctx);
}

static void cache_init(struct mppl_video *p, struct cache *cache, size_t max_size,
                       const char *dir_opt)
{
    const char *name = cache == &p->shader_cache ? "shader" : "icc";
    const size_t limit = cache == &p->shader_cache ? 128 << 20 : 1536 << 20;

    char *dir;
    if (dir_opt && dir_opt[0]) {
        dir = mp_get_user_path(p, p->global, dir_opt);
    } else {
        dir = mp_find_user_file(p, p->global, "cache", "");
    }
    if (!dir || !dir[0])
        return;

    mp_mkdirp(dir);
    *cache = (struct cache){
        .log        = p->log,
        .global     = p->global,
        .dir        = dir,
        .name       = name,
        .size_limit = limit,
    };
    mp_mutex_init(&cache->lock);
    cache->cache = pl_cache_create(pl_cache_params(
        .log = p->pllog,
        .get = cache_load_obj,
        .set = cache_save_obj,
        .priv = cache
    ));
}

struct file_entry {
    char *filepath;
    size_t size;
    time_t atime;
};

static int compare_atime(const void *a, const void *b)
{
    return (((struct file_entry *)b)->atime - ((struct file_entry *)a)->atime);
}

static void cache_uninit(struct mppl_video *p, struct cache *cache)
{
    if (!cache->cache)
        return;

    void *ta_ctx = talloc_new(NULL);
    struct file_entry *files = NULL;
    size_t num_files = 0;
    mp_assert(cache->dir);
    mp_assert(cache->name);

    DIR *d = opendir(cache->dir);
    if (!d)
        goto done;

    struct dirent *dir;
    while ((dir = readdir(d)) != NULL) {
        char *filepath = mp_path_join(ta_ctx, cache->dir, dir->d_name);
        if (!filepath)
            continue;
        struct stat filestat;
        if (stat(filepath, &filestat))
            continue;
        if (!S_ISREG(filestat.st_mode))
            continue;
        bstr fname = bstr0(dir->d_name);
        if (!bstr_eatstart0(&fname, cache->name))
            continue;
        if (!bstr_eatstart0(&fname, "_"))
            continue;
        if (fname.len != 16) // %016x
            continue;
        MP_TARRAY_APPEND(ta_ctx, files, num_files,
                         (struct file_entry){
                             .filepath = filepath,
                             .size     = filestat.st_size,
                             .atime    = filestat.st_atime,
                         });
    }
    closedir(d);

    if (!num_files)
        goto done;

    qsort(files, num_files, sizeof(struct file_entry), compare_atime);

    time_t t = time(NULL);
    size_t cache_size = 0;
    size_t cache_limit = cache->size_limit ? cache->size_limit : SIZE_MAX;
    for (int i = 0; i < num_files; i++) {
        // Remove files that exceed the size limit but are older than one day.
        // This allows for temporary maintaining a larger cache size while
        // adjusting the configuration. The cache will be cleared the next day
        // for unused entries. We don't need to be overly aggressive with cache
        // cleaning; in most cases, it will not grow much, and in others, it may
        // actually be useful to cache more.
        cache_size += files[i].size;
        double rel_use = difftime(t, files[i].atime);
        if (cache_size > cache_limit && rel_use > 60 * 60 * 24) {
            MP_VERBOSE(p, "Removing %s | size: %9zu bytes | last used: %9d seconds ago\n",
                       files[i].filepath, files[i].size, (int)rel_use);
            unlink(files[i].filepath);
        }
    }

done:
    talloc_free(ta_ctx);
    pl_cache_destroy(&cache->cache);
    mp_mutex_destroy(&cache->lock);
}

void mppl_video_uninit(struct mppl_video *p)
{
    // Stop and join any in-flight background shader warm-up first so p->rr,
    // user hooks, caches, LUTs, and ICC objects remain valid until exit.
    bg_warmup_uninit(p);

    // Drain any in-flight uploads.
    pl_gpu_finish(p->gpu);

    pl_queue_destroy(&p->queue); // destroy this first
    for (int i = 0; i < MP_ARRAY_SIZE(p->osd_state.entries); i++) {
        pl_tex_destroy(p->gpu, &p->osd_state.entries[i].tex);
        pl_tex_destroy(p->gpu, &p->osd_state.entries[i].alpha_tex);
    }
    pl_dispatch_destroy(&p->overlay_alpha_dp);
    for (int i = 0; i < p->num_sub_tex; i++)
        pl_tex_destroy(p->gpu, &p->sub_tex[i]);
    for (int i = 0; i < p->num_user_hooks; i++) {
        pl_mpv_user_shader_destroy(&p->user_hooks[i].hook);
        pl_mpv_user_shader_destroy(&p->user_hooks[i].fallback_hook);
    }
#if HAVE_COCOA
    pl_tex_destroy(p->gpu, &p->edr_video_tex);
    pl_tex_destroy(p->gpu, &p->edr_osd_tex);
    pl_dispatch_destroy(&p->edr_osd_dp);
    pl_renderer_destroy(&p->edr_osd_rr);
#endif

    timer_pool_destroy(p->sw_upload_timer);

    slot_uninit(p, &p->hwdec);
    slot_uninit(p, &p->el_hwdec);
    ra_hwdec_ctx_uninit(&p->hwdec_ctx);

    mp_assert(p->num_dr_buffers == 0);
    mp_mutex_destroy(&p->dr_lock);

    cache_uninit(p, &p->shader_cache);
    cache_uninit(p, &p->icc_cache);

    pl_lut_free(&p->next_opts->image_lut.lut);
    pl_lut_free(&p->next_opts->lut.lut);
    pl_lut_free(&p->next_opts->target_lut.lut);

    pl_icc_close(&p->icc_profile);
    pl_icc_close(&p->image_icc);
    pl_renderer_destroy(&p->fallback_rr);
    pl_renderer_destroy(&p->rr);

    for (int i = 0; i < VO_PASS_PERF_MAX; ++i) {
        pl_shader_info_deref(&p->perf_fresh.info[i].shader);
        pl_shader_info_deref(&p->perf_redraw.info[i].shader);
        pl_shader_info_deref(&p->perf_motion.info[i].shader);
    }

    pl_options_free(&p->pars);
    talloc_free(p);
}

struct mppl_video *mppl_video_init(struct mp_log *log, struct mpv_global *global,
                                   struct gpu_ctx *ctx)
{
    struct mppl_video *p = talloc_zero(NULL, struct mppl_video);
    p->opts_cache = m_config_cache_alloc(p, global, &gl_video_conf);
    p->next_opts_cache = m_config_cache_alloc(p, global, &gl_next_conf);
    p->next_opts = p->next_opts_cache->opts;
    p->video_eq = mp_csp_equalizer_create(p, global);
    p->global = global;
    p->log = log;
    p->stats = stats_ctx_create(p, global, "vo/gpu-next");
    p->ra_ctx = ctx->ra_ctx;
    p->pllog = ctx->pllog;
    p->gpu = ctx->gpu;
    mp_mutex_init(&p->dr_lock);
    mp_mutex_init(&p->bg_lock);
    mp_cond_init(&p->bg_cond);
    mp_cond_init(&p->bg_done_cond);

    struct gl_video_opts *gl_opts = p->opts_cache->opts;
    if (gl_opts->shader_cache)
        cache_init(p, &p->shader_cache, 10 << 20, gl_opts->shader_cache_dir);
    if (gl_opts->icc_opts->cache)
        cache_init(p, &p->icc_cache, 20 << 20, gl_opts->icc_opts->cache_dir);

    pl_gpu_set_cache(p->gpu, p->shader_cache.cache);
    p->rr = pl_renderer_create(p->pllog, p->gpu);
    p->queue = pl_queue_create(p->gpu);
    p->osd_fmt[SUBBITMAP_LIBASS] = pl_find_named_fmt(p->gpu, "r8");
    p->osd_fmt[SUBBITMAP_BGRA] = pl_find_named_fmt(p->gpu, "bgra8");
    p->osd_sync = 1;

    p->pars = pl_options_alloc(p->pllog);
    update_render_options(p);
    return p;
}

void mppl_video_init_hwdecs(struct mppl_video *p, struct mp_hwdec_devices *devs,
                            bool load_all_by_default)
{
    struct gl_video_opts *gl_opts = p->opts_cache->opts;
    p->hwdec_ctx = (struct ra_hwdec_ctx) {
        .log = p->log,
        .global = p->global,
        .ra_ctx = p->ra_ctx,
    };
    ra_hwdec_ctx_init(&p->hwdec_ctx, devs, gl_opts->hwdec_interop, load_all_by_default);
}

void mppl_video_set_osd_source(struct mppl_video *p, struct osd_state *osd)
{
    p->osd = osd;
}

static const struct pl_filter_config *map_scaler(struct mppl_video *p,
                                                 enum scaler_unit unit)
{
    const struct pl_filter_preset fixed_scalers[] = {
        { "bilinear",       &pl_filter_bilinear },
        { "bicubic_fast",   &pl_filter_bicubic },
        { "nearest",        &pl_filter_nearest },
        { "oversample",     &pl_filter_oversample },
        {0},
    };

    const struct pl_filter_preset fixed_frame_mixers[] = {
        { "linear",         &pl_filter_bilinear },
        { "oversample",     &pl_filter_oversample },
        {0},
    };

    const struct pl_filter_preset *fixed_presets =
        unit == SCALER_TSCALE ? fixed_frame_mixers : fixed_scalers;

    const struct gl_video_opts *opts = p->opts_cache->opts;
    const struct scaler_config *cfg = &opts->scaler[unit];
    struct scaler_config tmp;
    if (cfg->kernel.function == SCALER_INHERIT) {
        tmp = *cfg;
        scaler_conf_merge(&tmp, &opts->scaler[SCALER_SCALE], unit);
        cfg = &tmp;
    }

    const char *kernel_name = m_opt_choice_str(cfg->kernel.functions,
                                               cfg->kernel.function);

    for (int i = 0; fixed_presets[i].name; i++) {
        if (strcmp(kernel_name, fixed_presets[i].name) == 0)
            return fixed_presets[i].filter;
    }

    // Attempt loading filter preset first, fall back to raw filter function
    struct scaler_params *par = &p->scalers[unit];
    const struct pl_filter_preset *preset;
    const struct pl_filter_function_preset *fpreset;
    if ((preset = pl_find_filter_preset(kernel_name))) {
        par->config = *preset->filter;
    } else if ((fpreset = pl_find_filter_function_preset(kernel_name))) {
        par->config = (struct pl_filter_config) {
            .kernel = fpreset->function,
            .params[0] = fpreset->function->params[0],
            .params[1] = fpreset->function->params[1],
        };
    } else {
        MP_ERR(p, "Failed mapping filter function '%s', no libplacebo analog?\n",
               kernel_name);
        return &pl_filter_bilinear;
    }

    const struct pl_filter_function_preset *wpreset;
    if ((wpreset = pl_find_filter_function_preset(
             m_opt_choice_str(cfg->window.functions, cfg->window.function)))) {
        par->config.window = wpreset->function;
        par->config.wparams[0] = wpreset->function->params[0];
        par->config.wparams[1] = wpreset->function->params[1];
    }

    for (int i = 0; i < 2; i++) {
        if (!isnan(cfg->kernel.params[i]))
            par->config.params[i] = cfg->kernel.params[i];
        if (!isnan(cfg->window.params[i]))
            par->config.wparams[i] = cfg->window.params[i];
    }

    par->config.clamp = cfg->clamp;
    if (cfg->antiring > 0.0)
        par->config.antiring = cfg->antiring;
    if (cfg->kernel.blur > 0.0)
        par->config.blur = cfg->kernel.blur;
    if (cfg->kernel.taper > 0.0)
        par->config.taper = cfg->kernel.taper;
    if (cfg->radius > 0.0) {
        if (par->config.kernel->resizable) {
            par->config.radius = cfg->radius;
        } else {
            MP_WARN(p, "Filter radius specified but filter '%s' is not "
                    "resizable, ignoring\n", kernel_name);
        }
    }

    return &par->config;
}

static const struct pl_hook *load_hook(struct mppl_video *p, const char *path)
{
    if (!path || !path[0])
        return NULL;

    for (int i = 0; i < p->num_user_hooks; i++) {
        if (strcmp(p->user_hooks[i].path, path) == 0)
            return p->user_hooks[i].hook;
    }

    char *fname = mp_get_user_path(NULL, p->global, path);
    bstr shader = stream_read_file(fname, p, p->global, 1000000000); // 1GB
    talloc_free(fname);

    const struct pl_hook *hook = NULL;
    const struct pl_hook *fallback_hook = NULL;
    if (shader.len) {
        hook = pl_mpv_user_shader_parse(p->gpu, shader.start, shader.len);
        if (hook && !(hook->stages & fallback_skip_hook_stages))
            fallback_hook = pl_mpv_user_shader_parse(p->gpu, shader.start, shader.len);
    }

    MP_TARRAY_APPEND(p, p->user_hooks, p->num_user_hooks, (struct user_hook) {
        .path = talloc_strdup(p, path),
        .hook = hook,
        .fallback_hook = fallback_hook,
    });

    return hook;
}

static void update_icc_opts(struct mppl_video *p, const struct mp_icc_opts *opts)
{
    if (!opts)
        return;

    if (p->use_embedded_icc != opts->use_embedded) {
        p->use_embedded_icc = opts->use_embedded;
        p->want_reset = true;
    }

    if (!opts->profile_auto && !p->icc_path) {
        // Un-set any auto-loaded profiles if icc-profile-auto was disabled
        mppl_video_set_icc_profile(p, (bstr) {0});
    }

    int s_r = 0, s_g = 0, s_b = 0;
    gl_parse_3dlut_size(opts->size_str, &s_r, &s_g, &s_b);
    p->icc_params = pl_icc_default_params;
    p->icc_params.intent = opts->intent;
    p->icc_params.size_r = s_r;
    p->icc_params.size_g = s_g;
    p->icc_params.size_b = s_b;
    p->icc_params.cache = p->icc_cache.cache;

    if (!opts->profile || !opts->profile[0]) {
        // No profile enabled, un-load any existing profiles
        mppl_video_set_icc_profile(p, (bstr) {0});
        TA_FREEP(&p->icc_path);
        return;
    }

    if (p->icc_path && strcmp(opts->profile, p->icc_path) == 0)
        return; // ICC profile hasn't changed

    char *fname = mp_get_user_path(NULL, p->global, opts->profile);
    MP_VERBOSE(p, "Opening ICC profile '%s'\n", fname);
    struct bstr icc = stream_read_file(fname, p, p->global, 100000000); // 100 MB
    talloc_free(fname);
    mppl_video_set_icc_profile(p, icc);

    // Update cached path
    talloc_replace(p, p->icc_path, opts->profile);
}

static void update_lut(struct mppl_video *p, struct user_lut *lut)
{
    if (!lut->opt || !lut->opt[0]) {
        pl_lut_free(&lut->lut);
        TA_FREEP(&lut->path);
        return;
    }

    if (lut->path && strcmp(lut->path, lut->opt) == 0)
        return; // no change

    // Update cached path
    pl_lut_free(&lut->lut);
    talloc_replace(p, lut->path, lut->opt);

    // Load LUT file
    char *fname = mp_get_user_path(NULL, p->global, lut->path);
    MP_VERBOSE(p, "Loading custom LUT '%s'\n", fname);
    const int lut_max_size = 1536 << 20; // 1.5 GiB, matches lut cache limit
    struct bstr lutdata = stream_read_file(fname, NULL, p->global, lut_max_size);
    if (!lutdata.len) {
        MP_ERR(p, "Failed to read LUT data from %s, make sure it's a valid file "
                  "and smaller or equal to %d bytes\n", fname, lut_max_size);
    } else {
        lut->lut = pl_lut_parse_cube(p->pllog, lutdata.start, lutdata.len);
    }
    talloc_free(fname);
    talloc_free(lutdata.start);
}

static void update_hook_opts_dynamic(struct mppl_video *p, const struct pl_hook *hook,
                                     const struct mp_image *mpi)
{
    for (int i = 0; i < hook->num_parameters; i++) {
        double val;
        const struct pl_hook_par *hp = &hook->parameters[i];
        if (!gpu_get_auto_param(mpi, bstr0(hp->name), &val))
            continue;

        switch (hp->type) {
        case PL_VAR_FLOAT: hp->data->f = val; break;
        case PL_VAR_SINT:  hp->data->i = lrint(val); break;
        case PL_VAR_UINT:  hp->data->u = lrint(val); break;
        }
    }
}

static void update_hook_opts(struct mppl_video *p, char **opts, const char *shaderpath,
                             const struct pl_hook *hook)
{
    for (int i = 0; i < hook->num_parameters; i++) {
        const struct pl_hook_par *hp = &hook->parameters[i];
        memcpy(hp->data, &hp->initial, sizeof(*hp->data));
    }

    if (!opts)
        return;

    struct bstr shadername = mp_strip_ext(mp_basename_bstr(bstr0(shaderpath)));

    for (int n = 0; opts[n * 2]; n++) {
        struct bstr k = bstr0(opts[n * 2 + 0]);
        struct bstr v = bstr0(opts[n * 2 + 1]);
        int pos;
        if ((pos = bstrchr(k, '/')) >= 0) {
            if (!bstr_equals(bstr_splice(k, 0, pos), shadername))
                continue;
            k = bstr_cut(k, pos + 1);
        }

        for (int i = 0; i < hook->num_parameters; i++) {
            const struct pl_hook_par *hp = &hook->parameters[i];
            if (!bstr_equals0(k, hp->name) != 0)
                continue;

            m_option_t opt = {
                .name = hp->name,
            };

            if (hp->names) {
                for (int j = hp->minimum.i; j <= hp->maximum.i; j++) {
                    if (bstr_equals0(v, hp->names[j])) {
                        hp->data->i = j;
                        goto next_hook;
                    }
                }
            }

            switch (hp->type) {
            case PL_VAR_FLOAT:
                opt.type = &m_option_type_float;
                opt.min = hp->minimum.f;
                opt.max = hp->maximum.f;
                break;
            case PL_VAR_SINT:
                opt.type = &m_option_type_int;
                opt.min = hp->minimum.i;
                opt.max = hp->maximum.i;
                break;
            case PL_VAR_UINT:
                opt.type = &m_option_type_int;
                opt.min = MPMIN(hp->minimum.u, INT_MAX);
                opt.max = MPMIN(hp->maximum.u, INT_MAX);
                break;
            }

            if (!opt.type)
                goto next_hook;

            opt.type->parse(p->log, &opt, k, v, hp->data);
            goto next_hook;
        }

    next_hook:;
    }
}

static void update_render_options(struct mppl_video *p)
{
    pl_options pars = p->pars;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    pars->params.background_color[0] = opts->background_color.r / 255.0;
    pars->params.background_color[1] = opts->background_color.g / 255.0;
    pars->params.background_color[2] = opts->background_color.b / 255.0;
    pars->params.background_transparency = 1 - opts->background_color.a / 255.0;
    pars->params.skip_anti_aliasing = !opts->correct_downscaling;
    pars->params.disable_linear_scaling = !opts->linear_downscaling && !opts->linear_upscaling;
    pars->params.disable_fbos = opts->dumb_mode == 1;

    static const int map_background_types[] = {
        [BACKGROUND_NONE]  = PL_CLEAR_SKIP,
        [BACKGROUND_COLOR] = PL_CLEAR_COLOR,
        [BACKGROUND_TILES] = PL_CLEAR_TILES,
        [BACKGROUND_BLUR]  = PL_CLEAR_BLUR,
    };
    pars->params.background = map_background_types[opts->background];
    pars->params.border = map_background_types[p->next_opts->border_background];
    pars->params.blur_radius = p->next_opts->background_blur_radius;
    pars->params.tile_size = opts->background_tile_size * 2;
    for (int i = 0; i < 2; ++i) {
        pars->params.tile_colors[i][0] = opts->background_tile_color[i].r / 255.0f;
        pars->params.tile_colors[i][1] = opts->background_tile_color[i].g / 255.0f;
        pars->params.tile_colors[i][2] = opts->background_tile_color[i].b / 255.0f;
    }

    pars->params.corner_rounding = p->next_opts->corner_rounding;
    pars->params.correct_subpixel_offsets = !opts->scaler_resizes_only;

    // Map scaler options as best we can
    pars->params.upscaler = map_scaler(p, SCALER_SCALE);
    pars->params.downscaler = map_scaler(p, SCALER_DSCALE);
    pars->params.plane_upscaler = map_scaler(p, SCALER_CSCALE);
    pars->params.frame_mixer = opts->interpolation ? map_scaler(p, SCALER_TSCALE) : NULL;
#if PL_API_VER >= 418
    pars->params.frame_interp_params =
        opts->interpolation == INTERPOLATION_MOTION ? &pars->frame_interp_params : NULL;
    pars->frame_interp_params = p->next_opts->frame_interp_params;
    pars->frame_interp_params.algo = p->next_opts->frame_interp_algo;
    pars->frame_interp_params.visualize = p->next_opts->frame_interp_visualize;
    // Reset frame interpolation errors before applying new settings.
    pl_renderer_reset_errors(p->rr, &(struct pl_render_errors){
        .errors = PL_RENDER_ERR_FRAME_INTERPOLATION,
    });
#endif

    // Request as many frames as required from the decoder, depending on the
    // speed VPS/FPS ratio libplacebo may need more frames. Request frames up to
    // ratio of 1/2, but only if anti aliasing is enabled.
    int req_frames = 2;
    if (pars->params.frame_mixer) {
        req_frames += ceilf(pars->params.frame_mixer->kernel->radius) *
                      (pars->params.skip_anti_aliasing ? 1 : 2);
    }
    req_frames = MPMIN(VO_MAX_REQ_FRAMES, req_frames);
    p->req_frames = req_frames;

    pars->params.deband_params = opts->deband ? &pars->deband_params : NULL;
    pars->deband_params.iterations = opts->deband_opts->iterations;
    pars->deband_params.radius = opts->deband_opts->range;
    pars->deband_params.threshold = opts->deband_opts->threshold / 16.384;
    pars->deband_params.grain = opts->deband_opts->grain / 8.192;

    pars->params.sigmoid_params = opts->sigmoid_upscaling ? &pars->sigmoid_params : NULL;
    pars->sigmoid_params.center = opts->sigmoid_center;
    pars->sigmoid_params.slope = opts->sigmoid_slope;

    pars->params.peak_detect_params = opts->tone_map.compute_peak >= 0 ? &pars->peak_detect_params : NULL;
    pars->peak_detect_params.smoothing_period = opts->tone_map.decay_rate;
    pars->peak_detect_params.scene_threshold_low = opts->tone_map.scene_threshold_low;
    pars->peak_detect_params.scene_threshold_high = opts->tone_map.scene_threshold_high;
    pars->peak_detect_params.percentile = opts->tone_map.peak_percentile;
    pars->peak_detect_params.allow_delayed = p->next_opts->delayed_peak;

    const struct pl_tone_map_function * const tone_map_funs[] = {
        [TONE_MAPPING_AUTO]     = &pl_tone_map_auto,
        [TONE_MAPPING_CLIP]     = &pl_tone_map_clip,
        [TONE_MAPPING_MOBIUS]   = &pl_tone_map_mobius,
        [TONE_MAPPING_REINHARD] = &pl_tone_map_reinhard,
        [TONE_MAPPING_HABLE]    = &pl_tone_map_hable,
        [TONE_MAPPING_GAMMA]    = &pl_tone_map_gamma,
        [TONE_MAPPING_LINEAR]   = &pl_tone_map_linear,
        [TONE_MAPPING_SPLINE]   = &pl_tone_map_spline,
        [TONE_MAPPING_BT_2390]  = &pl_tone_map_bt2390,
        [TONE_MAPPING_BT_2446A] = &pl_tone_map_bt2446a,
        [TONE_MAPPING_ST2094_40] = &pl_tone_map_st2094_40,
        [TONE_MAPPING_ST2094_10] = &pl_tone_map_st2094_10,
    };

    const struct pl_gamut_map_function * const gamut_modes[] = {
        [GAMUT_AUTO]            = pl_color_map_default_params.gamut_mapping,
        [GAMUT_CLIP]            = &pl_gamut_map_clip,
        [GAMUT_PERCEPTUAL]      = &pl_gamut_map_perceptual,
        [GAMUT_RELATIVE]        = &pl_gamut_map_relative,
        [GAMUT_SATURATION]      = &pl_gamut_map_saturation,
        [GAMUT_ABSOLUTE]        = &pl_gamut_map_absolute,
        [GAMUT_DESATURATE]      = &pl_gamut_map_desaturate,
        [GAMUT_DARKEN]          = &pl_gamut_map_darken,
        [GAMUT_WARN]            = &pl_gamut_map_highlight,
        [GAMUT_LINEAR]          = &pl_gamut_map_linear,
    };

    pars->color_map_params.tone_mapping_function = tone_map_funs[opts->tone_map.curve];
    pars->color_map_params.tone_constants = p->next_opts->tone_constants;

    pars->color_map_params.inverse_tone_mapping = opts->tone_map.inverse;
    pars->color_map_params.contrast_recovery = opts->tone_map.contrast_recovery;
    pars->color_map_params.visualize_lut = opts->tone_map.visualize;
    pars->color_map_params.contrast_smoothness = opts->tone_map.contrast_smoothness;
    pars->color_map_params.gamut_mapping = gamut_modes[opts->tone_map.gamut_mode];
    pars->color_map_params.mastering_clip = opts->tone_map.mastering_clip;
    pars->color_map_params.film_strength = opts->tone_map.film_strength;

    pars->params.dither_params = NULL;
    pars->params.error_diffusion = NULL;

    switch (opts->dither_algo) {
    case DITHER_ERROR_DIFFUSION:
        pars->params.error_diffusion = pl_find_error_diffusion_kernel(opts->error_diffusion);
        if (!pars->params.error_diffusion) {
            MP_WARN(p, "Could not find error diffusion kernel '%s', falling "
                    "back to fruit.\n", opts->error_diffusion);
        }
        MP_FALLTHROUGH;
    case DITHER_ORDERED:
    case DITHER_FRUIT:
        pars->params.dither_params = &pars->dither_params;
        pars->dither_params.method = opts->dither_algo == DITHER_ORDERED
                                ? PL_DITHER_ORDERED_FIXED
                                : PL_DITHER_BLUE_NOISE;
        pars->dither_params.lut_size = opts->dither_size;
        pars->dither_params.temporal = opts->temporal_dither;
        break;
    }

    if (opts->dither_depth < 0) {
        pars->params.dither_params = NULL;
        pars->params.error_diffusion = NULL;
    }

    update_icc_opts(p, opts->icc_opts);

    pars->params.num_hooks = 0;
    const struct pl_hook *hook;
    for (int i = 0; opts->user_shaders && opts->user_shaders[i]; i++) {
        if ((hook = load_hook(p, opts->user_shaders[i]))) {
            MP_TARRAY_APPEND(p, p->hooks, pars->params.num_hooks, hook);
            update_hook_opts(p, opts->user_shader_opts, opts->user_shaders[i], hook);
            const struct pl_hook *fh = find_fallback_hook(p, hook);
            if (fh && fh != hook)
                update_hook_opts(p, opts->user_shader_opts, opts->user_shaders[i], fh);
        }
    }

    pars->params.hooks = p->hooks;

    MP_DBG(p, "Render options updated, flushing renderer cache.\n");
    p->flush_cache = p->paused || !p->next_opts->inter_preserve;
}
