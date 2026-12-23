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

#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

#include <libavutil/common.h>

#include "common/common.h"

#include "stream/stream.h"

#include "osdep/timer.h"

#include "mpv_talloc.h"
#include "options/m_config.h"
#include "options/options.h"
#include "common/global.h"
#include "common/msg.h"
#include "common/stats.h"
#include "player/client.h"
#include "player/command.h"
#include "osd.h"
#include "osd_state.h"
#include "dec_sub.h"
#include "img_convert.h"
#include "draw_bmp.h"
#include "video/mp_image.h"
#include "video/mp_image_pool.h"

#define OPT_BASE_STRUCT struct osd_style_opts
static const m_option_t style_opts[] = {
    {"font", OPT_STRING(font)},
    {"font-size", OPT_FLOAT(font_size), M_RANGE(1, 9000)},
    {"color", OPT_COLOR(color)},
    {"outline-color", OPT_COLOR(outline_color)},
    {"back-color", OPT_COLOR(back_color)},
    {"outline-size", OPT_FLOAT(outline_size)},
    {"border-color", OPT_ALIAS("outline-color"), .alias_use_prefix = true},
    {"shadow-color", OPT_ALIAS("back-color"), .alias_use_prefix = true},
    {"border-style", OPT_CHOICE(border_style,
        {"outline-and-shadow", 1}, {"opaque-box", 3}, {"background-box", 4})},
    {"border-size", OPT_ALIAS("outline-size"), .alias_use_prefix = true},
    {"shadow-offset", OPT_FLOAT(shadow_offset)},
    {"spacing", OPT_FLOAT(spacing), M_RANGE(-10, 10)},
    {"margin-x", OPT_INT(margin_x), M_RANGE(0, INT_MAX)},
    {"margin-y", OPT_INT(margin_y), M_RANGE(0, INT_MAX)},
    {"margin-y-offset", OPT_INT(margin_y_offset)},
    {"align-x", OPT_CHOICE(align_x,
        {"left", -1}, {"center", 0}, {"right", +1})},
    {"align-y", OPT_CHOICE(align_y,
        {"top", -1}, {"center", 0}, {"bottom", +1})},
    {"blur", OPT_FLOAT(blur), M_RANGE(0, 20)},
    {"bold", OPT_BOOL(bold)},
    {"italic", OPT_BOOL(italic)},
    {"justify", OPT_CHOICE(justify,
        {"auto", 0}, {"left", 1}, {"center", 2}, {"right", 3})},
    {"font-provider", OPT_CHOICE(font_provider,
        {"auto", 0}, {"none", 1}, {"fontconfig", 2}), .flags = UPDATE_SUB_HARD},
    {"fonts-dir", OPT_STRING(fonts_dir),
        .flags = M_OPT_FILE | UPDATE_SUB_HARD},
    {0}
};

const struct m_sub_options osd_style_conf = {
    .opts = style_opts,
    .size = sizeof(struct osd_style_opts),
    .defaults = &(const struct osd_style_opts){
        .font = "sans-serif",
        .font_size = 30,
        .color = {255, 255, 255, 255},
        .outline_color = {0, 0, 0, 255},
        .back_color = {0, 0, 0, 175},
        .border_style = 1,
        .outline_size = 1.65,
        .shadow_offset = 0,
        .margin_x = 16,
        .margin_y = 16,
        .align_x = -1,
        .align_y = -1,
    },
    .change_flags = UPDATE_OSD,
};

const struct m_sub_options sub_style_conf = {
    .opts = style_opts,
    .size = sizeof(struct osd_style_opts),
    .defaults = &(const struct osd_style_opts){
        .font = "sans-serif",
        .font_size = 38,
        .color = {255, 255, 255, 255},
        .outline_color = {0, 0, 0, 255},
        .back_color = {0, 0, 0, 175},
        .border_style = 1,
        .outline_size = 1.65,
        .shadow_offset = 0,
        .margin_x = 19,
        .margin_y = 34,
        .align_x = 0,
        .align_y = 1,
    },
    .change_flags = UPDATE_OSD,
};

#undef OPT_BASE_STRUCT
#define OPT_BASE_STRUCT struct osd_bar_style_opts
static const m_option_t bar_style_opts[] = {
    {"align-x", OPT_FLOAT(align_x), M_RANGE(-1.0, +1.0)},
    {"align-y", OPT_FLOAT(align_y), M_RANGE(-1.0, +1.0)},
    {"w", OPT_FLOAT(w), M_RANGE(1, 100)},
    {"h", OPT_FLOAT(h), M_RANGE(0.1, 50)},
    {"outline-size", OPT_FLOAT(outline_size), M_RANGE(0, 1000.0)},
    {"border-size", OPT_ALIAS("osd-bar-outline-size")},
    {"marker-scale", OPT_FLOAT(marker_scale), M_RANGE(0, 100.0)},
    {"marker-min-size", OPT_FLOAT(marker_min_size), M_RANGE(0, 1000.0)},
    {"marker-style", OPT_CHOICE(marker_style,
        {"none", 0}, {"triangle", 1}, {"line", 2})},
    {0}
};

