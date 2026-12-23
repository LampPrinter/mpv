/*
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

#include <stddef.h>
#include <stdbool.h>
#include <inttypes.h>
#include <math.h>
#include <assert.h>

#include "mpv_talloc.h"

#include "common/msg.h"
#include "options/options.h"
#include "options/m_config.h"
#include "options/m_option.h"
#include "common/common.h"
#include "common/encode.h"
#include "options/m_property.h"
#include "osdep/timer.h"

#include "audio/out/ao.h"
#include "audio/format.h"
#include "demux/demux.h"
#include "stream/stream.h"
#include "sub/osd.h"
#include "video/hwdec.h"
#include "filters/f_decoder_wrapper.h"
#include "filters/f_enhancement_pair.h"
#include "video/out/vo.h"

#include "core.h"
#include "command.h"
#include "screenshot.h"

enum {
    // update_video() - code also uses: <0 error, 0 eof, >0 progress
    VD_ERROR = -1,
    VD_EOF = 0,         // end of file - no new output
    VD_PROGRESS = 1,    // progress, but no output; repeat call with no waiting
    VD_NEW_FRAME = 2,   // the call produced a new frame
    VD_WAIT = 3,        // no EOF, but no output; wait until wakeup
};

static const char av_desync_help_text[] =
"\n"
"Audio/Video desynchronisation detected! Possible reasons include too slow\n"
"hardware, temporary CPU spikes, broken drivers, and broken files. Audio\n"
"position will not match to the video (see A-V status field).\n"
"Consider trying `--profile=fast` and/or `--hwdec=auto` as they may help.\n"
"\n";

static bool recreate_video_filters(struct MPContext *mpctx)
{
    struct MPOpts *opts = mpctx->opts;
    struct vo_chain *vo_c = mpctx->vo_chain;
    mp_assert(vo_c);

    return mp_output_chain_update_filters(vo_c->filter, opts->vf_settings);
}

int reinit_video_filters(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;

    if (!vo_c)
        return 0;

    mp_scrub_cache_clear(mpctx);

    if (!recreate_video_filters(mpctx))
        return -1;

    mp_force_video_refresh(mpctx);

    mp_notify(mpctx, MPV_EVENT_VIDEO_RECONFIG, NULL);

    return 0;
}

static void vo_chain_reset_state(struct vo_chain *vo_c)
{
    vo_seek_reset(vo_c->vo);
    vo_c->underrun = false;
    vo_c->underrun_signaled = false;
}

void reset_video_state(struct MPContext *mpctx)
{
    if (mpctx->vo_chain) {
        vo_chain_reset_state(mpctx->vo_chain);
        struct track *t = mpctx->vo_chain->track;
        if (t && t->dec)
            mp_decoder_wrapper_set_play_dir(t->dec, mpctx->play_dir);
    }

    for (int n = 0; n < mpctx->num_next_frames; n++)
        mp_image_unrefp(&mpctx->next_frames[n]);
    mpctx->num_next_frames = 0;
    mp_image_unrefp(&mpctx->saved_frame);

    mpctx->delay = 0;
    mpctx->time_frame = 0;
    mpctx->video_pts = MP_NOPTS_VALUE;
    mpctx->last_frame_duration = 0;
    mpctx->num_past_frames = 0;
    mpctx->total_avsync_change = 0;
    mpctx->last_av_difference = 0;
    mpctx->mistimed_frames_total = 0;
    mpctx->drop_message_shown = 0;
    mpctx->audio_drift_compensation = 0;
    mpctx->avd_filtered = 0;
    mpctx->display_sync_error = 0;
    mpctx->display_sync_active = 0;

    mpctx->video_status = mpctx->vo_chain ? STATUS_SYNCING : STATUS_EOF;
}

void uninit_video_out(struct MPContext *mpctx)
{
    uninit_video_chain(mpctx);
    if (mpctx->video_out) {
        vo_destroy(mpctx->video_out);
        mpctx->video_out = NULL;
        mp_notify(mpctx, MPV_EVENT_VIDEO_RECONFIG, NULL);
    }
}

static void vo_chain_uninit(struct vo_chain *vo_c)
{
    struct track *track = vo_c->track;
    if (track) {
        mp_assert(track->vo_c == vo_c);
        track->vo_c = NULL;
        if (vo_c->dec_src)
            mp_assert(track->dec->f->pins[0] == vo_c->dec_src);
        // This is NULL if a sh_stream_group's filter fails.
        if (track->dec) {
            talloc_free(track->dec->f);
            track->dec = NULL;
        }
    }

    if (vo_c->filter_src)
        mp_pin_disconnect(vo_c->filter_src);

    talloc_free(vo_c->filter->f);
    talloc_free(vo_c);
    // this does not free the VO
}

void uninit_video_chain(struct MPContext *mpctx)
{
    mp_scrub_cache_clear(mpctx);
    if (mpctx->vo_chain) {
        reset_video_state(mpctx);
        vo_chain_uninit(mpctx->vo_chain);
        mpctx->vo_chain = NULL;

        mpctx->video_status = STATUS_EOF;

        mp_notify(mpctx, MPV_EVENT_VIDEO_RECONFIG, NULL);
    }
}

int init_video_decoder(struct MPContext *mpctx, struct track *track)
{
    mp_assert(!track->dec);
    if (!track->stream)
        goto err_out;

    struct mp_filter *parent = mpctx->filter_root;

    // If possible, set this as parent so the decoder gets the hwdec and DR
    // interfaces.
    // Note: We rely on being able to get rid of all references to the VO by
    //       destroying the VO chain. Thus, decoders not linked to vo_chain
    //       must not use the hwdec context.
    if (track->vo_c)
        parent = track->vo_c->filter->f;

    track->dec = mp_decoder_wrapper_create(parent, track->stream);
    if (!track->dec)
        goto err_out;

    if (sh_stream_dependent_sibling(track->stream))
        mp_decoder_wrapper_set_extra_hw_frames(track->dec, MP_ENHANCEMENT_PAIR_QUEUE_MAX);

    if (!mp_decoder_wrapper_reinit(track->dec))
        goto err_out;

    return 1;

err_out:
    if (track->sink)
        mp_pin_disconnect(track->sink);
    track->sink = NULL;
    track->dec_failed = true;
    return 0;
}

void reinit_video_chain(struct MPContext *mpctx)
{
    struct track *track = mpctx->current_track[0][STREAM_VIDEO];
    if (!track || !track->stream) {
        error_on_track(mpctx, track);
        return;
    }
    reinit_video_chain_src(mpctx, track);
}

static void filter_update_subtitles(void *ctx, double pts)
{
    struct MPContext *mpctx = ctx;

    if (osd_get_render_subs_in_filter(mpctx->osd))
        update_subtitles(mpctx, pts);
}

// Create the track's decoder and connect it to the filter chain.
static bool vo_chain_init_decoder(struct MPContext *mpctx, struct vo_chain *vo_c)
{
    struct track *track = vo_c->track;
    if (!init_video_decoder(mpctx, track))
        return false;
    vo_c->dec_src = track->dec->f->pins[0];
    vo_c->filter->container_fps =
        mp_decoder_wrapper_get_container_fps(track->dec);
    if (vo_c->is_coverart)
        mp_decoder_wrapper_set_coverart_flag(track->dec, true);
    mp_pin_connect(vo_c->filter->f->pins[0], vo_c->dec_src);
    return true;
}

// Destroy the track's decoder, keeping the filter chain, the VO and the
// displayed frame. The chain stays at EOF until reinit_video_decoder().
void uninit_video_decoder(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;
    struct track *track = vo_c->track;
    mp_assert(track && track->dec);
    talloc_free(track->dec->f);
    track->dec = NULL;
    vo_c->dec_src = NULL;
}

// Create a new decoder for the track and restart the chain with it.
void reinit_video_decoder(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;
    mp_assert(vo_c->track && !vo_c->track->dec);
    // init_video_decoder() deselects the track and destroys the chain on failure.
    if (!vo_chain_init_decoder(mpctx, vo_c))
        return;
    // The filter chain still holds the old decoder's EOF.
    mp_filter_reset(vo_c->filter->f);
    reset_video_state(mpctx);
}

// (track=NULL creates a blank chain, used for lavfi-complex)
void reinit_video_chain_src(struct MPContext *mpctx, struct track *track)
{
    mp_assert(!mpctx->vo_chain);

    if (!mpctx->video_out) {
        struct vo_extra ex = {
            .input_ctx = mpctx->input,
            .osd = mpctx->osd,
            .encode_lavc_ctx = mpctx->encode_lavc_ctx,
            .wakeup_cb = mp_wakeup_core_cb,
            .wakeup_ctx = mpctx,
        };
        mpctx->video_out = init_best_video_out(mpctx->global, &ex);
        if (!mpctx->video_out) {
            MP_FATAL(mpctx, "Error opening/initializing "
                    "the selected video_out (--vo) device.\n");
            mpctx->error_playing = MPV_ERROR_VO_INIT_FAILED;
            goto err_out;
        }
        mpctx->mouse_cursor_visible = true;
    }

    update_window_title(mpctx, true);

    struct vo_chain *vo_c = talloc_zero(NULL, struct vo_chain);
    mpctx->vo_chain = vo_c;
    vo_c->log = mpctx->log;
    vo_c->vo = mpctx->video_out;
    vo_c->filter =
        mp_output_chain_create(mpctx->filter_root, MP_OUTPUT_CHAIN_VIDEO);
    mp_output_chain_set_vo(vo_c->filter, vo_c->vo);
    vo_c->filter->update_subtitles = filter_update_subtitles;
    vo_c->filter->update_subtitles_ctx = mpctx;

    if (track) {
        vo_c->track = track;
        track->vo_c = vo_c;
        vo_c->is_coverart = !!track->attached_picture;
        vo_c->is_sparse = track->stream->still_image || vo_c->is_coverart;
        if (!vo_chain_init_decoder(mpctx, vo_c))
            goto err_out;
    }

    update_vo_chain_el_pair(mpctx);

    if (!recreate_video_filters(mpctx))
        goto err_out;

    update_content_type(mpctx, track);
    update_screensaver_state(mpctx);

    vo_set_paused(vo_c->vo, get_internal_paused(mpctx));

    reset_video_state(mpctx);
    term_osd_clear_subs(mpctx);

    return;

err_out:
    uninit_video_chain(mpctx);
    error_on_track(mpctx, track);
    handle_force_window(mpctx, true);
}

// Try to refresh the video by doing a precise seek to the currently displayed
// frame. This can go wrong in all sorts of ways, so use sparingly.
void mp_force_video_refresh(struct MPContext *mpctx)
{
    struct MPOpts *opts = mpctx->opts;
    struct vo_chain *vo_c = mpctx->vo_chain;

    if (!vo_c)
        return;

    // If not paused, the next frame should come soon enough.
    if (opts->pause || mpctx->time_frame >= 0.5 ||
        (vo_c->track && vo_c->track->image) ||
        mpctx->video_status == STATUS_EOF)
    {
        issue_refresh_seek(mpctx, MPSEEK_VERY_EXACT);
    }
}

static void check_framedrop(struct MPContext *mpctx, struct vo_chain *vo_c)
{
    struct MPOpts *opts = mpctx->opts;
    // check for frame-drop:
    if (mpctx->video_status == STATUS_PLAYING && !mpctx->paused &&
        mpctx->audio_status == STATUS_PLAYING && !ao_untimed(mpctx->ao) &&
        vo_c->track && vo_c->track->dec && (opts->frame_dropping & 2))
    {
        float fps = vo_c->filter->container_fps;
        // it's a crappy heuristic; avoid getting upset by incorrect fps
        if (fps <= 20 || fps >= 500)
            return;
        double frame_time =  1.0 / fps;
        // try to drop as many frames as we appear to be behind
        mp_decoder_wrapper_set_frame_drops(vo_c->track->dec,
            MPCLAMP((mpctx->last_av_difference - 0.010) / frame_time, 0, 100));
    }
}

/* Modify video timing to match the audio timeline. There are two main
 * reasons this is needed. First, video and audio can start from different
 * positions at beginning of file or after a seek (MPlayer starts both
 * immediately even if they have different pts). Second, the file can have
 * audio timestamps that are inconsistent with the duration of the audio
 * packets, for example two consecutive timestamp values differing by
 * one second but only a packet with enough samples for half a second
 * of playback between them.
 */
