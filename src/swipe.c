/* ========================================================================= */
/**
 * @file swipe.c
 *
 * @copyright
 * Copyright (c) 2026 Big WindowMaker
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifdef WLMAKER_HAVE_ZONES

#include "swipe.h"

#include <libbase/libbase.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#undef WLR_USE_UNSTABLE

#include "toolkit/toolkit.h"

/* == Declarations ========================================================= */

/** Motion before the swipe takes a direction, in pixels. */
#define THRESHOLD_PX 16
/** The speed is that of about the last ... milliseconds. */
#define SPEED_MSEC 50.0
/** The workspaces go on for this long at the speed, in seconds. */
#define INERTIA 0.3

/** What the swipe moves. */
typedef enum {
    /** Not known yet, or there is no swipe. */
    SWIPE_UNDECIDED,
    /** The strip of the scrolling. */
    SWIPE_STRIP,
    /** The workspaces. */
    SWIPE_WORKSPACES,
    /** The overview: Its fingers are taken, it may not open sideways. */
    SWIPE_OVERVIEW_PENDING,
    /** The overview. */
    SWIPE_OVERVIEW,
    /** Nothing, until the fingers leave. */
    SWIPE_NOTHING,
} swipe_target_t;

/** State of a swipe. */
struct _wlmaker_swipe_t {
    /** Back-link. */
    wlmaker_server_t          *server_ptr;
    /** Configuration. */
    const wz_config           *cfg_ptr;
    /** The scrolling. */
    wlmaker_scroll_t          *scroll_ptr;
    /** The workspaces that come and go. */
    wlmaker_dynamic_workspaces_t *dynamic_ptr;
    /** The overview. */
    wlmaker_overview_t        *overview_ptr;

    /** The output it began on. Only valid while it is in the layout. */
    struct wlr_output         *wlr_output_ptr;
    /** What it moves. */
    swipe_target_t            target;
    /** Fingers on the touchpad. 0 for a drag with the button. */
    uint32_t                  fingers;
    /** Motion since it began, or since it has a target. */
    double                    x;
    /** See @ref _wlmaker_swipe_t::x. */
    double                    y;
    /** Speed along the direction it took, in pixels per second. */
    double                    speed;
    /** Time of the last motion. */
    uint32_t                  time_msec;
};

static bool _has_output(const wlmaker_swipe_t *swipe_ptr);
static double _factor(const wlmaker_swipe_t *swipe_ptr);
static double _workspaces_per_pixel(const wlmaker_swipe_t *swipe_ptr);
static double _overview_per_pixel(const wlmaker_swipe_t *swipe_ptr);
static bool _begin(wlmaker_swipe_t *swipe_ptr, const wlmim_swipe_t *event_ptr);
static void _update(
    wlmaker_swipe_t *swipe_ptr,
    const wlmim_swipe_t *event_ptr);