const struct m_sub_options osd_bar_style_conf = {
    .opts = bar_style_opts,
    .size = sizeof(struct osd_bar_style_opts),
    .defaults = &(const struct osd_bar_style_opts){
        .align_y = 0.5,
        .w = 75.0,
        .h = 3.125,
        .outline_size = 0.5,
        .marker_scale = 1.3,
        .marker_min_size = 1.6,
        .marker_style = 1,
    },
    .change_flags = UPDATE_OSD,
};

bool osd_res_equals(struct mp_osd_res a, struct mp_osd_res b)
{
    return a.w == b.w && a.h == b.h && a.ml == b.ml && a.mt == b.mt
        && a.mr == b.mr && a.mb == b.mb
        && a.display_par == b.display_par;
}

struct osd_state *osd_create(struct mpv_global *global)
{
    static_assert(MAX_OSD_PARTS >= OSDTYPE_COUNT, "");

    struct osd_state *osd = talloc_zero(NULL, struct osd_state);
    *osd = (struct osd_state) {
        .opts_cache = m_config_cache_alloc(osd, global, &mp_osd_render_sub_opts),
        .global = global,
        .log = mp_log_new(osd, global->log, "osd"),
        .force_video_pts = MP_NOPTS_VALUE,
        .stats = stats_ctx_create(osd, global, "osd"),
    };
    mp_mutex_init(&osd->lock);
    osd->opts = osd->opts_cache->opts;

    for (int n = 0; n < OSDTYPE_COUNT; n++) {
        struct osd_object *obj = talloc(osd, struct osd_object);
        *obj = (struct osd_object) {
            .type = n,
            .text = talloc_strdup(obj, ""),
            .progbar_state = {.type = -1},
            .vo_change_id = 1,
            .z_vo_change_id = {1, 1},
        };
        osd->objs[n] = obj;
    }

    osd->objs[OSDTYPE_SUB]->is_sub = true;
    osd->objs[OSDTYPE_SUB2]->is_sub = true;

    return osd;
}

void osd_free(struct osd_state *osd)
{
    if (!osd)
        return;
    osd_destroy_backend(osd);
    talloc_free(osd->objs[OSDTYPE_EXTERNAL2]->image_overlay);
    talloc_free(osd->objs[OSDTYPE_DISC_MENU]->image_overlay);
    mp_mutex_destroy(&osd->lock);
    talloc_free(osd);
}

void osd_set_text(struct osd_state *osd, const char *text)
{
    mp_mutex_lock(&osd->lock);
    struct osd_object *osd_obj = osd->objs[OSDTYPE_OSD];
    if (!text)
        text = "";
    if (strcmp(osd_obj->text, text) != 0) {
        talloc_free(osd_obj->text);
        osd_obj->text = talloc_strdup(osd_obj, text);
        osd_obj->osd_changed = true;
        osd->want_redraw_notification = true;
    }
    mp_mutex_unlock(&osd->lock);
}

void osd_set_sub(struct osd_state *osd, int index, struct dec_sub *dec_sub)
{
    mp_mutex_lock(&osd->lock);
    if (index >= 0 && index < 2) {
        struct osd_object *obj = osd->objs[OSDTYPE_SUB + index];
        obj->sub = dec_sub;
        obj->vo_change_id += 1;
    }
    osd->want_redraw_notification = true;
    mp_mutex_unlock(&osd->lock);
}

bool osd_get_render_subs_in_filter(struct osd_state *osd)
{
    mp_mutex_lock(&osd->lock);
    bool r = osd->render_subs_in_filter;
    mp_mutex_unlock(&osd->lock);
    return r;
}

void osd_set_render_subs_in_filter(struct osd_state *osd, bool s)
{
    mp_mutex_lock(&osd->lock);
    if (osd->render_subs_in_filter != s) {
        osd->render_subs_in_filter = s;

        int change_id = 0;
        for (int n = 0; n < OSDTYPE_COUNT; n++)
            change_id = MPMAX(change_id, osd->objs[n]->vo_change_id);
        for (int n = 0; n < OSDTYPE_COUNT; n++)
            osd->objs[n]->vo_change_id = change_id + 1;
    }
    mp_mutex_unlock(&osd->lock);
}

void osd_set_force_video_pts(struct osd_state *osd, double video_pts)
{
    atomic_store(&osd->force_video_pts, video_pts);
}

double osd_get_force_video_pts(struct osd_state *osd)
{
    return atomic_load(&osd->force_video_pts);
}