static void adjust_sync(struct MPContext *mpctx, double v_pts, double frame_time)
{
    struct MPOpts *opts = mpctx->opts;

    if (mpctx->audio_status != STATUS_PLAYING)
        return;

    double a_pts = written_audio_pts(mpctx) + opts->audio_delay - mpctx->delay;
    double av_delay = a_pts - v_pts;

    double change = av_delay * 0.1;
    double factor = fabs(av_delay) < 0.3 ? 0.1 : 0.4;
    double max_change = opts->default_max_pts_correction >= 0 ?
                        opts->default_max_pts_correction : frame_time * factor;
    if (change < -max_change)
        change = -max_change;
    else if (change > max_change)
        change = max_change;
    mpctx->delay += change;
    mpctx->total_avsync_change += change;

    if (mpctx->display_sync_active)
        mpctx->total_avsync_change = 0;
}

// Make the frame at position 0 "known" to the playback logic. This must happen
// only once for each frame, so this function has to be called carefully.
// Generally, if position 0 gets a new frame, this must be called.
static void handle_new_frame(struct MPContext *mpctx)
{
    mp_assert(mpctx->num_next_frames >= 1);

    double frame_time = 0;
    double pts = mpctx->next_frames[0]->pts;
    bool is_sparse = mpctx->vo_chain && mpctx->vo_chain->is_sparse;

    mpctx->next_pts_unrounded = pts;
    if (mpctx->video_pts != MP_NOPTS_VALUE) {
        frame_time = pts - mpctx->video_pts;
        double tolerance = mpctx->demuxer->ts_resets_possible &&
                           !is_sparse ? 5 : 1e4;
        if (frame_time <= 0 || frame_time >= tolerance) {
            // Assume a discontinuity.
            MP_WARN(mpctx, "Invalid video timestamp: %f -> %f\n",
                    mpctx->video_pts, pts);
            frame_time = 0;
        } else {
            // The frame is paced by its un-rounded time. The pts itself stays
            // what the file says, seeks, frame steps and subtitles go by it.
            mp_pts_unround(mpctx->video_pts_unrounded, mpctx->past_frames[0].approx_duration,
                           &mpctx->next_pts_unrounded);
            frame_time = mpctx->next_pts_unrounded - mpctx->video_pts_unrounded;
        }
    }
    if (mpctx->ao_chain && mpctx->audio_status == STATUS_PLAYING &&
        mpctx->ao && !ao_untimed(mpctx->ao) && !mpctx->display_sync_active)
    {
        double prev_wall = audio_media_to_wall(mpctx, mpctx->delay);
        mpctx->delay -= frame_time;
        double new_wall = audio_media_to_wall(mpctx, mpctx->delay);
        mpctx->time_frame += prev_wall - new_wall;
    } else {
        mpctx->time_frame += frame_time / mpctx->video_speed;
        if (mpctx->ao_chain)
            mpctx->delay -= frame_time;
    }
    if (mpctx->video_status >= STATUS_PLAYING)
        adjust_sync(mpctx, mpctx->next_pts_unrounded, frame_time);
    MP_TRACE(mpctx, "frametime=%5.3f\n", frame_time);
}

// Remove the first frame in mpctx->next_frames
static void shift_frames(struct MPContext *mpctx)
{
    if (mpctx->num_next_frames < 1)
        return;
    talloc_free(mpctx->next_frames[0]);
    for (int n = 0; n < mpctx->num_next_frames - 1; n++)
        mpctx->next_frames[n] = mpctx->next_frames[n + 1];
    mpctx->num_next_frames -= 1;
}

static bool use_video_lookahead(struct MPContext *mpctx)
{
    return mpctx->video_out &&
           !(mpctx->video_out->driver->caps & VO_CAP_NORETAIN) &&
           !(mpctx->opts->untimed || (mpctx->video_out->driver->caps & VO_CAP_UNTIMED)) &&
           !mpctx->opts->video_latency_hacks;
}

static int get_req_frames(struct MPContext *mpctx, bool eof)
{
    // On EOF, drain all frames.
    if (eof)
        return 1;

    if (!use_video_lookahead(mpctx))
        return 1;

    if (mpctx->vo_chain && mpctx->vo_chain->is_sparse)
        return 1;

    if (mpctx->scrub_mode && mpctx->paused)
        return 1;

    // Normally require at least 2 frames, so we can compute a frame duration.
    int min = 2;

    // On the first frame, output a new frame as quickly as possible.
    if (mpctx->video_pts == MP_NOPTS_VALUE)
        return min;

    int req = vo_get_num_req_frames(mpctx->video_out);
    return MPCLAMP(req, min, MP_ARRAY_SIZE(mpctx->next_frames) - 1);
}

// Whether it's fine to call add_new_frame() now.
static bool needs_new_frame(struct MPContext *mpctx)
{
    return mpctx->num_next_frames < get_req_frames(mpctx, false);
}

// Queue a frame to mpctx->next_frames[]. Call only if needs_new_frame() signals ok.
static void add_new_frame(struct MPContext *mpctx, struct mp_image *frame)
{
    mp_assert(mpctx->num_next_frames < MP_ARRAY_SIZE(mpctx->next_frames));
    mp_assert(frame);
    mpctx->next_frames[mpctx->num_next_frames++] = frame;
    if (mpctx->num_next_frames == 1)
        handle_new_frame(mpctx);
}

// Enough video filtered already to push one frame to the VO?
// Set eof to true if no new frames are to be expected.
static bool have_new_frame(struct MPContext *mpctx, bool eof)
{
    return mpctx->num_next_frames >= get_req_frames(mpctx, eof);
}

// Bidirectional decoded frame cache for smooth forward & backward trackpad/seekbar
// scrubbing while paused in scrub-mode + scrub-chase. Freed immediately when
// leaving scrub-mode or unloading video.
#define SCRUB_CACHE_MAX_BYTES  ((size_t)512 * 1024 * 1024)
#define SCRUB_CACHE_MAX_FRAMES 160

static size_t scrub_frame_approx_bytes(const struct mp_image *img)
{
    if (!img)
        return 0;
    size_t sz = (size_t)mp_image_approx_byte_size((struct mp_image *)img);
    int fmt = img->params.hw_subfmt ? img->params.hw_subfmt : img->imgfmt;
    struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(fmt);
    if (desc.num_planes > 0 && img->w > 0 && img->h > 0) {
        size_t est = 0;
        for (int p = 0; p < desc.num_planes; p++) {
            size_t pw = ((size_t)img->w + (1u << desc.xs[p]) - 1) >> desc.xs[p];
            size_t ph = ((size_t)img->h + (1u << desc.ys[p]) - 1) >> desc.ys[p];
            est += pw * ph * ((desc.bpp[p] + 7) / 8);
        }
        if (est > sz)
            sz = est;
    } else if (img->w > 0 && img->h > 0) {
        size_t fallback = (size_t)img->w * (size_t)img->h * 3;
        if (fallback > sz)
            sz = fallback;
    }
    return MPMAX(sz, (size_t)(256 * 1024));
}

static void scrub_cache_trim_spans(struct MPContext *mpctx)
{
    if (mpctx->num_scrub_cache <= 0) {
        mpctx->num_scrub_spans = 0;
        return;
    }
    double lo = mpctx->scrub_cache[0].pts;
    double hi = mpctx->scrub_cache[mpctx->num_scrub_cache - 1].pts;
    int out = 0;
    for (int i = 0; i < mpctx->num_scrub_spans; i++) {
        struct scrub_cache_span sp = mpctx->scrub_spans[i];
        if (sp.start < lo)
            sp.start = lo;
        if (sp.end > hi)
            sp.end = hi;
        if (sp.end >= sp.start - 0.01) {
            if (sp.end < sp.start)
                sp.end = sp.start;
            mpctx->scrub_spans[out++] = sp;
        }
    }
    mpctx->num_scrub_spans = out;
}

