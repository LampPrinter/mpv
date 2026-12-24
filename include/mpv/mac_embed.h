/* Copyright (C) 2026 Vela / Vernal Suite
 *
 * Embedded macOS NSView + MetalLayer C-ABI bridge for libmpv (vo=gpu-next + macvk).
 * Zero Swift ABI coupling, multi-window safe, thread-safe, pre-init resilient.
 */

#ifndef MPV_MAC_EMBED_H_
#define MPV_MAC_EMBED_H_

#include <stdbool.h>
#include <stdint.h>
#include "client.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum mpv_mac_resize_gravity {
    MPV_MAC_GRAVITY_ASPECT      = 0, /* .resizeAspect      (manual edge drag) */
    MPV_MAC_GRAVITY_ASPECT_FILL = 1, /* .resizeAspectFill  (pinch & auto-geometry) */
    MPV_MAC_GRAVITY_CENTER      = 2, /* .center            (C1 aspect lockVideoScale) */
} mpv_mac_resize_gravity;

typedef void (*mpv_mac_embed_cb)(void *ctx);

/* 1. Programmatic live resize + phase-locked 80-120 Hz CADisplayLink + vo->live_resize */
MPV_EXPORT void mpv_mac_embed_begin_live_resize(void *host_view, int gravity);
MPV_EXPORT void mpv_mac_embed_end_live_resize(void *host_view);
MPV_EXPORT void mpv_mac_embed_set_live_resize_gravity(void *host_view, int gravity);

/* 2. C1 aspect transition video-scale lock & first-frame deferral */
MPV_EXPORT void mpv_mac_embed_set_aspect_transition_size(void *host_view, int w_px, int h_px, bool notify_resize);
MPV_EXPORT void mpv_mac_embed_set_waiting_for_transition_frame(void *host_view, bool waiting);
MPV_EXPORT void mpv_mac_embed_set_fs_animating(void *host_view, bool animating);

/* 3. View lifecycle & safe teardown (invoke prepare_detach on main BEFORE mpv_terminate_destroy) */
MPV_EXPORT void mpv_mac_embed_set_visibility(void *host_view, bool visible);
MPV_EXPORT void mpv_mac_embed_host_window_changed(void *host_view);
MPV_EXPORT void mpv_mac_embed_prepare_detach(void *host_view);

/* 4. Phase-locked 120 Hz tick, transition first-frame, and video reconfig callbacks (all main-thread) */
MPV_EXPORT void mpv_mac_embed_set_callbacks(void *host_view,
                                            mpv_mac_embed_cb on_live_resize_tick,
                                            mpv_mac_embed_cb on_transition_first_frame,
                                            mpv_mac_embed_cb on_video_reconfig,
                                            void *ctx);

/* 5. Exact trackpad wheel phase + mp_input_set_wheel_touch parity */
MPV_EXPORT void mpv_mac_embed_process_wheel(void *host_view, void *ns_event);
MPV_EXPORT void mpv_mac_embed_cancel_scroll_phase(void *host_view);

#ifdef __cplusplus
}
#endif

#endif /* MPV_MAC_EMBED_H_ */