void osd_set_force_window(struct osd_state *osd, bool force_window)
{
    if (!osd)
        return;
    mp_mutex_lock(&osd->lock);
    bool prev = atomic_exchange(&osd->force_window, force_window);
    if (prev != force_window &&
        (atomic_load(&osd->suppress_external) || osd->resize_suppress_until_ns > 0))
    {
        struct osd_object *ext = osd->objs[OSDTYPE_EXTERNAL];
        struct osd_object *ext2 = osd->objs[OSDTYPE_EXTERNAL2];
        ext->vo_change_id += 1;
        ext->changed = true;
        ext2->vo_change_id += 1;
        ext2->osd_changed = true;
        osd->want_redraw_notification = true;
    }
    if (force_window)
        osd->resize_suppress_until_ns = 0;
    mp_mutex_unlock(&osd->lock);
}

void osd_set_vo_res(struct osd_state *osd, struct mp_osd_res res)
{
    if (!osd)
        return;
    mp_mutex_lock(&osd->lock);
    osd->latest_vo_res = res;
    mp_mutex_unlock(&osd->lock);
}

void osd_set_suppress_external(struct osd_state *osd, bool suppress)
{
    if (!osd)
        return;
    mp_mutex_lock(&osd->lock);
    bool prev = atomic_exchange(&osd->suppress_external, suppress);
    if (prev != suppress) {
        struct osd_object *ext = osd->objs[OSDTYPE_EXTERNAL];
        struct osd_object *ext2 = osd->objs[OSDTYPE_EXTERNAL2];
        ext->vo_change_id += 1;
        ext->changed = true;
        ext2->vo_change_id += 1;
        ext2->osd_changed = true;
        osd->want_redraw_notification = true;
    }
    if (!suppress && mp_time_ns() >= osd->resize_suppress_until_ns)
        osd->resize_suppress_until_ns = 0;
    mp_mutex_unlock(&osd->lock);
}

bool osd_get_suppress_external(struct osd_state *osd)
{
    return osd && atomic_load(&osd->suppress_external);
}

bool osd_last_render_suppressed_external(struct osd_state *osd)
{
    return osd && atomic_load(&osd->last_render_suppressed_external);
}

void osd_set_subs_frozen(struct osd_state *osd, bool frozen)
{
    if (!osd)
        return;
    if (frozen) {
        // Serialize with any in-flight osd_render() before the caller resets
        // subtitle decoders so VO redraws never sample cleared post-seek state
        // onto a retained pre-seek video frame.
        mp_mutex_lock(&osd->lock);
        atomic_store(&osd->subs_frozen, true);
        mp_mutex_unlock(&osd->lock);
    } else {
        atomic_store(&osd->subs_frozen, false);
    }
}

bool osd_get_subs_frozen(struct osd_state *osd)
{
    return osd && atomic_load(&osd->subs_frozen);
}

bool osd_has_visible_external(struct osd_state *osd)
{
    if (!osd || atomic_load(&osd->force_window))
        return false;
    bool visible = false;
    mp_mutex_lock(&osd->lock);
    struct osd_object *ext = osd->objs[OSDTYPE_EXTERNAL];
    for (int n = 0; n < ext->num_externals; n++) {
        struct osd_external *e = ext->externals[n];
        if (!e->ov.hidden && !e->ov.keep_on_resize &&
            e->ov.data && e->ov.data[0] != '\0')
        {
            visible = true;
            break;
        }
    }
    if (!visible) {
        struct osd_object *ext2 = osd->objs[OSDTYPE_EXTERNAL2];
        if (ext2->image_overlay && ext2->image_overlay->format &&
            ext2->image_overlay->num_parts > 0)
        {
            for (int i = 0; i < ext2->image_overlay->num_parts; i++) {
                if (!ext2->image_overlay->parts[i].bgra.keep_on_resize) {
                    visible = true;
                    break;
                }
            }
        }
    }
    mp_mutex_unlock(&osd->lock);
    return visible;
}

void osd_set_progbar(struct osd_state *osd, struct osd_progbar_state *s)
{
    mp_mutex_lock(&osd->lock);
    struct osd_object *osd_obj = osd->objs[OSDTYPE_OSD];
    osd_obj->progbar_state.type = s->type;
    osd_obj->progbar_state.value = s->value;
    osd_obj->progbar_state.num_stops = s->num_stops;
    MP_TARRAY_GROW(osd_obj, osd_obj->progbar_state.stops, s->num_stops);
    if (s->num_stops) {
        memcpy(osd_obj->progbar_state.stops, s->stops,
               sizeof(osd_obj->progbar_state.stops[0]) * s->num_stops);
    }
    osd_obj->osd_changed = true;
    osd->want_redraw_notification = true;
    mp_mutex_unlock(&osd->lock);
}

void osd_set_bitmaps(struct osd_state *osd, int type, struct sub_bitmaps *imgs)
{
    mp_mutex_lock(&osd->lock);
    struct osd_object *obj = osd->objs[type];
    talloc_free(obj->image_overlay);
    obj->image_overlay = sub_bitmaps_copy(NULL, imgs);
    obj->stale_on_resize = false;
    obj->was_hiding_non_keep = false;
    obj->vo_change_id += 1;
    osd->want_redraw_notification = true;
    mp_mutex_unlock(&osd->lock);
}