void mp_scrub_cache_clear(struct MPContext *mpctx)
{
    for (int i = 0; i < mpctx->num_scrub_cache; i++)
        talloc_free(mpctx->scrub_cache[i].img);
    talloc_free(mpctx->scrub_cache);
    mpctx->scrub_cache = NULL;
    mpctx->num_scrub_cache = 0;
    mpctx->cap_scrub_cache = 0;
    mpctx->scrub_cache_bytes = 0;
    mpctx->num_scrub_spans = 0;
    mp_image_unrefp(&mpctx->scrub_cache_pending_img);
    mpctx->scrub_cache_displayed = false;
    mpctx->scrub_last_target_pts = MP_NOPTS_VALUE;
    mpctx->scrub_dir = 0;
    mpctx->scrub_prefetch_active = false;
    mpctx->scrub_prefetch_seek_pts = MP_NOPTS_VALUE;
    mpctx->scrub_prefetch_end_pts = MP_NOPTS_VALUE;
    mpctx->scrub_prefetch_first_pts = MP_NOPTS_VALUE;
    mpctx->scrub_prefetch_last_pts = MP_NOPTS_VALUE;
    mpctx->scrub_prefetch_failed_pts = MP_NOPTS_VALUE;
    mpctx->scrub_dec_keyframe_only = false;
}

void mp_scrub_cache_add_span(struct MPContext *mpctx, double start, double end)
{
    if (start == MP_NOPTS_VALUE || end == MP_NOPTS_VALUE || end < start)
        return;

    const double merge_gap = 0.35;
    struct scrub_cache_span cur = { .start = start, .end = end };

    // Merge with any overlapping or near-adjacent existing spans
    int out = 0;
    bool inserted = false;
    struct scrub_cache_span merged[MP_ARRAY_SIZE(mpctx->scrub_spans) + 1];
    for (int i = 0; i < mpctx->num_scrub_spans; i++) {
        struct scrub_cache_span sp = mpctx->scrub_spans[i];
        if (sp.end + merge_gap < cur.start) {
            merged[out++] = sp;
        } else if (cur.end + merge_gap < sp.start) {
            if (!inserted) {
                merged[out++] = cur;
                inserted = true;
            }
            merged[out++] = sp;
        } else {
            cur.start = MPMIN(cur.start, sp.start);
            cur.end = MPMAX(cur.end, sp.end);
        }
    }
    if (!inserted)
        merged[out++] = cur;

    int max_spans = MP_ARRAY_SIZE(mpctx->scrub_spans);
    if (out > max_spans) {
        double anchor = mpctx->scrub_last_target_pts != MP_NOPTS_VALUE
                        ? mpctx->scrub_last_target_pts : end;
        int drop = 0;
        double best_dist = -1.0;
        for (int i = 0; i < out; i++) {
            double mid = 0.5 * (merged[i].start + merged[i].end);
            double d = fabs(mid - anchor);
            if (d > best_dist) {
                best_dist = d;
                drop = i;
            }
        }
        for (int i = drop; i < out - 1; i++)
            merged[i] = merged[i + 1];
        out--;
    }

    memcpy(mpctx->scrub_spans, merged, (size_t)out * sizeof(merged[0]));
    mpctx->num_scrub_spans = out;
    scrub_cache_trim_spans(mpctx);
}

static void scrub_cache_insert(struct MPContext *mpctx, struct mp_image *img, bool force)
{
    struct vo *vo = mpctx->video_out;
    if (!img || img->pts == MP_NOPTS_VALUE || !vo || !vo->config_ok || !vo->params)
        return;
    if (!mp_image_params_static_equal(&img->params, vo->params))
        return;
    // VideoToolbox CVPixelBuffers are IOSurface-backed and safe to retain in
    // scrub_cache, whereas fixed-pool hwdecs (VAAPI/NVDEC/D3D11) can starve.
    if (IMGFMT_IS_HWACCEL(img->imgfmt) && img->imgfmt != IMGFMT_VIDEOTOOLBOX)
        return;

    size_t bytes = scrub_frame_approx_bytes(img);
    size_t max_frames = SCRUB_CACHE_MAX_BYTES / bytes;
    if (max_frames > SCRUB_CACHE_MAX_FRAMES)
        max_frames = SCRUB_CACHE_MAX_FRAMES;
    if (max_frames < 12)
        max_frames = 12;

    double min_gap = MPCLAMP(7.0 / (double)max_frames, 0.035, 0.30);

    // Binary search for insertion position (sorted ascending by pts)
    int lo = 0, hi = mpctx->num_scrub_cache;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (mpctx->scrub_cache[mid].pts < img->pts)
            lo = mid + 1;
        else
            hi = mid;
    }
    int idx = lo;

    // Deduplicate existing frame at the same PTS
    if (idx < mpctx->num_scrub_cache &&
        fabs(mpctx->scrub_cache[idx].pts - img->pts) < 0.005)
        return;
    if (idx > 0 &&
        fabs(mpctx->scrub_cache[idx - 1].pts - img->pts) < 0.005)
        return;

    if (!force) {
        if (idx > 0 && (img->pts - mpctx->scrub_cache[idx - 1].pts) < min_gap)
            return;
        if (idx < mpctx->num_scrub_cache &&
            (mpctx->scrub_cache[idx].pts - img->pts) < min_gap)
            return;
    }

    // Evict frames furthest behind the active scrub direction/target to stay within budget
    double anchor = (mpctx->scrub_last_target_pts != MP_NOPTS_VALUE)
                    ? mpctx->scrub_last_target_pts : img->pts;
    while (mpctx->num_scrub_cache > 0 &&
           (mpctx->scrub_cache_bytes + bytes > SCRUB_CACHE_MAX_BYTES ||
            mpctx->num_scrub_cache >= SCRUB_CACHE_MAX_FRAMES))
    {
        int last = mpctx->num_scrub_cache - 1;
        int evict;
        if (mpctx->scrub_dir < 0 &&
            mpctx->scrub_cache[last].pts > anchor + 0.5 &&
            mpctx->scrub_cache[last].pts > img->pts + 0.5)
        {
            evict = last;
        } else if (mpctx->scrub_dir > 0 &&
                   mpctx->scrub_cache[0].pts < anchor - 0.5 &&
                   mpctx->scrub_cache[0].pts < img->pts - 0.5)
        {
            evict = 0;
        } else {
            double d0 = fabs(mpctx->scrub_cache[0].pts - anchor);
            double dl = fabs(mpctx->scrub_cache[last].pts - anchor);
            evict = (dl >= d0) ? last : 0;
        }

        talloc_free(mpctx->scrub_cache[evict].img);
        mpctx->scrub_cache_bytes -= mpctx->scrub_cache[evict].approx_bytes;
        if (evict == 0) {
            if (last > 0) {
                memmove(&mpctx->scrub_cache[0], &mpctx->scrub_cache[1],
                        (size_t)last * sizeof(mpctx->scrub_cache[0]));
            }
            if (idx > 0)
                idx--;
        }
        mpctx->num_scrub_cache--;
        scrub_cache_trim_spans(mpctx);
    }

    if (mpctx->num_scrub_cache >= mpctx->cap_scrub_cache) {
        int new_cap = mpctx->cap_scrub_cache ? mpctx->cap_scrub_cache * 2 : 32;
        if (new_cap > SCRUB_CACHE_MAX_FRAMES)
            new_cap = SCRUB_CACHE_MAX_FRAMES;
        if (new_cap <= mpctx->num_scrub_cache)
            return;
        MP_RESIZE_ARRAY(NULL, mpctx->scrub_cache, new_cap);
        mpctx->cap_scrub_cache = new_cap;
    }

    struct mp_image *ref = mp_image_new_ref(img);
    if (!ref)
        return;

    if (idx < mpctx->num_scrub_cache) {
        memmove(&mpctx->scrub_cache[idx + 1], &mpctx->scrub_cache[idx],
                (size_t)(mpctx->num_scrub_cache - idx) * sizeof(mpctx->scrub_cache[0]));
    }
    mpctx->scrub_cache[idx] = (struct scrub_cache_entry){
        .pts = img->pts,
        .img = ref,
        .approx_bytes = bytes,
    };
    mpctx->num_scrub_cache++;
    mpctx->scrub_cache_bytes += bytes;
}

static bool scrub_cache_pts_covered(struct MPContext *mpctx, double target_pts)
{
    for (int i = 0; i < mpctx->num_scrub_spans; i++) {
        if (target_pts >= mpctx->scrub_spans[i].start - 0.08 &&
            target_pts <= mpctx->scrub_spans[i].end + 0.08)
            return true;
    }
    if (mpctx->hrseek_active &&
        mpctx->hrseek_gop_start_pts != MP_NOPTS_VALUE &&
        mpctx->hrseek_decode_pts != MP_NOPTS_VALUE &&
        target_pts >= mpctx->hrseek_gop_start_pts - 0.08 &&
        target_pts <= mpctx->hrseek_decode_pts + 0.04)
        return true;
    if (mpctx->scrub_prefetch_active &&
        mpctx->scrub_prefetch_first_pts != MP_NOPTS_VALUE &&
        mpctx->scrub_prefetch_last_pts != MP_NOPTS_VALUE &&
        target_pts >= mpctx->scrub_prefetch_first_pts - 0.08 &&
        target_pts <= mpctx->scrub_prefetch_last_pts + 0.04)
        return true;
    return false;
}

struct scrub_cache_entry *mp_scrub_cache_lookup(struct MPContext *mpctx, double target_pts)
{
    struct vo *vo = mpctx->video_out;
    if (!vo || !vo->config_ok || !vo->params || mpctx->num_scrub_cache <= 0 ||
        target_pts == MP_NOPTS_VALUE)
        return NULL;
    if (!scrub_cache_pts_covered(mpctx, target_pts))
        return NULL;

    int lo = 0, hi = mpctx->num_scrub_cache;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (mpctx->scrub_cache[mid].pts < target_pts)
            lo = mid + 1;
        else
            hi = mid;
    }

    struct scrub_cache_entry *best = NULL;
    double best_diff = 1e9;
    if (lo > 0) {
        double d = fabs(mpctx->scrub_cache[lo - 1].pts - target_pts);
        if (d < best_diff) {
            best_diff = d;
            best = &mpctx->scrub_cache[lo - 1];
        }
    }
    if (lo < mpctx->num_scrub_cache) {
        double d = fabs(mpctx->scrub_cache[lo].pts - target_pts);
        if (d < best_diff) {
            best_diff = d;
            best = &mpctx->scrub_cache[lo];
        }
    }
    if (!best || best_diff > 0.50)
        return NULL;
    if (!best->img || !mp_image_params_static_equal(&best->img->params, vo->params))
        return NULL;
    return best;
}

bool mp_scrub_cache_has_hit(struct MPContext *mpctx, double target_pts)
{
    return mp_scrub_cache_lookup(mpctx, target_pts) != NULL;
}

