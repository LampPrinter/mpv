/*
 * Objective-C C-ABI entrypoints for embedded libmpv macOS MetalLayer hosting.
 */

#import <Cocoa/Cocoa.h>
#include "mpv/mac_embed.h"
#include "osdep/mac/swift.h"

void mpv_mac_embed_begin_live_resize(void *host_view, int gravity)
{
    if (!host_view) return;
    [MacEmbedRegistry beginLiveResizeWithHost:(uintptr_t)host_view gravity:(int32_t)gravity];
}

void mpv_mac_embed_end_live_resize(void *host_view)
{
    if (!host_view) return;
    [MacEmbedRegistry endLiveResizeWithHost:(uintptr_t)host_view];
}

void mpv_mac_embed_set_live_resize_gravity(void *host_view, int gravity)
{
    if (!host_view) return;
    [MacEmbedRegistry setLiveResizeGravityWithHost:(uintptr_t)host_view gravity:(int32_t)gravity];
}

void mpv_mac_embed_set_aspect_transition_size(void *host_view, int w_px, int h_px, bool notify_resize)
{
    if (!host_view) return;
    [MacEmbedRegistry setAspectTransitionSizeWithHost:(uintptr_t)host_view
                                                width:(int32_t)w_px
                                               height:(int32_t)h_px
                                         notifyResize:notify_resize];
}

void mpv_mac_embed_set_waiting_for_transition_frame(void *host_view, bool waiting)
{
    if (!host_view) return;
    [MacEmbedRegistry setWaitingForTransitionFrameWithHost:(uintptr_t)host_view waiting:waiting];
}

void mpv_mac_embed_set_fs_animating(void *host_view, bool animating)
{
    if (!host_view) return;
    [MacEmbedRegistry setFsAnimatingWithHost:(uintptr_t)host_view animating:animating];
}

void mpv_mac_embed_set_visibility(void *host_view, bool visible)
{
    if (!host_view) return;
    [MacEmbedRegistry setVisibilityWithHost:(uintptr_t)host_view visible:visible];
}

void mpv_mac_embed_host_window_changed(void *host_view)
{
    if (!host_view) return;
    [MacEmbedRegistry hostWindowChangedWithHost:(uintptr_t)host_view];
}

void mpv_mac_embed_prepare_detach(void *host_view)
{
    if (!host_view) return;
    [MacEmbedRegistry prepareDetachWithHost:(uintptr_t)host_view];
}

void mpv_mac_embed_set_callbacks(void *host_view,
                                 mpv_mac_embed_cb on_live_resize_tick,
                                 mpv_mac_embed_cb on_transition_first_frame,
                                 mpv_mac_embed_cb on_video_reconfig,
                                 void *ctx)
{
    if (!host_view) return;
    [MacEmbedRegistry setCallbacksWithHost:(uintptr_t)host_view
                           onLiveResizeTick:on_live_resize_tick
                    onTransitionFirstFrame:on_transition_first_frame
                            onVideoReconfig:on_video_reconfig
                                       ctx:ctx];
}

void mpv_mac_embed_process_wheel(void *host_view, void *ns_event)
{
    if (!host_view || !ns_event) return;
    NSEvent *event = (__bridge NSEvent *)ns_event;
    [MacEmbedRegistry processWheelWithHost:(uintptr_t)host_view event:event];
}

void mpv_mac_embed_cancel_scroll_phase(void *host_view)
{
    if (!host_view) return;
    [MacEmbedRegistry cancelScrollPhaseWithHost:(uintptr_t)host_view];
}