static void check_obj_resize(struct osd_state *osd, struct mp_osd_res res,
                             struct osd_object *obj)
{
    if (!osd_res_equals(res, obj->vo_res)) {
        bool real_resize = obj->vo_res.w > 0 && obj->vo_res.h > 0 &&
                           (res.w != obj->vo_res.w || res.h != obj->vo_res.h);
        obj->vo_res = res;
        obj->osd_changed = true;
        if (real_resize && !atomic_load(&osd->force_window)) {
            if (obj->type == OSDTYPE_EXTERNAL) {
                bool any_stale = false;
                for (int n = 0; n < obj->num_externals; n++) {
                    if (!obj->externals[n]->ov.hidden &&
                        !obj->externals[n]->ov.keep_on_resize)
                    {
                        obj->externals[n]->stale_on_resize = true;
                        any_stale = true;
                    }
                }
                if (any_stale) {
                    obj->changed = true;
                    osd->resize_suppress_until_ns = mp_time_ns() + MP_TIME_MS_TO_NS(180);
                }
            } else if (obj->type == OSDTYPE_EXTERNAL2) {
                if (obj->image_overlay && obj->image_overlay->format) {
                    bool any_stale = false;
                    for (int i = 0; i < obj->image_overlay->num_parts; i++) {
                        if (!obj->image_overlay->parts[i].bgra.keep_on_resize) {
                            any_stale = true;
                            break;
                        }
                    }
                    if (any_stale) {
                        obj->stale_on_resize = true;
                        osd->resize_suppress_until_ns = mp_time_ns() + MP_TIME_MS_TO_NS(180);
                    }
                }
            }
        }
        mp_client_broadcast_event_external(osd->global->client_api,
                                           MP_EVENT_WIN_RESIZE, NULL);
    }
}

// Optional. Can be called for faster reaction of OSD-generating scripts like
// osc.lua. This can achieve that the resize happens first, so that the OSD is
// generated at the correct resolution the first time the resized frame is
// rendered. Since the OSD doesn't (and can't) wait for the script, this
// increases the time in which the script can react, and also gets rid of the
// unavoidable redraw delay (though it will still be racy).
// Unnecessary for anything else.
void osd_resize(struct osd_state *osd, struct mp_osd_res res)
{
    mp_mutex_lock(&osd->lock);
    int types[] = {OSDTYPE_OSD, OSDTYPE_EXTERNAL, OSDTYPE_EXTERNAL2,
                   OSDTYPE_DISC_MENU, -1};
    for (int n = 0; types[n] >= 0; n++)
        check_obj_resize(osd, res, osd->objs[types[n]]);
    mp_mutex_unlock(&osd->lock);
}