// Push a decoded/cached frame to the VO during paused scrub-mode without
// waiting on vsync or disrupting audio/subtitle state.
static bool push_scrub_frame_to_vo(struct MPContext *mpctx, struct mp_image *img,
                                   bool update_chase_ts)
{
    struct vo *vo = mpctx->video_out;
    if (!vo || !vo->config_ok || !vo->params || !img)
        return false;
    if (!mp_image_params_static_equal(&img->params, vo->params))
        return false;
    if (!vo_is_ready_for_frame(vo, -1))
        return false;

    struct mp_image *ref = mp_image_new_ref(img);
    if (!ref)
        return false;

    struct m_geometry *gm = &vo->opts->video_crop;
    if (gm->xy_valid || (gm->wh_valid && (gm->w > 0 || gm->h > 0))) {
        struct mp_image_params p = ref->params;
        m_rect_apply(&p.crop, p.w, p.h, gm);
        if (mp_image_crop_valid(&p))
            ref->params.crop = p.crop;
    }

    struct vo_frame dummy = {
        .pts = mp_time_ns(),
        .duration = -1,
        .still = true,
        .can_drop = false,
        .display_synced = false,
        .discontinuous = true,
        .num_vsyncs = 1,
        .num_frames = 1,
        .frames = { ref },
    };
    struct vo_frame *frame = vo_frame_ref(&dummy);
    talloc_free(ref);
    vo_queue_frame(vo, frame);
    if (update_chase_ts) {
        mpctx->hrseek_chase_shown = true;
        mpctx->hrseek_chase_last_ns = mp_time_ns();
        if (img->pts != MP_NOPTS_VALUE)
            mpctx->hrseek_chase_last_pts = img->pts;
    }
    return true;
}

static void push_scrub_chase_frame(struct MPContext *mpctx, struct mp_image *img)
{
    push_scrub_frame_to_vo(mpctx, img, true);
}

bool mp_scrub_present_cached_frame(struct MPContext *mpctx, struct mp_image *img)
{
    struct vo *vo = mpctx->video_out;
    if (!vo || !vo->config_ok || !vo->params || !img)
        return false;
    if (!mp_image_params_static_equal(&img->params, vo->params))
        return false;

    if (mpctx->scrub_cache_displayed && mpctx->video_pts != MP_NOPTS_VALUE &&
        img->pts != MP_NOPTS_VALUE && fabs(img->pts - mpctx->video_pts) < 1e-4 &&
        !mpctx->scrub_cache_pending_img)
        return true;

    if (push_scrub_frame_to_vo(mpctx, img, false)) {
        mp_image_unrefp(&mpctx->scrub_cache_pending_img);
        return true;
    }

    // VO is mid-render; hold the latest cached frame and flush on VO wakeup.
    mp_image_setrefp(&mpctx->scrub_cache_pending_img, img);
    vo_request_wakeup_on_done(vo);
    return true;
}

static void flush_scrub_cache_pending(struct MPContext *mpctx)
{
    if (!mpctx->scrub_cache_pending_img)
        return;
    if (push_scrub_frame_to_vo(mpctx, mpctx->scrub_cache_pending_img, false))
        mp_image_unrefp(&mpctx->scrub_cache_pending_img);
}

// Silently pre-decode the previous GOP into scrub_cache while the user is
// scrubbing backward through cached frames, eliminating GOP-boundary stalls.
void mp_scrub_maybe_start_prefetch(struct MPContext *mpctx, double target_pts)
{
    if (!mpctx->scrub_mode || !mpctx->scrub_chase || !mpctx->paused ||
        mpctx->play_dir <= 0 || mpctx->scrub_prefetch_active ||
        mpctx->hrseek_active || mpctx->scrub_dir >= 0)
        return;
    if (!mpctx->demuxer || !mpctx->demuxer->seekable || target_pts == MP_NOPTS_VALUE)
        return;
    if (!mpctx->vo_chain || mpctx->vo_chain->is_sparse ||
        !mpctx->vo_chain->track || !mpctx->vo_chain->track->dec)
        return;
    if (mpctx->ao_chain && mpctx->audio_status > STATUS_SYNCING)
        return;

    // Locate the contiguous covered span containing target_pts
    int span_idx = -1;
    for (int i = 0; i < mpctx->num_scrub_spans; i++) {
        if (target_pts >= mpctx->scrub_spans[i].start - 0.15 &&
            target_pts <= mpctx->scrub_spans[i].end + 0.15)
        {
            span_idx = i;
            break;
        }
    }
    if (span_idx < 0)
        return;

    struct scrub_cache_span sp = mpctx->scrub_spans[span_idx];
    double start_time = get_start_time(mpctx, 1);
    if (sp.start <= start_time + 0.1)
        return;
    if (mpctx->scrub_prefetch_failed_pts != MP_NOPTS_VALUE &&
        fabs(sp.start - mpctx->scrub_prefetch_failed_pts) < 0.05)
        return;

    double span_len = MPMAX(0.0, sp.end - sp.start);
    double trigger_margin = MPCLAMP(span_len * 0.75, 3.5, 6.0);
    if (target_pts - sp.start > trigger_margin)
        return;

    double prefetch_seek_pts = MPMAX(start_time, sp.start - 0.5);
    if (span_idx > 0 && mpctx->scrub_spans[span_idx - 1].end >= prefetch_seek_pts - 0.15)
        return;

    // On network streams, only prefetch inside already-cached RAM demuxer ranges.
    if (mpctx->demuxer->is_network) {
        bool cached = false;
        struct demux_reader_state rs;
        demux_get_reader_state(mpctx->demuxer, &rs);
        for (int i = 0; i < rs.num_seek_ranges; i++) {
            if (prefetch_seek_pts >= rs.seek_ranges[i].start &&
                sp.start <= rs.seek_ranges[i].end)
            {
                cached = true;
                break;
            }
        }
        if (!cached)
            return;
    }

    if (!demux_seek(mpctx->demuxer, prefetch_seek_pts, SEEK_HR | SEEK_BLOCK)) {
        mpctx->scrub_prefetch_failed_pts = sp.start;
        return;
    }

    bool dec_scrub = false;
    mpctx->scrub_dec_keyframe_only = false;
    mp_decoder_wrapper_control(mpctx->vo_chain->track->dec,
                               VDCTRL_SET_SCRUB_MODE, &dec_scrub);
    mp_filter_reset(mpctx->vo_chain->filter->f);
    for (int n = 0; n < mpctx->num_next_frames; n++)
        mp_image_unrefp(&mpctx->next_frames[n]);
    mpctx->num_next_frames = 0;
    mp_image_unrefp(&mpctx->saved_frame);

    demux_block_reading(mpctx->demuxer, false);
    if (mpctx->opts->hr_seek_framedrop)
        mp_decoder_wrapper_set_start_pts(mpctx->vo_chain->track->dec, sp.start);

    mpctx->scrub_prefetch_active = true;
    mpctx->scrub_prefetch_seek_pts = prefetch_seek_pts;
    mpctx->scrub_prefetch_end_pts = sp.start;
    mpctx->scrub_prefetch_first_pts = MP_NOPTS_VALUE;
    mpctx->scrub_prefetch_last_pts = MP_NOPTS_VALUE;
    mpctx->scrub_cache_displayed = true;
    MP_VERBOSE(mpctx, "scrub-prefetch start: seek=%.3f -> end=%.3f (target=%.3f)\n",
               prefetch_seek_pts, sp.start, target_pts);
    mp_wakeup_core(mpctx);
}

static void pump_scrub_prefetch(struct MPContext *mpctx)
{
    if (!mpctx->scrub_prefetch_active)
        return;
    if (!mpctx->scrub_mode || !mpctx->scrub_chase || !mpctx->paused ||
        mpctx->play_dir <= 0 || !mpctx->vo_chain || mpctx->vo_chain->is_sparse)
    {
        mpctx->scrub_prefetch_active = false;
        return;
    }

    struct vo_chain *vo_c = mpctx->vo_chain;
    struct vo *vo = vo_c->vo;
    int decoded = 0;
    while (decoded < 16) {
        struct mp_frame frame = mp_pin_out_read(vo_c->filter->f->pins[1]);
        if (frame.type == MP_FRAME_NONE) {
            if (vo_c->filter->got_output_eof) {
                if (mpctx->scrub_prefetch_first_pts != MP_NOPTS_VALUE &&
                    mpctx->scrub_prefetch_last_pts >= mpctx->scrub_prefetch_first_pts)
                {
                    mp_scrub_cache_add_span(mpctx, mpctx->scrub_prefetch_first_pts,
                                            mpctx->scrub_prefetch_last_pts);
                }
                mpctx->scrub_prefetch_active = false;
            }
            return;
        }
        if (frame.type == MP_FRAME_EOF) {
            if (mpctx->scrub_prefetch_first_pts != MP_NOPTS_VALUE &&
                mpctx->scrub_prefetch_last_pts >= mpctx->scrub_prefetch_first_pts)
            {
                mp_scrub_cache_add_span(mpctx, mpctx->scrub_prefetch_first_pts,
                                        mpctx->scrub_prefetch_last_pts);
            }
            mpctx->scrub_prefetch_active = false;
            return;
        }
        if (frame.type != MP_FRAME_VIDEO) {
            mp_frame_unref(&frame);
            mpctx->scrub_prefetch_active = false;
            return;
        }

        struct mp_image *img = frame.data;
        decoded++;

        if (!vo || !vo->config_ok || !vo->params ||
            !mp_image_params_static_equal(&img->params, vo->params))
        {
            talloc_free(img);
            mpctx->scrub_prefetch_active = false;
            return;
        }

        double pts = img->pts;
        if (pts != MP_NOPTS_VALUE) {
            if (mpctx->scrub_prefetch_first_pts == MP_NOPTS_VALUE) {
                if (pts >= mpctx->scrub_prefetch_end_pts - 0.05) {
                    mpctx->scrub_prefetch_failed_pts = mpctx->scrub_prefetch_end_pts;
                    talloc_free(img);
                    mpctx->scrub_prefetch_active = false;
                    return;
                }
                mpctx->scrub_prefetch_first_pts = pts;
                mpctx->scrub_prefetch_last_pts = pts;
                scrub_cache_insert(mpctx, img, true);
            } else {
                if (pts > mpctx->scrub_prefetch_last_pts)
                    mpctx->scrub_prefetch_last_pts = pts;
                bool reached_end = pts >= mpctx->scrub_prefetch_end_pts - 0.02;
                scrub_cache_insert(mpctx, img, reached_end);
                if (reached_end) {
                    mp_scrub_cache_add_span(mpctx, mpctx->scrub_prefetch_first_pts, pts);
                    talloc_free(img);
                    mpctx->scrub_prefetch_active = false;
                    MP_VERBOSE(mpctx, "scrub-prefetch complete: [%.3f .. %.3f] (%d frames, %.1f MiB)\n",
                               mpctx->scrub_prefetch_first_pts, pts,
                               mpctx->num_scrub_cache,
                               mpctx->scrub_cache_bytes / (1024.0 * 1024.0));
                    return;
                }
            }
        }
        talloc_free(img);
    }
    mp_wakeup_core(mpctx);
}