static void _end(wlmaker_swipe_t *swipe_ptr, const wlmim_swipe_t *event_ptr);

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmaker_swipe_t *wlmaker_swipe_create(
    wlmaker_server_t *server_ptr,
    const wz_config *cfg_ptr,
    wlmaker_scroll_t *scroll_ptr,
    wlmaker_dynamic_workspaces_t *dynamic_ptr,
    wlmaker_overview_t *overview_ptr)
{
    wlmaker_swipe_t *swipe_ptr = logged_calloc(1, sizeof(*swipe_ptr));
    if (NULL == swipe_ptr) return NULL;
    swipe_ptr->server_ptr = server_ptr;
    swipe_ptr->cfg_ptr = cfg_ptr;
    swipe_ptr->scroll_ptr = scroll_ptr;
    swipe_ptr->dynamic_ptr = dynamic_ptr;
    swipe_ptr->overview_ptr = overview_ptr;
    return swipe_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmaker_swipe_destroy(wlmaker_swipe_t *swipe_ptr)
{
    free(swipe_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmaker_swipe_handle(
    wlmaker_swipe_t *swipe_ptr,
    const wlmim_swipe_t *event_ptr)
{
    if (WLMIM_SWIPE_BEGIN == event_ptr->phase) {
        return _begin(swipe_ptr, event_ptr);
    }
    if (WLMIM_SWIPE_UPDATE == event_ptr->phase) {
        if (_has_output(swipe_ptr)) _update(swipe_ptr, event_ptr);
    } else {
        _end(swipe_ptr, event_ptr);
    }
    // The windows are not drawn: Nothing else has the overview follow.
    wlmaker_overview_mark(swipe_ptr->overview_ptr);
    return true;
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/** Returns whether the output it began on is still there. */
bool _has_output(const wlmaker_swipe_t *swipe_ptr)
{
    return NULL != wlr_output_layout_get(
        swipe_ptr->server_ptr->wlr_output_layout_ptr,
        swipe_ptr->wlr_output_ptr);
}

/* ------------------------------------------------------------------------- */
/** Returns how far the view moves, per pixel of the swipe. */
double _factor(const wlmaker_swipe_t *swipe_ptr)
{
    if (0 == swipe_ptr->fingers) return -1;
    const wz_scroll_live *live_ptr = &swipe_ptr->cfg_ptr->live;
    return live_ptr->natural ? -live_ptr->sensitivity : live_ptr->sensitivity;
}

/* ------------------------------------------------------------------------- */
/** Returns how many workspaces further a pixel of the swipe is. */
double _workspaces_per_pixel(const wlmaker_swipe_t *swipe_ptr)
{
    int distance = swipe_ptr->cfg_ptr->live.distance;
    if (0 == swipe_ptr->fingers) {
        int width;
        wlr_output_effective_resolution(
            swipe_ptr->wlr_output_ptr, &width, &distance);
    }
    return _factor(swipe_ptr) / BS_MAX(1, distance);
}

/* ------------------------------------------------------------------------- */
/** Returns how much further the overview opens, per pixel of the swipe. */
double _overview_per_pixel(const wlmaker_swipe_t *swipe_ptr)
{
    const wz_scroll_live *live_ptr = &swipe_ptr->cfg_ptr->live;
    return live_ptr->sensitivity / BS_MAX(1, live_ptr->distance);
}

/* ------------------------------------------------------------------------- */
/** A swipe begins. Returns whether it is one for the scrolling mode. */
bool _begin(wlmaker_swipe_t *swipe_ptr, const wlmim_swipe_t *event_ptr)
{
    const wz_scroll_live *live_ptr = &swipe_ptr->cfg_ptr->live;
    if (SWIPE_UNDECIDED != swipe_ptr->target) {
        // Another touchpad, before the end of the swipe on the first one.
        const wlmim_swipe_t end = { .cancelled = true };
        _end(swipe_ptr, &end);
    }
    bool overview = 0 != event_ptr->fingers && live_ptr->overview &&
        live_ptr->overview_fingers != live_ptr->fingers &&
        (uint32_t)live_ptr->overview_fingers == event_ptr->fingers;
    if (!wlmaker_scroll_active(swipe_ptr->scroll_ptr) ||
        !live_ptr->gestures ||
        (0 != event_ptr->fingers && !overview &&
         (uint32_t)live_ptr->fingers != event_ptr->fingers) ||
        wlmtk_desktop_locked(swipe_ptr->server_ptr->desktop_ptr)) {
        return false;
    }
    swipe_ptr->wlr_output_ptr = wlmaker_server_get_output_at_cursor(
        swipe_ptr->server_ptr);
    if (NULL == swipe_ptr->wlr_output_ptr) return false;
    swipe_ptr->fingers = event_ptr->fingers;
    swipe_ptr->target = overview ? SWIPE_OVERVIEW_PENDING : SWIPE_UNDECIDED;
    swipe_ptr->x = 0;
    swipe_ptr->y = 0;
    swipe_ptr->speed = 0;
    swipe_ptr->time_msec = event_ptr->time_msec;
    return true;
}

/* ------------------------------------------------------------------------- */
/** The fingers moved. */
void _update(wlmaker_swipe_t *swipe_ptr, const wlmim_swipe_t *event_ptr)
{
    swipe_ptr->x += event_ptr->dx;
    swipe_ptr->y += event_ptr->dy;
    if (SWIPE_UNDECIDED == swipe_ptr->target ||
        SWIPE_OVERVIEW_PENDING == swipe_ptr->target) {
        if (THRESHOLD_PX > hypot(swipe_ptr->x, swipe_ptr->y)) return;
        bool sideways = fabs(swipe_ptr->x) > fabs(swipe_ptr->y);
        if (SWIPE_OVERVIEW_PENDING == swipe_ptr->target) {
            swipe_ptr->target = sideways ? SWIPE_NOTHING : SWIPE_OVERVIEW;
        } else {
            swipe_ptr->target = sideways ? SWIPE_STRIP : SWIPE_WORKSPACES;
        }
        swipe_ptr->x = 0;
        swipe_ptr->y = 0;
        swipe_ptr->time_msec = event_ptr->time_msec;
        return;
    }

    double delta = SWIPE_STRIP == swipe_ptr->target ?
        event_ptr->dx : event_ptr->dy;
    swipe_ptr->speed *= exp(
        -(double)(event_ptr->time_msec - swipe_ptr->time_msec) / SPEED_MSEC);
    swipe_ptr->speed += delta * 1e3 / SPEED_MSEC;
    swipe_ptr->time_msec = event_ptr->time_msec;

    if (SWIPE_OVERVIEW == swipe_ptr->target) {
        // Up opens, whichever way the content scrolls.
        wlmaker_overview_drag(
            swipe_ptr->overview_ptr, -delta * _overview_per_pixel(swipe_ptr));
    } else if (SWIPE_STRIP == swipe_ptr->target) {
        wlmaker_scroll_swipe(
            swipe_ptr->scroll_ptr,
            wlmtk_desktop_get_shown_workspace(
                swipe_ptr->server_ptr->desktop_ptr,
                swipe_ptr->wlr_output_ptr),
            swipe_ptr->wlr_output_ptr,
            delta * _factor(swipe_ptr));
    } else if (SWIPE_WORKSPACES == swipe_ptr->target &&
               wlmaker_dynamic_workspaces_active(swipe_ptr->dynamic_ptr)) {
        wlmaker_dynamic_workspaces_drag(
            swipe_ptr->dynamic_ptr,
            swipe_ptr->wlr_output_ptr,
            swipe_ptr->y * _workspaces_per_pixel(swipe_ptr));
    }
}

/* ------------------------------------------------------------------------- */
/** The fingers left the touchpad. */
void _end(wlmaker_swipe_t *swipe_ptr, const wlmim_swipe_t *event_ptr)
{
    swipe_target_t target = swipe_ptr->target;
    swipe_ptr->target = SWIPE_UNDECIDED;
    double speed = 0;
    if (swipe_ptr->cfg_ptr->live.inertia && !event_ptr->cancelled) {
        // None of it is left if the fingers rested before.
        speed = swipe_ptr->speed * exp(
            -(double)(event_ptr->time_msec - swipe_ptr->time_msec) /
            SPEED_MSEC);
    }
    if (SWIPE_OVERVIEW == target) {
        wlmaker_overview_drag_end(
            swipe_ptr->overview_ptr,
            -INERTIA * speed * _overview_per_pixel(swipe_ptr));
        return;
    }
    if (SWIPE_STRIP == target) {
        wlmaker_scroll_swipe_end(
            swipe_ptr->scroll_ptr, speed * _factor(swipe_ptr));
        return;
    }
    if (SWIPE_WORKSPACES != target || !_has_output(swipe_ptr)) return;

    // The speed takes it to the next workspace, but not past it.
    double offset = swipe_ptr->y * _workspaces_per_pixel(swipe_ptr);
    double rest = offset + INERTIA * speed * _workspaces_per_pixel(swipe_ptr);
    rest = BS_MAX(floor(offset), BS_MIN(rest, ceil(offset)));
    if (wlmaker_dynamic_workspaces_active(swipe_ptr->dynamic_ptr)) {
        wlmaker_dynamic_workspaces_drop(
            swipe_ptr->dynamic_ptr, swipe_ptr->wlr_output_ptr, rest);
    } else if (0.5 <= rest) {
        wlmtk_desktop_switch_to_next_workspace(
            swipe_ptr->server_ptr->desktop_ptr);
    } else if (-0.5 >= rest) {
        wlmtk_desktop_switch_to_previous_workspace(
            swipe_ptr->server_ptr->desktop_ptr);
    }
}

#endif  // WLMAKER_HAVE_ZONES

/* == End of swipe.c ======================================================= */