static struct sub_bitmaps *render_object(struct osd_state *osd,
                                         struct osd_object *obj,
                                         struct mp_osd_res osdres, double video_pts,
                                         const bool sub_formats[SUBBITMAP_COUNT])
{
    int format = SUBBITMAP_LIBASS;
    if (!sub_formats[format] || osd->opts->force_rgba_osd)
        format = SUBBITMAP_BGRA;

    struct sub_bitmaps *res = NULL;

    check_obj_resize(osd, osdres, obj);

    if (obj->type == OSDTYPE_SUB) {
        if (obj->sub && sub_is_primary_visible(obj->sub))
            res = sub_get_bitmaps(obj->sub, obj->vo_res, format, video_pts);
    } else if (obj->type == OSDTYPE_SUB2) {
        if (obj->sub && sub_is_secondary_visible(obj->sub))
            res = sub_get_bitmaps(obj->sub, obj->vo_res, format, video_pts);
    } else if (obj->type == OSDTYPE_EXTERNAL2 ||
               obj->type == OSDTYPE_DISC_MENU) {
        bool force_win = atomic_load(&osd->force_window);
        bool suppress_ext = !force_win && atomic_load(&osd->suppress_external);
        bool stale_ext2 = false;
        if (obj->type == OSDTYPE_EXTERNAL2 && obj->stale_on_resize) {
            if (!force_win && osd->resize_suppress_until_ns > 0 &&
                mp_time_ns() < osd->resize_suppress_until_ns)
            {
                stale_ext2 = true;
            } else {
                obj->stale_on_resize = false;
            }
        }
        bool hide_non_keep = obj->type == OSDTYPE_EXTERNAL2 && (suppress_ext || stale_ext2);
        bool hide_changed = obj->was_hiding_non_keep != hide_non_keep;
        obj->was_hiding_non_keep = hide_non_keep;
        if (obj->image_overlay && obj->image_overlay->format) {
            bool any_visible = !hide_non_keep;
            if (hide_non_keep) {
                for (int i = 0; i < obj->image_overlay->num_parts; i++) {
                    if (obj->image_overlay->parts[i].bgra.keep_on_resize) {
                        any_visible = true;
                        break;
                    }
                }
            }
            if (any_visible) {
                res = sub_bitmaps_copy(NULL, obj->image_overlay); // need to be owner
                obj->image_overlay->change_id = 0;
                if (hide_non_keep) {
                    int out_n = 0;
                    for (int i = 0; i < res->num_parts; i++) {
                        if (res->parts[i].bgra.keep_on_resize)
                            res->parts[out_n++] = res->parts[i];
                    }
                    if (out_n != res->num_parts)
                        res->num_parts = out_n;
                }
                if (hide_changed)
                    res->change_id = 1;
                if (obj->type == OSDTYPE_EXTERNAL2 && obj->vo_res.w > 0 && obj->vo_res.h > 0) {
                    bool rescaled = false;
                    for (int i = 0; i < res->num_parts; i++) {
                        struct sub_bitmap *bi = &res->parts[i];
                        if (bi->bgra.res_x > 0 && bi->bgra.res_y > 0) {
                            double sx = (double)obj->vo_res.w / bi->bgra.res_x;
                            double sy = (double)obj->vo_res.h / bi->bgra.res_y;
                            double x0 = bi->bgra.vx * sx;
                            double y0 = bi->bgra.vy * sy;
                            double x1 = (bi->bgra.vx + bi->bgra.vdw) * sx;
                            double y1 = (bi->bgra.vy + bi->bgra.vdh) * sy;
                            bi->bgra.dx0 = (float)x0;
                            bi->bgra.dy0 = (float)y0;
                            bi->bgra.dx1 = (float)x1;
                            bi->bgra.dy1 = (float)y1;
                            bi->bgra.has_frect = true;
                            bi->x  = (int)lrint(x0);
                            bi->y  = (int)lrint(y0);
                            bi->dw = MPMAX(0, (int)lrint(x1) - bi->x);
                            bi->dh = MPMAX(0, (int)lrint(y1) - bi->y);
                            bi->bgra.corner_radius_px = (float)(bi->bgra.corner_radius * MPMIN(sx, sy));
                            rescaled = true;
                        } else {
                            bi->bgra.corner_radius_px = bi->bgra.corner_radius;
                        }
                    }
                    if (rescaled && obj->osd_changed)
                        res->change_id = 1;
                }
                obj->osd_changed = false;
            }
        }
    } else {
        res = osd_object_get_bitmaps(osd, obj, format);
    }

    if (obj->vo_had_output != !!res) {
        obj->vo_had_output = !!res;
        obj->vo_change_id += 1;
    }

    if (res) {
        obj->vo_change_id += res->change_id;

        res->render_index = obj->type;
        res->change_id = obj->vo_change_id;
    }

    return res;
}

static struct sub_bitmaps *make_bgra_z_slice(void *ta_parent,
                                             const struct sub_bitmaps *src,
                                             int render_index,
                                             int z_lo, int z_hi, bool lo_incl)
{
    int count = 0;
    for (int i = 0; i < src->num_parts; i++) {
        int z = src->parts[i].bgra.z;
        bool in = (lo_incl ? (z >= z_lo) : (z > z_lo)) && z <= z_hi;
        if (in)
            count++;
    }
    if (count == 0)
        return NULL;

    struct sub_bitmaps *slice = talloc_zero(ta_parent, struct sub_bitmaps);
    *slice = *src;
    slice->render_index = render_index;
    slice->packed = src->packed ? mp_image_new_ref(src->packed) : NULL;
    if (slice->packed)
        talloc_steal(slice, slice->packed);
    slice->parts = talloc_array(slice, struct sub_bitmap, count);
    slice->num_parts = 0;
    for (int i = 0; i < src->num_parts; i++) {
        int z = src->parts[i].bgra.z;
        bool in = (lo_incl ? (z >= z_lo) : (z > z_lo)) && z <= z_hi;
        if (in)
            slice->parts[slice->num_parts++] = src->parts[i];
    }
    return slice;
}

static void append_osd_item(struct osd_state *osd, struct sub_bitmap_list *list,
                            struct sub_bitmaps *imgs,
                            const bool formats[SUBBITMAP_COUNT])
{
    if (!imgs)
        return;
    if (imgs->num_parts > 0) {
        if (formats[imgs->format]) {
            talloc_steal(list, imgs);
            MP_TARRAY_APPEND(list, list->items, list->num_items, imgs);
            return;
        }
        MP_ERR(osd, "Can't render OSD part %d (format %d).\n",
               imgs->render_index, imgs->format);
    }
    talloc_free(imgs);
}