// Fill mpctx->next_frames[] with a newly filtered or decoded image.
// logical_eof: is set to true if there is EOF after currently queued frames
// returns VD_* code
static int video_output_image(struct MPContext *mpctx, bool *logical_eof)
{
    struct vo_chain *vo_c = mpctx->vo_chain;
    bool hrseek = false;
    double hrseek_pts = mpctx->hrseek_pts;
    double tolerance = mpctx->hrseek_backstep ? 0 : .005;
    if (mpctx->video_status == STATUS_SYNCING) {
        hrseek = mpctx->hrseek_active;
        // playback_pts is normally only set when audio and video have started
        // playing normally. If video is in syncing mode, then this must mean
        // video was just enabled via track switching - skip to current time.
        if (!hrseek && mpctx->playback_pts != MP_NOPTS_VALUE) {
            hrseek = true;
            hrseek_pts = mpctx->playback_pts;
        }
    }

    if (vo_c->is_coverart) {
        *logical_eof = true;
        if (vo_has_frame(mpctx->video_out))
            return VD_EOF;
    }

    // Sparse streams usually have no frame at the seek target, or rather we
    // don't want to jump to next keyframe, when there is a lot of other stream
    // data in between.
    if (vo_c->is_sparse)
        hrseek = false;

    if (have_new_frame(mpctx, false))
        return VD_NEW_FRAME;

    // Get a new frame if we need one.
    int r = VD_PROGRESS;
    if (needs_new_frame(mpctx)) {
        // Filter a new frame.
        struct mp_image *img = NULL;
        struct mp_frame frame = mp_pin_out_read(vo_c->filter->f->pins[1]);
        if (frame.type == MP_FRAME_NONE) {
            r = vo_c->filter->got_output_eof ? VD_EOF : VD_WAIT;
        } else if (frame.type == MP_FRAME_EOF) {
            r = VD_EOF;
        } else if (frame.type == MP_FRAME_VIDEO) {
            img = frame.data;
        } else {
            MP_ERR(mpctx, "unexpected frame type %s\n",
                   mp_frame_type_str(frame.type));
            mp_frame_unref(&frame);
            return VD_ERROR;
        }
        if (img) {
            double endpts = get_play_end_pts(mpctx);
            if (endpts != MP_NOPTS_VALUE)
                endpts *= mpctx->play_dir;
            if ((endpts != MP_NOPTS_VALUE && img->pts >= endpts) ||
                mpctx->max_frames == 0)
            {
                mp_pin_out_unread(vo_c->filter->f->pins[1], frame);
                img = NULL;
                r = VD_EOF;
            } else if (hrseek && (img->pts < hrseek_pts - tolerance ||
                                  mpctx->hrseek_lastframe))
            {
                /* just skip - but save in case it was the last frame */
                mp_image_setrefp(&mpctx->saved_frame, img);
                if (mpctx->scrub_mode && mpctx->scrub_chase && mpctx->paused &&
                    mpctx->play_dir > 0 && !mpctx->hrseek_backstep &&
                    !mpctx->hrseek_lastframe)
                {
                    if (img->pts != MP_NOPTS_VALUE) {
                        mpctx->hrseek_decode_pts = img->pts;
                        bool first_in_gop = (mpctx->hrseek_gop_start_pts == MP_NOPTS_VALUE);
                        if (first_in_gop)
                            mpctx->hrseek_gop_start_pts = img->pts;
                        scrub_cache_insert(mpctx, img, first_in_gop);
                    }
                    bool moving_forward =
                        mpctx->hrseek_prev_shown_pts == MP_NOPTS_VALUE ||
                        hrseek_pts >= mpctx->hrseek_prev_shown_pts - 0.05;
                    bool past_prev =
                        mpctx->hrseek_prev_shown_pts == MP_NOPTS_VALUE ||
                        (img->pts != MP_NOPTS_VALUE &&
                         img->pts >= mpctx->hrseek_prev_shown_pts - 0.05);
                    if (moving_forward && past_prev) {
                        int64_t now_ns = mp_time_ns();
                        bool first_preview = !mpctx->hrseek_chase_shown &&
                            (mpctx->hrseek_prev_shown_pts == MP_NOPTS_VALUE ||
                             img->pts == MP_NOPTS_VALUE ||
                             img->pts > mpctx->hrseek_prev_shown_pts + 0.04);
                        bool monotonic = mpctx->hrseek_chase_shown &&
                            img->pts != MP_NOPTS_VALUE &&
                            (mpctx->hrseek_chase_last_pts == MP_NOPTS_VALUE ||
                             img->pts > mpctx->hrseek_chase_last_pts + 0.005);
                        if (first_preview ||
                            (monotonic &&
                             now_ns - mpctx->hrseek_chase_last_ns >= MP_TIME_MS_TO_NS(22)))
                        {
                            push_scrub_chase_frame(mpctx, img);
                        }
                    }
                }
            } else {
                if (hrseek && mpctx->scrub_mode && mpctx->scrub_chase && mpctx->paused &&
                    mpctx->play_dir > 0 && !mpctx->hrseek_backstep &&
                    !mpctx->hrseek_lastframe && img->pts != MP_NOPTS_VALUE)
                {
                    mpctx->hrseek_decode_pts = img->pts;
                    if (mpctx->hrseek_gop_start_pts == MP_NOPTS_VALUE)
                        mpctx->hrseek_gop_start_pts = img->pts;
                    scrub_cache_insert(mpctx, img, true);
                    if (img->pts >= mpctx->hrseek_gop_start_pts) {
                        mp_scrub_cache_add_span(mpctx, mpctx->hrseek_gop_start_pts,
                                                img->pts);
                    }
                }
                if (hrseek && mpctx->hrseek_backstep) {
                    if (mpctx->saved_frame) {
                        add_new_frame(mpctx, mpctx->saved_frame);
                        mpctx->saved_frame = NULL;
                    } else {
                        MP_WARN(mpctx, "Backstep failed.\n");
                    }
                    mpctx->hrseek_backstep = false;
                }
                mp_image_unrefp(&mpctx->saved_frame);
                add_new_frame(mpctx, img);
                img = NULL;
            }
            talloc_free(img);
        }
    }

    if (!hrseek)
        mp_image_unrefp(&mpctx->saved_frame);

    if (r == VD_EOF) {
        // If hr-seek went past EOF, use the last frame.
        if (mpctx->saved_frame)
            add_new_frame(mpctx, mpctx->saved_frame);
        mpctx->saved_frame = NULL;
        *logical_eof = true;
    }

    return have_new_frame(mpctx, r <= 0) ? VD_NEW_FRAME : r;
}

static bool check_for_hwdec_fallback(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;

    if (!vo_c->filter->failed_output_conversion || !vo_c->track || !vo_c->track->dec)
        return false;

    if (mp_decoder_wrapper_control(vo_c->track->dec,
                            VDCTRL_FORCE_HWDEC_FALLBACK, NULL) != CONTROL_OK)
        return false;

    mp_output_chain_reset_harder(vo_c->filter);
    return true;
}

static bool check_for_forced_eof(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;

    if (!vo_c->track || !vo_c->track->dec)
        return false;

    struct mp_decoder_wrapper *dec = vo_c->track->dec;
    bool forced_eof = false;

    mp_decoder_wrapper_control(dec, VDCTRL_CHECK_FORCED_EOF, &forced_eof);
    return forced_eof;
}

/* Update avsync before a new video frame is displayed. Actually, this can be
 * called arbitrarily often before the actual display.
 * This adjusts the time of the next video frame */
static void update_avsync_before_frame(struct MPContext *mpctx)
{
    struct MPOpts *opts = mpctx->opts;
    struct vo *vo = mpctx->video_out;

    // First frame after a reset while audio is already playing: the chain was
    // started mid-playback (track switch, disc stream delivering again), or a
    // sparse stream's frame was held through the restart. delay is zero from
    // the reset and the frame would be shown right away. Set it to the audio
    // written past the frame's pts, so the audio sync below shows the frame
    // at its time like any later one.
    bool first_frame = mpctx->video_pts == MP_NOPTS_VALUE;
    if (first_frame && mpctx->audio_status == STATUS_PLAYING) {
        double apts = written_audio_pts(mpctx);
        double pts = mpctx->next_frames[0]->pts;
        if (apts != MP_NOPTS_VALUE && pts != MP_NOPTS_VALUE)
            mpctx->delay = apts + opts->audio_delay - pts;
        if (mpctx->ao_chain)
            mpctx->ao_chain->resync_delay = false;
    } else if (mpctx->audio_status == STATUS_PLAYING &&
               mpctx->ao_chain && mpctx->ao_chain->resync_delay)
    {
        mpctx->ao_chain->resync_delay = false;
        if (!ao_untimed(mpctx->ao))
            mpctx->delay = audio_wall_to_media(mpctx, ao_get_delay(mpctx->ao) - mpctx->time_frame);
    }

    if (mpctx->video_status < STATUS_READY && mpctx->audio_status != STATUS_PLAYING) {
        mpctx->time_frame = 0;
    } else if (mpctx->display_sync_active || vo->opts->video_sync == VS_NONE) {
        // don't touch the timing
    } else if (mpctx->audio_status == STATUS_PLAYING && !ao_untimed(mpctx->ao)) {
        double buffered_audio = ao_get_delay(mpctx->ao);
        double delay_wall = audio_media_to_wall(mpctx, mpctx->delay);
        double predicted = delay_wall + mpctx->time_frame;
        double difference = buffered_audio - predicted;
        MP_STATS(mpctx, "value %f audio-diff", difference);

        if (opts->autosync && !first_frame) {
            /* Smooth reported playback position from AO by averaging
             * it with the value expected based on previous value and
             * time elapsed since then. May help smooth video timing
             * with audio output that have inaccurate position reporting.
             * This is badly implemented; the behavior of the smoothing
             * now undesirably depends on how often this code runs
             * (mainly depends on video frame rate). */
            buffered_audio = predicted + difference / opts->autosync;
        }

        mpctx->time_frame = buffered_audio - delay_wall;
    } else {
        /* If we're more than 200 ms behind the right playback
         * position, don't try to speed up display of following
         * frames to catch up; continue with default speed from
         * the current frame instead.
         * If untimed is set always output frames immediately
         * without sleeping.
         */
        if (mpctx->time_frame < -0.2 || opts->untimed ||
            (vo->driver->caps & VO_CAP_UNTIMED))
            mpctx->time_frame = 0;
    }
}