// Render OSD to a list of bitmap and return it. The returned object is
// refcounted. Typically you should hold it only for a short time, and then
// release it.
// draw_flags is a bit field of OSD_DRAW_* constants
struct sub_bitmap_list *osd_render(struct osd_state *osd, struct mp_osd_res res,
                                   double video_pts, int draw_flags,
                                   const bool formats[SUBBITMAP_COUNT])
{
    mp_mutex_lock(&osd->lock);

    int64_t start_time = mp_time_ns();

    struct sub_bitmap_list *list = talloc_zero(NULL, struct sub_bitmap_list);
    list->change_id = 1;
    list->w = res.w;
    list->h = res.h;

    double force_video_pts = atomic_load(&osd->force_video_pts);
    if (force_video_pts != MP_NOPTS_VALUE)
        video_pts = force_video_pts;

    bool suppress_ext = atomic_load(&osd->suppress_external) &&
                        !atomic_load(&osd->force_window);

    if (draw_flags & OSD_DRAW_SUB_FILTER)
        draw_flags |= OSD_DRAW_SUB_ONLY;

    bool freeze_subs = (draw_flags & OSD_DRAW_SKIP_FROZEN_SUBS) &&
                       atomic_load(&osd->subs_frozen) &&
                       force_video_pts == MP_NOPTS_VALUE;
    if (freeze_subs && (draw_flags & OSD_DRAW_SUB_ONLY)) {
        mp_mutex_unlock(&osd->lock);
        talloc_free(list);
        return NULL;
    }
    list->subs_frozen = freeze_subs && !(draw_flags & OSD_DRAW_OSD_ONLY);

    for (int n = 0; n < OSDTYPE_EXTERNAL; n++) {
        struct osd_object *obj = osd->objs[n];

        // Object is drawn into the video frame itself; don't draw twice
        if (osd->render_subs_in_filter && obj->is_sub &&
            !(draw_flags & OSD_DRAW_SUB_FILTER))
            continue;
        if (freeze_subs && obj->is_sub)
            continue;
        if ((draw_flags & OSD_DRAW_SUB_ONLY) && !obj->is_sub)
            continue;
        if ((draw_flags & OSD_DRAW_OSD_ONLY) && obj->is_sub)
            continue;

        char *stat_type_render = obj->is_sub ? "sub-render" : "osd-render";
        stats_time_start(osd->stats, stat_type_render);

        struct sub_bitmaps *imgs =
            render_object(osd, obj, res, video_pts, formats);

        stats_time_end(osd->stats, stat_type_render);

        append_osd_item(osd, list, imgs, formats);
        list->change_id += obj->vo_change_id;
    }

    if (!(draw_flags & OSD_DRAW_SUB_ONLY)) {
        struct osd_object *ext_obj = osd->objs[OSDTYPE_EXTERNAL];
        struct osd_object *ext2_obj = osd->objs[OSDTYPE_EXTERNAL2];

        stats_time_start(osd->stats, "osd-render");
        struct sub_bitmaps *ext2 = render_object(osd, ext2_obj, res, video_pts, formats);

        // Collect up to 2 distinct finite BGRA z-tiers (< INT_MAX) to interleave
        // BGRA overlay-add parts with ASS osd-overlay layers in unified z order.
        int splits[2];
        int num_splits = 0;
        if (ext2 && ext2->num_parts > 0) {
            for (int i = 0; i < ext2->num_parts; i++) {
                int z = ext2->parts[i].bgra.z;
                if (z == INT_MAX)
                    continue;
                bool dup = false;
                for (int k = 0; k < num_splits; k++) {
                    if (splits[k] == z) {
                        dup = true;
                        break;
                    }
                }
                if (dup)
                    continue;
                if (num_splits < 2) {
                    splits[num_splits++] = z;
                    if (num_splits == 2 && splits[0] > splits[1]) {
                        int tmp = splits[0];
                        splits[0] = splits[1];
                        splits[1] = tmp;
                    }
                } else if (z < splits[0]) {
                    splits[1] = splits[0];
                    splits[0] = z;
                } else if (z < splits[1]) {
                    splits[1] = z;
                }
            }
        }

        if (num_splits == 0) {
            struct sub_bitmaps *ext = render_object(osd, ext_obj, res, video_pts, formats);
            stats_time_end(osd->stats, "osd-render");
            append_osd_item(osd, list, ext, formats);
            list->change_id += ext_obj->vo_change_id;
            append_osd_item(osd, list, ext2, formats);
            list->change_id += ext2_obj->vo_change_id;
        } else {
            int ass_fmt = SUBBITMAP_LIBASS;
            if (!formats[ass_fmt] || osd->opts->force_rgba_osd)
                ass_fmt = SUBBITMAP_BGRA;
            check_obj_resize(osd, res, ext_obj);
            struct sub_bitmaps *ass_bands[3] = {0};
            osd_object_get_bitmaps_z_bands(osd, ext_obj, ass_fmt,
                                           splits, num_splits, ass_bands);

            static const int ass_slots[3] = { OSDTYPE_EXTERNAL, 6, 8 };
            static const int bgra_slots[3] = { OSDTYPE_EXTERNAL2, 7, 9 };

            // Band 0 ASS -> Band 0 BGRA (z <= splits[0])
            // Band 1 ASS -> Band 1 BGRA (splits[0] < z <= splits[1] or INT_MAX)
            // Band 2 ASS -> Band 2 BGRA (z > splits[1], when num_splits == 2)
            struct sub_bitmaps *bgra_bands[3] = {0};
            if (num_splits == 1) {
                bgra_bands[0] = make_bgra_z_slice(list, ext2, bgra_slots[0],
                                                  INT_MIN, splits[0], true);
                bgra_bands[1] = make_bgra_z_slice(list, ext2, bgra_slots[1],
                                                  splits[0], INT_MAX, false);
            } else {
                bgra_bands[0] = make_bgra_z_slice(list, ext2, bgra_slots[0],
                                                  INT_MIN, splits[0], true);
                bgra_bands[1] = make_bgra_z_slice(list, ext2, bgra_slots[1],
                                                  splits[0], splits[1], false);
                bgra_bands[2] = make_bgra_z_slice(list, ext2, bgra_slots[2],
                                                  splits[1], INT_MAX, false);
            }
            talloc_free(ext2);
            stats_time_end(osd->stats, "osd-render");

            for (int b = 0; b < 3; b++) {
                struct sub_bitmaps *ab = ass_bands[b];
                if (b == 0) {
                    if (ext_obj->vo_had_output != !!ab) {
                        ext_obj->vo_had_output = !!ab;
                        ext_obj->vo_change_id += 1;
                    }
                    if (ab) {
                        ext_obj->vo_change_id += ab->change_id;
                        ab->render_index = ass_slots[0];
                        ab->change_id = ext_obj->vo_change_id;
                    }
                    list->change_id += ext_obj->vo_change_id;
                } else {
                    int zi = b - 1;
                    if (ext_obj->z_vo_had_output[zi] != !!ab) {
                        ext_obj->z_vo_had_output[zi] = !!ab;
                        ext_obj->z_vo_change_id[zi] += 1;
                    }
                    if (ab) {
                        ext_obj->z_vo_change_id[zi] += ab->change_id;
                        ab->render_index = ass_slots[b];
                        ab->change_id = ext_obj->z_vo_change_id[zi];
                    }
                    list->change_id += ext_obj->z_vo_change_id[zi];
                }
                append_osd_item(osd, list, ab, formats);
                append_osd_item(osd, list, bgra_bands[b], formats);
            }
            list->change_id += ext2_obj->vo_change_id;
        }
    }

    double elapsed = MP_TIME_NS_TO_MS(mp_time_ns() - start_time);
    bool slow = elapsed > 5;
    mp_msg(osd->log, slow ? MSGL_DEBUG : MSGL_TRACE, "Spent %.3f ms in %s%s\n",
           elapsed, __func__, slow ? " (slow!)" : "");

    if (!(draw_flags & OSD_DRAW_SUB_ONLY))
        atomic_store(&osd->last_render_suppressed_external, suppress_ext);

    mp_mutex_unlock(&osd->lock);
    return list;
}

// Warning: this function should be considered legacy. Use osd_render() instead.
void osd_draw(struct osd_state *osd, struct mp_osd_res res,
              double video_pts, int draw_flags,
              const bool formats[SUBBITMAP_COUNT],
              void (*cb)(void *ctx, struct sub_bitmaps *imgs), void *cb_ctx)
{
    struct sub_bitmap_list *list =
        osd_render(osd, res, video_pts, draw_flags, formats);

    stats_time_start(osd->stats, "draw");

    for (int n = 0; n < list->num_items; n++)
        cb(cb_ctx, list->items[n]);

    stats_time_end(osd->stats, "draw");

    talloc_free(list);
}

// Calls mp_image_make_writeable() on the dest image if something is drawn.
// draw_flags as in osd_render().
void osd_draw_on_image(struct osd_state *osd, struct mp_osd_res res,
                       double video_pts, int draw_flags, struct mp_image *dest)
{
    osd_draw_on_image_p(osd, res, video_pts, draw_flags, NULL, dest);
}

// Like osd_draw_on_image(), but if dest needs to be copied to make it
// writeable, allocate images from the given pool. (This is a minor
// optimization to reduce "real" image sized memory allocations.)
void osd_draw_on_image_p(struct osd_state *osd, struct mp_osd_res res,
                         double video_pts, int draw_flags,
                         struct mp_image_pool *pool, struct mp_image *dest)
{
    struct sub_bitmap_list *list =
        osd_render(osd, res, video_pts, draw_flags, mp_draw_sub_formats);

    if (!list->num_items) {
        talloc_free(list);
        return;
    }

    if (!mp_image_pool_make_writeable(pool, dest))
        return; // on OOM, skip

    // Need to lock for the dumb osd->draw_cache thing.
    mp_mutex_lock(&osd->lock);

    if (!osd->draw_cache)
        osd->draw_cache = mp_draw_sub_alloc(osd, osd->global);

    stats_time_start(osd->stats, "draw-bmp");

    if (!mp_draw_sub_bitmaps(osd->draw_cache, dest, list))
        MP_WARN(osd, "Failed rendering OSD.\n");
    talloc_steal(osd, osd->draw_cache);

    stats_time_end(osd->stats, "draw-bmp");