// Update the A/V sync difference when a new video frame is being shown.
// wall_offset is how many wall-clock seconds in the future the frame will be
// shown.
static void update_av_diff(struct MPContext *mpctx, double wall_offset)
{
    struct MPOpts *opts = mpctx->opts;

    mpctx->last_av_difference = 0;

    if (mpctx->audio_status != STATUS_PLAYING ||
        mpctx->video_status != STATUS_PLAYING)
        return;

    if (mpctx->vo_chain && mpctx->vo_chain->is_sparse)
        return;

    double a_pos = playing_audio_pts_at(mpctx, wall_offset);
    if (a_pos != MP_NOPTS_VALUE && mpctx->video_pts != MP_NOPTS_VALUE) {
        mpctx->last_av_difference = a_pos - mpctx->video_pts_unrounded
                                  + opts->audio_delay;
    }

    if (fabs(mpctx->last_av_difference) > 0.5 && !mpctx->drop_message_shown) {
        MP_WARN(mpctx, "%s", av_desync_help_text);
        mpctx->drop_message_shown = true;
    }
}

double calc_average_frame_duration(struct MPContext *mpctx)
{
    double total = 0;
    int num = 0;
    for (int n = 0; n < mpctx->num_past_frames; n++) {
        double dur = mpctx->past_frames[n].approx_duration;
        if (dur <= 0)
            continue;
        total += dur;
        num += 1;
    }
    return num > 0 ? total / num : 0;
}

// Find a speed factor such that the display FPS is an integer multiple of the
// effective video FPS. If this is not possible, try to do it for multiples,
// which still leads to an improved end result.
// Both parameters are durations in seconds.
static double calc_best_speed(double vsync, double frame,
                              double max_change, int max_factor)
{
    double ratio = frame / vsync;
    for (int factor = 1; factor <= max_factor; factor++) {
        double scale = ratio * factor / rint(ratio * factor);
        if (fabs(scale - 1) <= max_change)
            return scale;
    }
    return -1;
}

static double find_best_speed(struct MPContext *mpctx, double vsync, double speed)
{
    double total = 0;
    int num = 0;
    for (int n = 0; n < mpctx->num_past_frames; n++) {
        double dur = mpctx->past_frames[n].approx_duration;
        if (dur <= 0)
            continue;
        double best = calc_best_speed(vsync, dur / speed,
                                 mpctx->opts->sync_max_video_change / 100,
                                 mpctx->opts->sync_max_factor);
        if (best <= 0)
            continue;
        total += best;
        num++;
    }
    // If it doesn't work, play at normal speed.
    return num > 0 ? total / num : 1;
}

static bool using_spdif_passthrough(struct MPContext *mpctx)
{
    if (mpctx->ao_chain && mpctx->ao_chain->ao) {
        int samplerate;
        int format;
        struct mp_chmap channels;
        ao_get_format(mpctx->ao_chain->ao, &samplerate, &format, &channels);
        return !af_fmt_is_pcm(format);
    }
    return false;
}

// Audio drift compensation for display-sync. Tunes the audio-speed scale
// factor (speed_factor_a) relative to video so that A/V difference decays
// exponentially toward zero.
//
// The raw per-frame av_diff is dominated by vsync-rounding jitter
// (±1 vsync). Acting on it directly would modulate audio pitch at the
// jitter frequency. A low-pass filter on av_diff removes the jitter, so
// comp converges to the value that cancels the true underlying drift and
// then stops moving.
//
// From d(av_diff)/dt = other * (comp - 1) with other = playback_speed *
// speed_factor_v, the comp that makes av_diff_lp decay with time
// constant AVD_RECOVERY_TIME is (1 - av_diff_lp / (τ · other)).
static void adjust_audio_drift_compensation(struct MPContext *mpctx, double duration)
{
    struct MPOpts *opts = mpctx->opts;
    int mode = mpctx->video_out->opts->video_sync;

    if ((mode != VS_DISP_RESAMPLE && mode != VS_DISP_TEMPO) ||
        mpctx->audio_status != STATUS_PLAYING)
    {
        mpctx->speed_factor_a = mpctx->speed_factor_v;
        mpctx->audio_drift_compensation = 0;
        mpctx->avd_filtered = 0;
        return;
    }

    // Low-pass time constant on av_diff. Long enough to suppress
    // per-frame vsync-rounding jitter, short enough not to lag the
    // recovery loop noticeably.
    const double AVD_FILTER_TIME = 1.0;
    // Target exponential decay time of av_diff_lp toward zero.
    const double AVD_RECOVERY_TIME = 10.0;
    // Per-frame ceiling on comp motion, expressed as a fraction of the
    // full compensation budget. Adaptive slew (|p_delta|) normally
    // governs; this cap only bites for large post-seek kicks, spreading
    // the ramp to full correction over ~SLEW_RAMP_FRAMES frames so the
    // audio pipeline can absorb it without artifacts.
    const double SLEW_RAMP_FRAMES = 10.0;

    double max_correct = opts->sync_max_audio_change / 100;
    double other = opts->playback_speed * mpctx->speed_factor_v;
    double comp = 1.0 + mpctx->audio_drift_compensation;

    double alpha = duration / (AVD_FILTER_TIME + duration);
    mpctx->avd_filtered += alpha * (mpctx->last_av_difference -
                                    mpctx->avd_filtered);
    double avd_lp = mpctx->avd_filtered;

    double p_delta = MPCLAMP(-avd_lp / (AVD_RECOVERY_TIME * other),
                             -max_correct, max_correct);
    // Adaptive slew: fast response for large excursions, gentle motion
    // near equilibrium.
    double slew = MPMIN(fabs(p_delta), max_correct / SLEW_RAMP_FRAMES);

    double target_comp = MPCLAMP(1.0 + p_delta,
                                 1 - max_correct, 1 + max_correct);
    double new_comp = comp + MPCLAMP(target_comp - comp, -slew, +slew);

    mpctx->audio_drift_compensation = new_comp - 1.0;
    mpctx->speed_factor_a = new_comp * mpctx->speed_factor_v;

    MP_STATS(mpctx, "value %f adrift", avd_lp);
}

// Manipulate frame timing for display sync, or do nothing for normal timing.
static void handle_display_sync_frame(struct MPContext *mpctx,
                                      struct vo_frame *frame)
{
    struct MPOpts *opts = mpctx->opts;
    struct vo *vo = mpctx->video_out;
    int mode = vo->opts->video_sync;

    bool sync_start = !mpctx->display_sync_active;
    if (sync_start) {
        mpctx->display_sync_error = 0.0;
        mpctx->audio_drift_compensation = 0.0;
        mpctx->avd_filtered = 0;
    }

    mpctx->display_sync_active = false;

    if (!VS_IS_DISP(mode) || !vo_is_visible(vo) || mpctx->vo_chain->is_sparse ||
        mpctx->video_status < STATUS_PLAYING)
        return;

    // Estimate the video position, so we can query both the audio speed and
    // A/V difference at the time this frame will actually be displayed.
    double time_left = sync_start ? MPMAX(mpctx->time_frame, 0) : vo_get_delay(vo);

    double eff_speed = opts->playback_speed;
    if (mpctx->ao_chain && mpctx->audio_status == STATUS_PLAYING &&
        mpctx->ao && !ao_untimed(mpctx->ao))
    {
        double a_speed = audio_playing_base_speed_at(mpctx,
            isnan(time_left) ? 0.0 : time_left);
        if (a_speed > 0)
            eff_speed = a_speed;
    }

    bool speed_draining = mpctx->audio_status == STATUS_PLAYING &&
        fabs(eff_speed - opts->playback_speed) > 1e-3 * MPMAX(1.0, opts->playback_speed);

    if (fabs(eff_speed - mpctx->display_sync_speed) > 1e-3 * MPMAX(1.0, eff_speed)) {
        mpctx->display_sync_error = 0.0;
        mpctx->display_sync_speed = eff_speed;
    }

    bool resample = mode == VS_DISP_RESAMPLE || mode == VS_DISP_RESAMPLE_VDROP ||
                    mode == VS_DISP_RESAMPLE_NONE;
    bool drop = mode == VS_DISP_VDROP || mode == VS_DISP_RESAMPLE ||
                mode == VS_DISP_ADROP || mode == VS_DISP_RESAMPLE_VDROP ||
                mode == VS_DISP_TEMPO;
    drop &= frame->can_drop;

    if (resample && using_spdif_passthrough(mpctx))
        return;

    double vsync = vo_get_vsync_interval(vo) / 1e9;
    if (vsync <= 0)
        return;

    double approx_duration = MPMAX(0, mpctx->past_frames[0].approx_duration);
    double adjusted_duration = approx_duration / eff_speed;
    // Duplicate timestamps can result in a zero duration. Fall back to normal
    // timing rather than dividing by zero when computing virtual vsyncs below,
    // which would pass NaN timestamps to the VO.
    if (adjusted_duration <= 0 || adjusted_duration > 0.5)
        return;

    mpctx->speed_factor_v = 1.0;
    if (mode != VS_DISP_VDROP)
        mpctx->speed_factor_v = find_best_speed(mpctx, vsync, eff_speed);

    // Determine for how many vsyncs a frame should be displayed. This can be
    // e.g. 2 for 30hz on a 60hz display. It can also be 0 if the video
    // framerate is higher than the display framerate.
    // We use the speed-adjusted (i.e. real) frame duration for this.
    double frame_duration = adjusted_duration / mpctx->speed_factor_v;
    double ratio = (frame_duration + mpctx->display_sync_error) / vsync;
    int num_vsyncs = MPMAX(lrint(ratio), 0);
    double prev_error = mpctx->display_sync_error;
    mpctx->display_sync_error += frame_duration - num_vsyncs * vsync;