    mp_mutex_unlock(&osd->lock);

    talloc_free(list);
}

// Setup the OSD resolution to render into an image with the given parameters.
// The interesting part about this is that OSD has to compensate the aspect
// ratio if the image does not have a 1:1 pixel aspect ratio.
struct mp_osd_res osd_res_from_image_params(const struct mp_image_params *p)
{
    return (struct mp_osd_res) {
        .w = p->w,
        .h = p->h,
        .display_par = p->p_h / (double)p->p_w,
    };
}

// Typically called to react to OSD style changes.
void osd_changed(struct osd_state *osd)
{
    mp_mutex_lock(&osd->lock);
    osd->objs[OSDTYPE_OSD]->osd_changed = true;
    osd->want_redraw_notification = true;
    // Done here for a lack of a better place.
    m_config_cache_update(osd->opts_cache);
    mp_mutex_unlock(&osd->lock);
}

bool osd_query_and_reset_want_redraw(struct osd_state *osd)
{
    mp_mutex_lock(&osd->lock);
    bool r = osd->want_redraw_notification;
    osd->want_redraw_notification = false;
    mp_mutex_unlock(&osd->lock);
    return r;
}

struct mp_osd_res osd_get_vo_res(struct osd_state *osd)
{
    mp_mutex_lock(&osd->lock);
    // Prefer the latest VO-reported dimensions (updated on resize even while
    // occluded) and fall back to OSDTYPE_OSD's rendered vo_res.
    struct mp_osd_res res = (osd->latest_vo_res.w > 0 && osd->latest_vo_res.h > 0)
        ? osd->latest_vo_res
        : osd->objs[OSDTYPE_OSD]->vo_res;
    mp_mutex_unlock(&osd->lock);
    return res;
}

// Position the subbitmaps in imgs on the screen. Basically, this fits the
// subtitle canvas (of size frame_w x frame_h) onto the screen, such that it
// fills the whole video area (especially if the video is magnified, e.g. on
// fullscreen). If compensate_par is >0, adjust the way the subtitles are
// "stretched" on the screen, and letter-box the result. If compensate_par
// is <0, strictly letter-box the subtitles according to the supplied aspect
// ratio. If it is 0, stretch them.
void osd_rescale_bitmaps(struct sub_bitmaps *imgs, int frame_w, int frame_h,
                         struct mp_osd_res res, double compensate_par)
{
    int vidw = res.w - res.ml - res.mr;
    int vidh = res.h - res.mt - res.mb;
    double xscale = (double)vidw / frame_w;
    double yscale = (double)vidh / frame_h;
    if (compensate_par < 0) {
        mp_assert(res.display_par);
        compensate_par = xscale / yscale / res.display_par / compensate_par * -1;
    }
    if (compensate_par > 0)
        xscale /= compensate_par;
    int cx = vidw / 2 - (int)(frame_w * xscale) / 2;
    int cy = vidh / 2 - (int)(frame_h * yscale) / 2;
    for (int i = 0; i < imgs->num_parts; i++) {
        struct sub_bitmap *bi = &imgs->parts[i];
        struct mp_rect rc = {
            .x0 = lrint(bi->x * xscale),
            .y0 = lrint(bi->y * yscale),
            .x1 = lrint((bi->x + bi->w) * xscale),
            .y1 = lrint((bi->y + bi->h) * yscale),
        };
        bi->x = rc.x0 + cx + res.ml;
        bi->y = rc.y0 + cy + res.mt;
        bi->dw = mp_rect_w(rc);
        bi->dh = mp_rect_h(rc);
    }
}

// Copy *in and return a new allocation of it. Free with talloc_free(). This
// will contain a refcounted copy of the image data.
//
// in->packed must be set and must be a refcounted image, unless there is no
// data (num_parts==0).
//
//  p_cache: if not NULL, then this points to a struct sub_bitmap_copy_cache*
//           variable. The function may set this to an allocation and may later
//           read it. You have to free it with talloc_free() when done.
//  in: valid struct, or NULL (in this case it also returns NULL)
//  returns: new copy, or NULL if there was no data in the input
struct sub_bitmaps *sub_bitmaps_copy(struct sub_bitmap_copy_cache **p_cache,
                                     struct sub_bitmaps *in)
{
    if (!in || !in->num_parts)
        return NULL;

    struct sub_bitmaps *res = talloc(NULL, struct sub_bitmaps);
    *res = *in;

    // Note: the p_cache thing is a lie and unused.

    // The bitmaps being refcounted is essential for performance, and for
    // not invalidating in->parts[*].bitmap pointers.
    mp_assert(in->packed && in->packed->bufs[0]);

    res->packed = mp_image_new_ref(res->packed);
    talloc_steal(res, res->packed);

    res->parts = NULL;
    MP_RESIZE_ARRAY(res, res->parts, res->num_parts);
    memcpy(res->parts, in->parts, sizeof(res->parts[0]) * res->num_parts);

    return res;
}