    MP_TRACE(mpctx, "s=%f vsyncs=%d dur=%f ratio=%f err=%.20f (%f/%f)\n",
            mpctx->speed_factor_v, num_vsyncs, adjusted_duration, ratio,
            mpctx->display_sync_error, mpctx->display_sync_error / vsync,
            mpctx->display_sync_error / frame_duration);

    double av_diff = mpctx->last_av_difference;
    MP_STATS(mpctx, "value %f avdiff", av_diff);

    // Intended number of additional display frames to drop (<0) or repeat (>0)
    int drop_repeat = 0;

    // If we are too far ahead/behind, attempt to drop/repeat frames.
    // Tolerate some desync to avoid frame dropping due to jitter. Without
    // display timing the difference is stale, and only a shown frame brings
    // the timing back.
    av_diff /= eff_speed;
    if (drop && !isnan(time_left) && fabs(av_diff) >= 0.020 &&
        fabs(av_diff) / vsync >= 1)
        drop_repeat = -av_diff / vsync; // round towards 0

    // We can only drop all frames at most. We can repeat much more frames,
    // but we still limit it to 10 times the original frames to avoid that
    // corner cases or exceptional situations cause too much havoc.
    drop_repeat = MPCLAMP(drop_repeat, -num_vsyncs, num_vsyncs * 10);
    num_vsyncs += drop_repeat;

    // Always show the first frame.
    if (mpctx->num_past_frames <= 1 && num_vsyncs < 1)
        num_vsyncs = 1;

    // We also know that the timing is (necessarily) off, because we have to
    // align frame timings on the vsync boundaries. This is unavoidable, and
    // for the sake of the A/V sync calculations we pretend it's perfect.
    time_left += prev_error;
    // Likewise, we know sync is off, but is going to be compensated.
    time_left += drop_repeat * vsync;

    if (drop_repeat) {
        mpctx->mistimed_frames_total += 1;
        MP_STATS(mpctx, "mistimed");
    }

    mpctx->total_avsync_change = 0;
    // Without display timing it is unknown when the frame will be displayed,
    // keep the last A/V difference.
    if (!isnan(time_left))
        update_av_diff(mpctx, time_left);

    mpctx->past_frames[0].num_vsyncs = num_vsyncs;

    if (speed_draining) {
        mpctx->audio_drift_compensation = 0.0;
        mpctx->avd_filtered = 0.0;
        mpctx->speed_factor_a = mpctx->speed_factor_v;
    } else if (resample || mode == VS_DISP_ADROP || mode == VS_DISP_TEMPO) {
        adjust_audio_drift_compensation(mpctx, num_vsyncs * vsync);
    } else {
        mpctx->speed_factor_a = 1.0;
    }

    // A bad guess, only needed when reverting to audio sync.
    mpctx->time_frame = isnan(time_left) ? 0 : time_left;

    frame->vsync_interval = vsync;
    frame->vsync_offset = -prev_error;
    frame->ideal_frame_duration = frame_duration;
    frame->ideal_frame_vsync = (-prev_error / frame_duration) * approx_duration;
    frame->ideal_frame_vsync_duration = (vsync / frame_duration) * approx_duration;
    frame->num_vsyncs = num_vsyncs;
    frame->display_synced = true;
    frame->approx_duration = approx_duration;

    // Spread the frame over its dropped or repeated vsyncs.
    if (drop_repeat && num_vsyncs > 0) {
        double spread = (double)(num_vsyncs - drop_repeat) / num_vsyncs;
        frame->vsync_interval *= spread;
        frame->ideal_frame_vsync_duration *= spread;
    }

    mpctx->display_sync_active = true;
    // Try to avoid audio underruns that may occur if we update
    // the playback speed while in the STATUS_SYNCING state.
    if (mpctx->video_status != STATUS_SYNCING)
        update_playback_speed(mpctx);

    MP_STATS(mpctx, "value %f aspeed", mpctx->speed_factor_a - 1);
    MP_STATS(mpctx, "value %f vspeed", mpctx->speed_factor_v - 1);
}

static void schedule_frame(struct MPContext *mpctx, struct vo_frame *frame)
{
    handle_display_sync_frame(mpctx, frame);

    if (mpctx->num_past_frames > 1 &&
        ((mpctx->past_frames[1].num_vsyncs >= 0) != mpctx->display_sync_active))
    {
        MP_VERBOSE(mpctx, "Video sync mode %s.\n",
                   mpctx->display_sync_active ? "enabled" : "disabled");
    }

    if (!mpctx->display_sync_active) {
        if (mpctx->num_past_frames > 1 && mpctx->past_frames[1].num_vsyncs >= 0) {
            mpctx->speed_factor_a = 1.0;
            mpctx->speed_factor_v = 1.0;
            update_playback_speed(mpctx);
        }

        update_av_diff(mpctx, mpctx->time_frame > 0 ? mpctx->time_frame : 0);
    }
}

// Determine the mpctx->past_frames[0] frame duration.
static void calculate_frame_duration(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;
    mp_assert(mpctx->num_past_frames >= 1 && mpctx->num_next_frames >= 1);

    double demux_duration = vo_c->filter->container_fps > 0
                            ? 1.0 / vo_c->filter->container_fps : -1;
    double duration = demux_duration;

    if (mpctx->num_next_frames >= 2) {
        double pts0 = mpctx->next_frames[0]->pts;
        double pts1 = mpctx->next_frames[1]->pts;
        if (pts0 != MP_NOPTS_VALUE && pts1 != MP_NOPTS_VALUE && pts1 >= pts0)
            duration = pts1 - pts0;
    }

    // The following code tries to compensate for rounded Matroska timestamps
    // by "unrounding" frame durations, or if not possible, approximating them.
    double tolerance = MP_PTS_ROUNDING_TOLERANCE;

    double total = 0;
    int num_dur = 0;
    for (int n = 1; n < mpctx->num_past_frames; n++) {
        // Eliminate likely outliers using a really dumb heuristic.
        double dur = mpctx->past_frames[n].duration;
        if (dur <= 0 || fabs(dur - duration) >= tolerance)
            break;
        total += dur;
        num_dur += 1;
    }
    double approx_duration = num_dur > 0 ? total / num_dur : duration;

    // Try if the demuxer frame rate fits - if so, just take it.
    if (demux_duration > 0) {
        // Note that even if each timestamp is within rounding tolerance, it
        // could literally not add up (e.g. if demuxer FPS is rounded itself).
        if (fabs(duration - demux_duration) < tolerance &&
            fabs(total - demux_duration * num_dur) < tolerance &&
            (num_dur >= 16 || num_dur >= mpctx->num_past_frames - 4))
        {
            approx_duration = demux_duration;
        }
    }

    mpctx->past_frames[0].duration = duration;
    mpctx->past_frames[0].approx_duration = approx_duration;

    MP_STATS(mpctx, "value %f frame-duration", MPMAX(0, duration));
    MP_STATS(mpctx, "value %f frame-duration-approx", MPMAX(0, approx_duration));
}

static void apply_video_crop(struct MPContext *mpctx, struct vo *vo)
{
    for (int n = 0; n < mpctx->num_next_frames; n++) {
        struct m_geometry *gm = &vo->opts->video_crop;
        struct mp_image_params p = mpctx->next_frames[n]->params;
        if (gm->xy_valid || (gm->wh_valid && (gm->w > 0 || gm->h > 0)))
        {
            m_rect_apply(&p.crop, p.w, p.h, gm);
        }

        if (p.crop.x1 == 0 && p.crop.y1 == 0)
            return;

        if (!mp_image_crop_valid(&p)) {
            char *str = m_option_type_rect.print(NULL, gm);
            MP_WARN(vo, "Ignoring invalid --video-crop=%s for %dx%d image\n",
                    str, p.w, p.h);
            talloc_free(str);
            *gm = (struct m_geometry){0};
            mp_property_do("video-crop", M_PROPERTY_SET, gm, mpctx);
            return;
        }
        mpctx->next_frames[n]->params.crop = p.crop;
    }
}

void write_video(struct MPContext *mpctx)
{
    struct MPOpts *opts = mpctx->opts;

    if (!mpctx->vo_chain)
        return;
    struct track *track = mpctx->vo_chain->track;
    struct vo_chain *vo_c = mpctx->vo_chain;
    struct vo *vo = vo_c->vo;

    if (vo_c->filter->reconfig_happened) {
        mp_notify(mpctx, MPV_EVENT_VIDEO_RECONFIG, NULL);
        vo_c->filter->reconfig_happened = false;
    }

    flush_scrub_cache_pending(mpctx);
    if (mpctx->scrub_prefetch_active)
        pump_scrub_prefetch(mpctx);

    // Actual playback starts when both audio and video are ready.
    if (mpctx->video_status == STATUS_READY)
        return;

    if (mpctx->paused && mpctx->video_status >= STATUS_READY)
        return;

    // Once the chain reached EOF nothing is read from it again.
    bool logical_eof = false;
    int r = VD_EOF;
    if (mpctx->video_status < STATUS_DRAINING)
        r = video_output_image(mpctx, &logical_eof);
    MP_TRACE(mpctx, "video_output_image: r=%d/eof=%d/st=%s\n", r, logical_eof,
             mp_status_str(mpctx->video_status));

    if (r < 0)
        goto error;

    if (r == VD_WAIT) {
        // Heuristic to detect underruns.
        if (mpctx->video_status == STATUS_PLAYING && !vo_still_displaying(vo) &&
            !vo_c->underrun_signaled)
        {
            vo_c->underrun = true;
            vo_c->underrun_signaled = true;
        }
        // Demuxer will wake us up for more packets to decode.
        return;
    }

    if (r == VD_EOF) {
        if (check_for_hwdec_fallback(mpctx))
            return;
        if (check_for_forced_eof(mpctx)) {
            uninit_video_chain(mpctx);
            handle_force_window(mpctx, true);
            return;
        }
        if (vo_c->filter->failed_output_conversion)
            goto error;

        mpctx->delay = 0;
        mpctx->last_av_difference = 0;

        if (mpctx->video_status <= STATUS_PLAYING) {
            mpctx->video_status = STATUS_DRAINING;
            get_relative_time(mpctx);
            if (vo_c->is_sparse && !mpctx->ao_chain) {
                MP_VERBOSE(mpctx, "assuming this is an image\n");
                mpctx->time_frame += opts->image_display_duration / opts->playback_speed;
            } else if (mpctx->last_frame_duration > 0 && !opts->untimed &&
                       !(vo->driver->caps & VO_CAP_UNTIMED))
            {
                MP_VERBOSE(mpctx, "using demuxer frame duration for last frame\n");
                mpctx->time_frame += mpctx->last_frame_duration;
            } else {
                mpctx->time_frame = 0;
            }
            // Encode mode can't honor this; it'll only delay finishing.
            if (mpctx->encode_lavc_ctx)
                mpctx->time_frame = 0;
        }

        // Wait for the VO to signal actual EOF, then exit if the frame timer
        // has expired.
        bool has_frame = vo_has_frame(vo); // maybe not configured
        if (mpctx->video_status == STATUS_DRAINING &&
            (vo_is_ready_for_frame(vo, -1) || !has_frame))
        {
            mpctx->time_frame -= get_relative_time(mpctx);
            mp_set_timeout(mpctx, mpctx->time_frame);
            if (mpctx->time_frame <= 0 || !has_frame) {
                MP_VERBOSE(mpctx, "video EOF reached\n");
                mpctx->video_status = STATUS_EOF;
                osd_set_subs_frozen(mpctx->osd, false);
                if (vo_is_file_loading(vo))
                    vo_set_file_loading(vo, false);
            }
        }

        // Avoid pointlessly spamming the logs every frame.
        if (!vo_c->is_sparse || !vo_c->sparse_eof_signalled) {
            MP_DBG(mpctx, "video EOF (status=%d)\n", mpctx->video_status);
            vo_c->sparse_eof_signalled = vo_c->is_sparse;
        }
        return;
    }

    if (r != VD_NEW_FRAME) {
        mp_wakeup_core(mpctx); // Decode more in next iteration.
        return;
    }

    // A sparse still-image stream may have no frame at the seek target.
    // Complete the restart without showing it.
    if (vo_c->is_sparse && mpctx->video_status < STATUS_READY) {
        double ref = mpctx->playback_pts != MP_NOPTS_VALUE
                        ? mpctx->playback_pts : mpctx->last_seek_pts;
        if (ref != MP_NOPTS_VALUE && mpctx->next_frames[0]->pts > ref + 1.0) {
            MP_VERBOSE(mpctx, "sparse video: frame %f is ahead of %f, not "
                       "showing it for the restart\n",
                       mpctx->next_frames[0]->pts, ref);
            mpctx->video_status = STATUS_READY;
            return;
        }
    }

    if (logical_eof && !mpctx->num_past_frames && mpctx->num_next_frames == 1 &&
        use_video_lookahead(mpctx) && !vo_c->is_sparse)
    {
        // Too much danger to accidentally mark video as sparse when e.g.
        // seeking exactly to the last frame, so as a heuristic, do this only
        // if it looks like the "first" video frame (unreliable, but often
        // works out well). Helps with seeking with single-image video tracks,
        // as well as detecting whether as video track is really an image.
        if (mpctx->next_frames[0]->pts == 0) {
            MP_VERBOSE(mpctx, "assuming single-image video stream\n");
            vo_c->is_sparse = true;
        }
    }

    // Inject vo crop to notify and reconfig if needed
    apply_video_crop(mpctx, vo);

    // Filter output is different from VO input?
    struct mp_image_params *p = &mpctx->next_frames[0]->params;
    if (!vo->params || !mp_image_params_static_equal(p, vo->params)) {
        // Changing config deletes the current frame; wait until it's finished.
        if (vo_still_displaying(vo)) {
            vo_request_wakeup_on_done(vo);
            return;
        }

        const struct vo_driver *info = mpctx->video_out->driver;
        char extra[20] = {0};
        if (p->p_w != p->p_h) {
            int d_w, d_h;
            mp_image_params_get_dsize(p, &d_w, &d_h);
            snprintf(extra, sizeof(extra), " => %dx%d", d_w, d_h);
        }
        char sfmt[20] = {0};
        if (p->hw_subfmt)
            snprintf(sfmt, sizeof(sfmt), "[%s]", mp_imgfmt_to_name(p->hw_subfmt));
        MP_INFO(mpctx, "VO: [%s] %dx%d%s %s%s\n",
                info->name, p->w, p->h, extra, mp_imgfmt_to_name(p->imgfmt), sfmt);
        MP_VERBOSE(mpctx, "VO: Description: %s\n", info->description);

        mp_scrub_cache_clear(mpctx);
        int vo_r = vo_reconfig2(vo, mpctx->next_frames[0]);
        if (vo_r < 0) {
            mpctx->error_playing = MPV_ERROR_VO_INIT_FAILED;
            goto error;
        }
        mp_notify(mpctx, MPV_EVENT_VIDEO_RECONFIG, NULL);
    } else {
        // Update parameters that don't require reconfiguring the VO.
        mp_mutex_lock(&vo->params_mutex);
        mp_image_params_update_dynamic(vo->params, p, vo->has_peak_detect_values);
        mp_mutex_unlock(&vo->params_mutex);
    }

    mpctx->time_frame -= get_relative_time(mpctx);
    update_avsync_before_frame(mpctx);

    // Enforce timing subtitles to video frames.
    osd_set_force_video_pts(mpctx->osd, MP_NOPTS_VALUE);

    if (!update_subtitles(mpctx, mpctx->next_frames[0]->pts)) {
        MP_VERBOSE(mpctx, "Video frame delayed due to waiting on subtitles.\n");
        return;
    }

    double time_frame = MPMAX(mpctx->time_frame, -1);
    int64_t pts = mp_time_ns() + (int64_t)(time_frame * 1e9);

    // wait until VO wakes us up to get more frames
    // (NB: in theory, the 1st frame after display sync mode change uses the
    //      wrong waiting mode)
    if (!vo_is_ready_for_frame(vo, mpctx->display_sync_active ? -1 : pts))
        return;

    // In encoding mode, wait for the ao to finish initializing.
    if (mpctx->encode_lavc_ctx && mpctx->current_track[0][STREAM_AUDIO] && !mpctx->ao)
        return;

    mp_assert(mpctx->num_next_frames >= 1);

    if (mpctx->num_past_frames >= MAX_NUM_VO_PTS)
        mpctx->num_past_frames--;
    MP_TARRAY_INSERT_AT(mpctx, mpctx->past_frames, mpctx->num_past_frames, 0,
                        (struct frame_info){0});
    mpctx->past_frames[0] = (struct frame_info){
        .pts = mpctx->next_frames[0]->pts,
        .num_vsyncs = -1,
    };
    calculate_frame_duration(mpctx);

    int req = vo_get_num_req_frames(mpctx->video_out);
    mp_assert(req >= 1 && req <= VO_MAX_REQ_FRAMES);
    struct vo_frame dummy = {
        .pts = pts,
        .duration = -1,
        .still = mpctx->step_frames > 0,
        .can_drop = opts->frame_dropping & 1,
        .num_frames = MPMIN(mpctx->num_next_frames, req),
        .num_vsyncs = 1,
    };
    for (int n = 0; n < dummy.num_frames; n++)
        dummy.frames[n] = mpctx->next_frames[n];
    struct vo_frame *frame = vo_frame_ref(&dummy);

    double diff = mpctx->past_frames[0].approx_duration;
    if (opts->untimed || (vo->driver->caps & VO_CAP_UNTIMED))
        diff = -1; // disable frame dropping and aspects of frame timing
    if (diff >= 0) {
        double speed = (mpctx->ao_chain && mpctx->audio_status == STATUS_PLAYING &&
                        mpctx->ao && !ao_untimed(mpctx->ao) &&
                        !mpctx->display_sync_active)
                       ? audio_speed_at_media(mpctx, mpctx->delay)
                       : mpctx->video_speed;
        diff /= speed;
        frame->duration = MP_TIME_S_TO_NS(MPCLAMP(diff, 0, 10));
    }

    mpctx->video_pts = mpctx->next_frames[0]->pts;
    mpctx->video_pts_unrounded = mpctx->next_pts_unrounded;
    mpctx->last_frame_duration =
        mpctx->next_frames[0]->pkt_duration / mpctx->video_speed;

    shift_frames(mpctx);

    schedule_frame(mpctx, frame);

    mpctx->osd_force_update = true;
    update_osd_msg(mpctx);

    vo_queue_frame(vo, frame);

    check_framedrop(mpctx, vo_c);

    // The frames were shifted down; "initialize" the new first entry.
    if (mpctx->num_next_frames >= 1)
        handle_new_frame(mpctx);

    mpctx->shown_vframes++;
    if (mpctx->video_status < STATUS_PLAYING) {
        mpctx->video_status = STATUS_READY;
        // After a seek, make sure to wait until the first frame is visible.
        if (!opts->video_latency_hacks) {
            vo_wait_frame(vo);
            MP_VERBOSE(mpctx, "first video frame after restart shown\n");
        }
        osd_set_subs_frozen(mpctx->osd, false);
    } else if (osd_get_subs_frozen(mpctx->osd)) {
        osd_set_subs_frozen(mpctx->osd, false);
    }
    if (vo_is_file_loading(vo))
        vo_set_file_loading(vo, false);

    mp_notify(mpctx, MPV_EVENT_TICK, NULL);

    // hr-seek past EOF -> returns last frame, but terminates playback. The
    // early EOF is needed to trigger the exit before the next seek is executed.
    // Always using early EOF breaks other cases, like images.
    if (logical_eof && !mpctx->num_next_frames && mpctx->ao_chain)
        mpctx->video_status = STATUS_EOF;

    if (mpctx->video_status != STATUS_EOF) {
        if (mpctx->step_frames > 0) {
            mpctx->step_frames--;
            if (!mpctx->step_frames) {
                set_pause_state(mpctx, true);
                step_frame_mute(mpctx, false);
            }
        }
        if (mpctx->max_frames == 0 && !mpctx->stop_play)
            mpctx->stop_play = AT_END_OF_FILE;
        if (mpctx->max_frames > 0)
            mpctx->max_frames--;
    }

    vo_c->underrun_signaled = false;

    if (mpctx->video_status == STATUS_EOF || mpctx->stop_play)
        mp_wakeup_core(mpctx);
    return;

error:
    MP_FATAL(mpctx, "Could not initialize video chain.\n");
    uninit_video_chain(mpctx);
    error_on_track(mpctx, track);
    handle_force_window(mpctx, true);
    if (mpctx->video_out && vo_is_file_loading(mpctx->video_out))
        vo_set_file_loading(mpctx->video_out, false);
    mp_wakeup_core(mpctx);
}
