/* ========================================================================= */
/**
 * @file scroll.c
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

#include "scroll.h"

#include <libbase/libbase.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>

#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/box.h>
#undef WLR_USE_UNSTABLE

#include "wz-scroll.h"
#include "wz-view.h"

/* == Declarations ========================================================= */

/** Width of the area at each side of the output that scrolls in a drag. */
#define EDGE_PX 48
/** Scrolling speed at the very edge, in pixels per second. */
#define EDGE_SPEED 1500.0
/** More outputs than any layout has. */
#define OUTPUTS_MAX 32
/** A swipe goes on for this long at the speed it was released, in seconds. */
#define SWIPE_INERTIA 0.3

/** Forward declaration: A strip. */
typedef struct _strip_t strip_t;
/** Forward declaration: State of a window. */
typedef struct _scroll_window_t scroll_window_t;

/** State of the scrolling. */
struct _wlmaker_scroll_t {
    /** Back-link. */
    wlmaker_server_t          *server_ptr;
    /** Configuration. */
    const wz_config           *cfg_ptr;
    /** The owner's callbacks. */
    wlmaker_scroll_owner_t    owner;
    /** Whether the mode is active. */
    bool                      active;
    /** The mode was entered, and the windows were not laid out yet. */
    bool                      entering;
    /** Windows move between strips here: No reaction to their signals. */
    bool                      transferring;
    /** The focus changes by a command, not by the pointer. */
    bool                      commanding;
    /** The overview shows the windows, and takes the clip off these. */
    bool                      overview;

    /** All windows: @ref scroll_window_t::dlnode. */
    bs_dllist_t               windows;
    /** All strips: @ref strip_t::dlnode. */
    bs_dllist_t               strips;
    /** Counter for @ref scroll_window_t::seq. */
    uint64_t                  last_seq;

    /** Pending relayout. NULL if none. */
    struct wl_event_source    *idle_source_ptr;
    /** Places computed for a strip, in the order of its columns and rows. */
    wz_view_item              *items_ptr;
    /** Number of elements at `items_ptr`. */
    int                       items_size;

    /** The window being dragged, NULL if none. */
    scroll_window_t           *drag_window_ptr;
    /** The strip below the pointer of the drag. */
    strip_t                   *drag_strip_ptr;
    /** The strip that follows a swipe. */
    strip_t                   *swipe_strip_ptr;
    /** Of a swipe over joined strips: The way since the last step. */
    double                    swiped;
    /** The strip with the focus, at the last layout. */
    strip_t                   *focused_strip_ptr;

    /** Listener for @ref wlmtk_desktop_events_t::window_mapped. */
    struct wl_listener        window_mapped_listener;
    /** Listener for @ref wlmtk_desktop_events_t::window_unmapped. */
    struct wl_listener        window_unmapped_listener;
};

/** The columns of one workspace on one output. */
struct _strip_t {
    /** Element of @ref _wlmaker_scroll_t::strips. */
    bs_dllist_node_t          dlnode;
    /** Back-link. */
    wlmaker_scroll_t          *scroll_ptr;

    /** The workspace. NULL while the mode is not active. */
    wlmtk_workspace_t         *workspace_ptr;
    /** Number of that workspace, to find it when entering the mode again. */
    int                       number;
    /** Name of the output. */
    char                      *output_name_ptr;

    /** The columns. IDs are pointers to @ref scroll_window_t. */
    wz_scroll                 s;
    /** Position of the view in the strip. */
    double                    view;
    /** The view stays, even if the active column is not entirely in it. */
    bool                      keep_view;
    /** Width of the area the column widths are for. 0: None yet. */
    int                       area_width;
    /** The gap between windows they are for. */
    int                       gap_in;
    /** The gap at the edge of the area they are for. */
    int                       gap_out;
    /** Active window of the previous layout, and its position. */
    long                      anchor_id;
    /** See @ref strip_t::anchor_id. */
    int                       anchor_x;
    /** View of the previous layout. */
    double                    placed_view;
    /** Columns out of view, on the left. */
    int                       nleft;
    /** Columns out of view, on the right. */
    int                       nright;

    /** The window opened last, while it has the focus. 0 if none. */
    long                      opened_id;
    /** The window that had the focus before. */
    long                      opener_id;
    /** The view before. */
    double                    opener_view;

    /** Output driving the animation. NULL: Nothing moves. */
    struct wlr_output         *clock_output_ptr;
    /** When the animation started, in milliseconds. */
    double                    start_msec;
    /** How long it takes, in milliseconds. */
    double                    duration_msec;
    /** Speed of the swipe that ended, until the next layout. */
    double                    release_speed;
    /** Time of the last frame, in milliseconds. */
    double                    frame_msec;
    /** Scrolling at the edge during a drag, in pixels per second. */
    double                    edge_speed;
    /** Listener for `wlr_output::events.frame`, while animating. */
    struct wl_listener        frame_listener;
    /** Listener for `wlr_output::events.destroy`, while animating. */
    struct wl_listener        output_destroy_listener;
};

/** State of a window. */
struct _scroll_window_t {
    /** Element of @ref _wlmaker_scroll_t::windows. */
    bs_dllist_node_t          dlnode;
    /** Back-link. */
    wlmaker_scroll_t          *scroll_ptr;
    /** The window. */
    wlmtk_window_t            *window_ptr;
    /** Number in the order the windows were mapped. */
    uint64_t                  seq;

    /** The strip it is in. NULL if none. */
    strip_t                   *strip_ptr;
    /** The strip of an output that is gone, to go back to. */
    strip_t                   *home_strip_ptr;
    /** The strip it is about to join, in a relayout. */
    strip_t                   *joining_strip_ptr;
    /** Whether the owner was told that it entered. */
    bool                      entered;

    /** Its place in the strip, layout coordinates. */
    wz_rect                   rect;
    /** Behind another tab of its column. */
    bool                      covered;
    /** Whether `x` and `y` hold a position. */
    bool                      placed;
    /** Position shown: on the way to `rect` while animating. */
    int                       x;
    /** See @ref scroll_window_t::x. */
    int                       y;
    /** Position the animation started from. */
    int                       from_x;
    /** See @ref scroll_window_t::from_x. */
    int                       from_y;
    /** It moved without the client being told its position. */
    bool                      moved;
    /** It is on its way from the strip of another output: Not clipped. */
    bool                      crossing;
    /** Size requested last. 0 to request it in any case. */
    int                       requested_width;
    /** See @ref scroll_window_t::requested_width. */
    int                       requested_height;
    /** States at the last signal. */
    bool                      was_fullscreen;
    /** See @ref scroll_window_t::was_fullscreen. */
    bool                      was_maximized;

    /** Its place when it left the strip (minimized): A window beside it... */
    scroll_window_t           *slot_mate_ptr;
    /** ...its column... */
    int                       slot_column;
    /** ...its row... */
    int                       slot_row;
    /** ...and the column's width. 0: No such memory. */
    int                       slot_width;

    /** Listener for @ref wlmtk_window_events_t::set_activated. */
    struct wl_listener        activated_listener;
    /** Listener for @ref wlmtk_window_events_t::state_changed. */
    struct wl_listener        state_changed_listener;
    /** Listener for @ref wlmtk_window_events_t::title_changed. */
    struct wl_listener        title_changed_listener;
};

static scroll_window_t *_window(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr,
    bool create);
static void _window_destroy(scroll_window_t *w);
static void _window_take_out(scroll_window_t *w, bool focus_next);
static void _window_leave(scroll_window_t *w, bool restore);
static void _window_show(
    scroll_window_t *w,
    const struct wlr_box *area_ptr,
    int x,
    int y,
    bool settled);

static strip_t *_strip(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    bool create);
static void _strip_destroy(strip_t *strip_ptr);
static struct wlr_output *_strip_output(const strip_t *strip_ptr);
static wz_view_ctx _strip_ctx(
    const strip_t *strip_ptr,
    struct wlr_output *wlr_output_ptr);
static void _strip_insert(strip_t *strip_ptr, scroll_window_t *w, int width);
static void _strip_arrange(strip_t *strip_ptr, bool animate);
static void _strip_settle(strip_t *strip_ptr);
static void _strip_start(strip_t *strip_ptr, struct wlr_output *wlr_output_ptr);
static void _strip_stop(strip_t *strip_ptr);
static double _strip_progress(const strip_t *strip_ptr);
static void _strip_show(
    strip_t *strip_ptr,
    const struct wlr_box *area_ptr,
    double done,
    bool settled);
static bool _send_column(
    strip_t *from_ptr,
    int col,
    strip_t *to_ptr,
    int at,
    bool activate);
static bool _strip_set_area(
    strip_t *strip_ptr,
    const wz_scroll_params *p_ptr,
    int area_width);
static void _strip_activate(strip_t *strip_ptr);
static strip_t *_strip_beside(strip_t *strip_ptr, int dir);
static strip_t *_strip_far(strip_t *strip_ptr, int dir);
static bool _joined(
    const wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr);
static strip_t *_strip_of_active_window(wlmaker_scroll_t *scroll_ptr);

static void _relayout(void *ud_ptr);
static void _handle_window_mapped(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_window_unmapped(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_activated(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_state_changed(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_title_changed(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_frame(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_output_destroy(
    struct wl_listener *listener_ptr,
    void *data_ptr);

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmaker_scroll_t *wlmaker_scroll_create(
    wlmaker_server_t *server_ptr,
    const wz_config *cfg_ptr,
    const wlmaker_scroll_owner_t *owner_ptr)
{
    wlmaker_scroll_t *scroll_ptr = logged_calloc(1, sizeof(*scroll_ptr));
    if (NULL == scroll_ptr) return NULL;
    scroll_ptr->server_ptr = server_ptr;
    scroll_ptr->cfg_ptr = cfg_ptr;
    scroll_ptr->owner = *owner_ptr;

    wlmtk_desktop_events_t *e = wlmtk_desktop_events(server_ptr->desktop_ptr);
    wlmtk_util_connect_listener_signal(
        &e->window_mapped,
        &scroll_ptr->window_mapped_listener,
        _handle_window_mapped);
    wlmtk_util_connect_listener_signal(
        &e->window_unmapped,
        &scroll_ptr->window_unmapped_listener,
        _handle_window_unmapped);
    return scroll_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_destroy(wlmaker_scroll_t *scroll_ptr)
{
    if (NULL == scroll_ptr) return;
    wlmtk_util_disconnect_listener(&scroll_ptr->window_unmapped_listener);
    wlmtk_util_disconnect_listener(&scroll_ptr->window_mapped_listener);
    if (NULL != scroll_ptr->idle_source_ptr) {
        wl_event_source_remove(scroll_ptr->idle_source_ptr);
    }
    while (NULL != scroll_ptr->windows.head_ptr) {
        _window_destroy(BS_CONTAINER_OF(
            scroll_ptr->windows.head_ptr, scroll_window_t, dlnode));
    }
    while (NULL != scroll_ptr->strips.head_ptr) {
        _strip_destroy(BS_CONTAINER_OF(
            scroll_ptr->strips.head_ptr, strip_t, dlnode));
    }
    free(scroll_ptr->items_ptr);
    free(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_enter(wlmaker_scroll_t *scroll_ptr)
{
    if (scroll_ptr->active) return;
    scroll_ptr->active = true;
    scroll_ptr->entering = true;
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_leave(
    wlmaker_scroll_t *scroll_ptr,
    bool (*keep)(void *ud_ptr, struct wlr_output *wlr_output_ptr))
{
    if (!scroll_ptr->active) return;
    scroll_ptr->active = false;
    scroll_ptr->drag_window_ptr = NULL;
    scroll_ptr->drag_strip_ptr = NULL;
    scroll_ptr->swipe_strip_ptr = NULL;

    for (bs_dllist_node_t *n = scroll_ptr->windows.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        scroll_window_t *w = BS_CONTAINER_OF(n, scroll_window_t, dlnode);
        if (!w->entered) continue;
        struct wlr_output *o = NULL != w->strip_ptr ?
            _strip_output(w->strip_ptr) :
            wlmtk_window_get_wlr_output(w->window_ptr);
        _window_leave(
            w, NULL == o || !keep(scroll_ptr->owner.ud_ptr, o));
    }

    for (bs_dllist_node_t *n = scroll_ptr->strips.head_ptr; NULL != n;) {
        strip_t *strip_ptr = BS_CONTAINER_OF(n, strip_t, dlnode);
        n = n->next_ptr;
        _strip_stop(strip_ptr);
        if (0 < strip_ptr->s.ncol && NULL != strip_ptr->workspace_ptr) {
            const char *name_ptr;
            wlmtk_workspace_get_details(
                strip_ptr->workspace_ptr, &name_ptr, &strip_ptr->number);
        }
        strip_ptr->workspace_ptr = NULL;
        if (0 == strip_ptr->s.ncol) _strip_destroy(strip_ptr);
    }
}

/* ------------------------------------------------------------------------- */
bool wlmaker_scroll_active(const wlmaker_scroll_t *scroll_ptr)
{
    return scroll_ptr->active;
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_mark(wlmaker_scroll_t *scroll_ptr)
{
    if (!scroll_ptr->active || NULL != scroll_ptr->idle_source_ptr) return;
    scroll_ptr->idle_source_ptr = wl_event_loop_add_idle(
        wl_display_get_event_loop(scroll_ptr->server_ptr->wl_display_ptr),
        _relayout,
        scroll_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_outputs_changed(wlmaker_scroll_t *scroll_ptr)
{
    if (!scroll_ptr->active) return;
    for (bs_dllist_node_t *n = scroll_ptr->windows.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        scroll_window_t *w = BS_CONTAINER_OF(n, scroll_window_t, dlnode);
        if (NULL != w->strip_ptr && NULL == _strip_output(w->strip_ptr)) {
            wlmtk_window_set_preferred_wlr_output(w->window_ptr, NULL);
        }
    }
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmaker_scroll_has(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr,
    struct wlr_box *box_ptr,
    bool *visible_ptr)
{
    scroll_window_t *w = _window(scroll_ptr, window_ptr, false);
    if (!scroll_ptr->active || NULL == w || NULL == w->strip_ptr) return false;
    struct wlr_box box = { w->rect.x, w->rect.y, w->rect.w, w->rect.h };
    if (NULL != box_ptr) *box_ptr = box;
    if (NULL != visible_ptr) {
        struct wlr_output *o = _strip_output(w->strip_ptr);
        struct wlr_box area = {};
        if (NULL != o) {
            area = wlmtk_desktop_get_usable_area(
                scroll_ptr->server_ptr->desktop_ptr, o);
        }
        *visible_ptr = !w->covered &&
            wlr_box_intersection(&box, &box, &area);
    }
    return true;
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_drag_begin(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr)
{
    scroll_window_t *w = _window(scroll_ptr, window_ptr, false);
    if (!scroll_ptr->active || NULL == w || NULL == w->strip_ptr) return;
    scroll_ptr->drag_window_ptr = w;
    wlmtk_element_set_clip(wlmtk_window_element(window_ptr), NULL);
}

/**
 * Moves the focus within the strip. At its end, it goes on to the strip of
 * the next output, if these are joined.
 *
 * @return Whether the focus moved.
 */
static bool _focus(strip_t *strip_ptr, int dir)
{
    bool moved = wz_scroll_focus(&strip_ptr->s, dir);
    if (!moved && (WZ_LEFT == dir || WZ_RIGHT == dir) &&
        _joined(strip_ptr->scroll_ptr, strip_ptr->workspace_ptr)) {
        do {
            strip_ptr = _strip_beside(strip_ptr, dir);
        } while (NULL != strip_ptr && 0 == strip_ptr->s.ncol);
        if (NULL == strip_ptr) return false;
        if (WZ_LEFT == dir) {
            wz_scroll_focus_last(&strip_ptr->s);
        } else {
            wz_scroll_focus_first(&strip_ptr->s);
        }
        moved = true;
    }
    if (!moved) return false;
    strip_ptr->keep_view = false;
    _strip_activate(strip_ptr);
    return true;
}

/** Puts the window where a drop at the position has it. */
static void _drop(
    wz_scroll *s_ptr,
    const wz_view_ctx *ctx_ptr,
    double view,
    long id,
    int width,
    double x,
    double y)
{
    int col, row;
    if (wz_view_drop(s_ptr, ctx_ptr, view, (int)x, (int)y, id, &col, &row) &&
        (wz_scroll_put(s_ptr, id, col, row) || wz_scroll_has(s_ptr, id))) {
        return;
    }
    if (!wz_scroll_has(s_ptr, id)) {
        wz_scroll_insert(s_ptr, id, width, WZ_SCROLL_INSERT_COLUMN);
        if (col > wz_scroll_find(s_ptr, id, NULL)) ++col;
    }
    wz_scroll_move_to(s_ptr, id, col);
}

/** Returns where a column goes that is dropped at the position. */
static int _drop_column_at(
    const wz_scroll *s_ptr,
    const wz_view_ctx *ctx_ptr,
    double view,
    long id,
    double x,
    double y)
{
    int col, row;
    bool inside = wz_view_drop(
        s_ptr, ctx_ptr, view, (int)x, (int)y, id, &col, &row);
    return inside ? col + 1 : col;
}

/** Moves the column of the window within the strip, before that at `at`. */
static void _move_column_before(wz_scroll *s_ptr, long id, int at)
{
    int from = wz_scroll_find(s_ptr, id, NULL);
    wz_scroll_activate(s_ptr, id);
    wz_scroll_move_column(s_ptr, from < at ? at - 1 : at);
}

/** What the strip activates is next in line for the workspace's focus. */
static void _raise_next(strip_t *strip_ptr)
{
    scroll_window_t *next_ptr =
        (scroll_window_t*)(intptr_t)wz_scroll_active_id(&strip_ptr->s);
    if (NULL == next_ptr) return;
    wlmtk_workspace_raise_window(
        strip_ptr->workspace_ptr, next_ptr->window_ptr);
}

/**
 * Returns the place the window takes if dropped at the position, or an empty
 * rectangle if out of memory.
 *
 * @param w
 * @param strip_ptr
 * @param ctx_ptr
 * @param x                   Layout coordinates.
 * @param y
 * @param column              Whether its whole column is dropped.
 */
static wz_rect _preview_drop(
    const scroll_window_t *w,
    const strip_t *strip_ptr,
    const wz_view_ctx *ctx_ptr,
    double x,
    double y,
    bool column)
{
    wz_rect rect = {};
    long id = (long)(intptr_t)w;
    wz_scroll to, from;
    wz_scroll_init(&to);
    wz_scroll_init(&from);
    if (!wz_scroll_copy(&to, &strip_ptr->s)) return rect;
    int at = _drop_column_at(&to, ctx_ptr, strip_ptr->view, id, x, y);
    bool dropped = true;
    if (!column) {
        _drop(&to, ctx_ptr, strip_ptr->view, id, w->rect.w, x, y);
    } else if (w->strip_ptr == strip_ptr) {
        _move_column_before(&to, id, at);
    } else {
        dropped = wz_scroll_copy(&from, &w->strip_ptr->s) &&
            wz_scroll_send_column(
                &to, at, &from, wz_scroll_find(&from, id, NULL));
    }
    int n = wz_scroll_count(&to);
    wz_view_item *items_ptr = dropped ?
        logged_calloc(n, sizeof(*items_ptr)) : NULL;
    if (NULL != items_ptr) {
        n = wz_view_place(&to, ctx_ptr, strip_ptr->view, items_ptr, n);
        for (int i = 0; i < n; ++i) {
            if (items_ptr[i].id == id) rect = items_ptr[i].r;
        }
        free(items_ptr);
    }
    wz_scroll_free(&from);
    wz_scroll_free(&to);
    return rect;
}

/** Moves the window (or its column) to the strip, see @ref _preview_drop. */
static void _drop_into(
    scroll_window_t *w,
    strip_t *to_ptr,
    struct wlr_output *wlr_output_ptr,
    double x,
    double y,
    bool column)
{
    wlmaker_scroll_t *scroll_ptr = w->scroll_ptr;
    strip_t *from_ptr = w->strip_ptr;
    long id = (long)(intptr_t)w;
    wz_view_ctx ctx = _strip_ctx(to_ptr, wlr_output_ptr);
    if (0 == to_ptr->area_width) {
        _strip_set_area(to_ptr, ctx.p, ctx.area.w);
    }
    wlmtk_window_t *moved[WZ_SCROLL_MAX_ROWS] = { w->window_ptr };
    int n = 1;
    if (column) {
        int from = wz_scroll_find(&from_ptr->s, id, NULL);
        if (0 > from) return;
        int at = _drop_column_at(&to_ptr->s, &ctx, to_ptr->view, id, x, y);
        n = from_ptr->s.col[from].n;
        for (int r = 0; r < n; ++r) {
            moved[r] = ((scroll_window_t*)(intptr_t)
                        from_ptr->s.col[from].id[r])->window_ptr;
        }
        if (from_ptr == to_ptr) {
            _move_column_before(&to_ptr->s, id, at);
        } else if (!_send_column(from_ptr, from, to_ptr, at, true)) {
            return;
        }
        from_ptr->keep_view = false;
    } else {
        int width = w->rect.w;
        if (from_ptr != to_ptr) _window_take_out(w, false);
        _drop(&to_ptr->s, &ctx, to_ptr->view, id, width, x, y);
        if (wz_scroll_has(&to_ptr->s, id)) w->strip_ptr = to_ptr;
    }
    if (from_ptr->workspace_ptr != to_ptr->workspace_ptr) {
        _raise_next(from_ptr);
        scroll_ptr->transferring = true;
        for (int r = 0; r < n; ++r) {
            wlmtk_workspace_transfer_window(moved[r], to_ptr->workspace_ptr);
        }
        scroll_ptr->transferring = false;
    }
    to_ptr->keep_view = false;
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
struct wlr_output *wlmaker_scroll_drag_motion(
    wlmaker_scroll_t *scroll_ptr,
    double x,
    double y,
    wz_rect *target_ptr)
{
    scroll_window_t *w = scroll_ptr->drag_window_ptr;
    if (NULL == w) return NULL;
    struct wlr_output *o = wlr_output_layout_output_at(
        scroll_ptr->server_ptr->wlr_output_layout_ptr, x, y);
    if (NULL == o) return NULL;
    wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_shown_workspace(
        scroll_ptr->server_ptr->desktop_ptr, o);
    if (NULL == ws_ptr) return NULL;
    strip_t *strip_ptr = _strip(scroll_ptr, ws_ptr, o, true);
    if (NULL == strip_ptr) return NULL;
    if (NULL != scroll_ptr->drag_strip_ptr &&
        scroll_ptr->drag_strip_ptr != strip_ptr) {
        scroll_ptr->drag_strip_ptr->edge_speed = 0;
    }
    scroll_ptr->drag_strip_ptr = strip_ptr;
    wz_view_ctx ctx = _strip_ctx(strip_ptr, o);

    double speed = 0;
    if (scroll_ptr->cfg_ptr->live.edge_scroll) {
        double left = ctx.area.x + EDGE_PX - x;
        double right = x - (ctx.area.x + ctx.area.w - EDGE_PX);
        if (0 < left) {
            speed = -EDGE_SPEED * BS_MIN(1.0, left / EDGE_PX);
        } else if (0 < right) {
            speed = EDGE_SPEED * BS_MIN(1.0, right / EDGE_PX);
        }
    }
    if ((0 != speed) != (0 != strip_ptr->edge_speed)) {
        wlmaker_scroll_mark(scroll_ptr);
    }
    strip_ptr->edge_speed = speed;

    wz_rect rect = _preview_drop(w, strip_ptr, &ctx, x, y, false);
    struct wlr_box box = { rect.x, rect.y, rect.w, rect.h };
    struct wlr_box area = { ctx.area.x, ctx.area.y, ctx.area.w, ctx.area.h };
    if (!wlr_box_intersection(&box, &box, &area)) return NULL;
    *target_ptr = (wz_rect){ box.x, box.y, box.width, box.height };
    return o;
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_drag_end(
    wlmaker_scroll_t *scroll_ptr,
    double x,
    double y,
    bool cancelled)
{
    scroll_window_t *w = scroll_ptr->drag_window_ptr;
    strip_t *to_ptr = scroll_ptr->drag_strip_ptr;
    scroll_ptr->drag_window_ptr = NULL;
    scroll_ptr->drag_strip_ptr = NULL;
    if (NULL != to_ptr) to_ptr->edge_speed = 0;
    if (NULL == w || NULL == w->strip_ptr) return;

    // From where it was dropped, it moves to its place.
    struct wlr_box box = wlmtk_window_get_bounding_box(w->window_ptr);
    w->x = box.x;
    w->y = box.y;
    w->moved = true;
    wlmaker_scroll_mark(scroll_ptr);
    struct wlr_output *o = NULL != to_ptr ? _strip_output(to_ptr) : NULL;
    if (cancelled || NULL == o) return;

    _drop_into(w, to_ptr, o, x, y, false);
    _strip_activate(to_ptr);
}

/**
 * Has the focus follow a swipe, as no column is between two outputs: One
 * column for every half of its width.
 */
static void _swipe_joined(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    double by)
{
    scroll_window_t *w = _window(
        scroll_ptr, wlmtk_workspace_get_activated_window(workspace_ptr),
        false);
    strip_t *strip_ptr = NULL != w && NULL != w->strip_ptr ?
        w->strip_ptr :
        _strip(scroll_ptr, workspace_ptr, wlr_output_ptr, false);
    if (NULL == strip_ptr || 0 == strip_ptr->s.ncol) return;
    const wz_scroll *s = &strip_ptr->s;
    double step = BS_MAX(1, s->col[s->active].width / 2);
    scroll_ptr->swiped += by;
    if (step > fabs(scroll_ptr->swiped)) return;
    _focus(strip_ptr, 0 < scroll_ptr->swiped ? WZ_RIGHT : WZ_LEFT);
    scroll_ptr->swiped = 0;
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_swipe(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    double by)
{
    strip_t *strip_ptr = scroll_ptr->swipe_strip_ptr;
    if (NULL != workspace_ptr && _joined(scroll_ptr, workspace_ptr)) {
        _swipe_joined(scroll_ptr, workspace_ptr, wlr_output_ptr, by);
        return;
    }
    if (NULL == strip_ptr) {
        if (!scroll_ptr->active || NULL == workspace_ptr) return;
        strip_ptr = _strip(
            scroll_ptr, workspace_ptr, wlr_output_ptr, false);
        if (NULL == strip_ptr || 0 == strip_ptr->s.ncol) return;
        scroll_ptr->swipe_strip_ptr = strip_ptr;
        // Takes over where an animation has the windows.
        scroll_window_t *w =
            (scroll_window_t*)(intptr_t)wz_scroll_active_id(&strip_ptr->s);
        if (NULL != strip_ptr->clock_output_ptr) {
            strip_ptr->view += w->rect.x - w->x;
        }
    }
    struct wlr_output *o = _strip_output(strip_ptr);
    if (NULL == o) return;
    wz_view_ctx ctx = _strip_ctx(strip_ptr, o);
    int col;
    double first = wz_view_snap(&strip_ptr->s, &ctx, -1e9, &col);
    double last = wz_view_snap(&strip_ptr->s, &ctx, 1e9, &col);
    double view = BS_MAX(
        BS_MIN(first, strip_ptr->view),
        BS_MIN(strip_ptr->view + by, BS_MAX(last, strip_ptr->view)));
    strip_ptr->keep_view = true;
    if (NULL == strip_ptr->clock_output_ptr) {
        _strip_start(strip_ptr, o);
    } else if (view != strip_ptr->view) {
        wlr_output_schedule_frame(o);
    }
    strip_ptr->view = view;
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_swipe_end(wlmaker_scroll_t *scroll_ptr, double speed)
{
    strip_t *strip_ptr = scroll_ptr->swipe_strip_ptr;
    scroll_ptr->swipe_strip_ptr = NULL;
    scroll_ptr->swiped = 0;
    struct wlr_output *o = NULL != strip_ptr ? _strip_output(strip_ptr) : NULL;
    if (NULL == o || 0 == strip_ptr->s.ncol) return;

    wz_scroll *s = &strip_ptr->s;
    wz_view_ctx ctx = _strip_ctx(strip_ptr, o);
    int col;
    double view = wz_view_snap(
        s, &ctx, strip_ptr->view + SWIPE_INERTIA * speed, &col);
    if (col != s->active) {
        wz_scroll_activate(s, s->col[col].id[s->col[col].active]);
        _strip_activate(strip_ptr);
    }
    strip_ptr->view = view;
    strip_ptr->keep_view = true;
    strip_ptr->release_speed = fabs(speed);
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_set_overview(wlmaker_scroll_t *scroll_ptr, bool overview)
{
    scroll_ptr->overview = overview;
    for (bs_dllist_node_t *n = scroll_ptr->strips.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        strip_t *strip_ptr = BS_CONTAINER_OF(n, strip_t, dlnode);
        struct wlr_output *o = _strip_output(strip_ptr);
        if (NULL == o) continue;
        struct wlr_box area = wlmtk_desktop_get_usable_area(
            scroll_ptr->server_ptr->desktop_ptr, o);
        double done = _strip_progress(strip_ptr);
        _strip_show(strip_ptr, &area, done, 1.0 <= done);
    }
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmaker_scroll_get_place(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr,
    struct wlr_box *box_ptr,
    bool *covered_ptr,
    struct wlr_output **wlr_output_ptr_ptr)
{
    const scroll_window_t *w = _window(scroll_ptr, window_ptr, false);
    if (NULL == w || NULL == w->strip_ptr || !w->placed) return false;
    *box_ptr = (struct wlr_box){ w->x, w->y, w->rect.w, w->rect.h };
    *covered_ptr = w->covered;
    *wlr_output_ptr_ptr = _strip_output(w->strip_ptr);
    return true;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_scroll_preview_drop(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    double x,
    double y,
    bool column,
    struct wlr_box *box_ptr)
{
    const scroll_window_t *w = _window(scroll_ptr, window_ptr, false);
    if (NULL == w || NULL == w->strip_ptr) return false;
    const strip_t *strip_ptr = _strip(
        scroll_ptr, workspace_ptr, wlr_output_ptr, true);
    if (NULL == strip_ptr) return false;
    wz_view_ctx ctx = _strip_ctx(strip_ptr, wlr_output_ptr);
    wz_rect r = _preview_drop(w, strip_ptr, &ctx, x, y, column);
    *box_ptr = (struct wlr_box){ r.x, r.y, r.w, r.h };
    return 0 < r.w;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_scroll_drop(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    double x,
    double y,
    bool column)
{
    scroll_window_t *w = _window(scroll_ptr, window_ptr, false);
    if (NULL == w || NULL == w->strip_ptr) return false;
    strip_t *strip_ptr = _strip(
        scroll_ptr, workspace_ptr, wlr_output_ptr, true);
    if (NULL == strip_ptr) return false;
    _drop_into(w, strip_ptr, wlr_output_ptr, x, y, column);
    return true;
}

/* ------------------------------------------------------------------------- */
void wlmaker_scroll_resized(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr)
{
    scroll_window_t *w = _window(scroll_ptr, window_ptr, false);
    if (!scroll_ptr->active || NULL == w || NULL == w->strip_ptr) return;
    strip_t *strip_ptr = w->strip_ptr;
    struct wlr_output *o = _strip_output(strip_ptr);
    if (NULL == o) return;
    struct wlr_box box = wlmtk_window_get_bounding_box(window_ptr);
    wz_view_ctx ctx = _strip_ctx(strip_ptr, o);
    wz_scroll_activate(&strip_ptr->s, (long)(intptr_t)w);
    if (box.width != w->rect.w) {
        wz_scroll_set_width(&strip_ptr->s, box.width);
    }
    if (box.height != w->rect.h) {
        wz_view_set_height(&strip_ptr->s, &ctx, box.height);
    }
    w->requested_width = 0;
    w->x = box.x;
    w->y = box.y;
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmaker_scroll_get_strip(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    wlmaker_scroll_strip_t *out_ptr)
{
    if (!scroll_ptr->active || NULL == workspace_ptr) return false;
    strip_t *strip_ptr = _strip(
        scroll_ptr, workspace_ptr, wlr_output_ptr, false);
    if (NULL == strip_ptr || 0 == strip_ptr->s.ncol) return false;
    *out_ptr = (wlmaker_scroll_strip_t){
        .scroll_ptr = &strip_ptr->s,
        .view = strip_ptr->view,
        .nleft = strip_ptr->nleft,
        .nright = strip_ptr->nright
    };
    return true;
}

/* ------------------------------------------------------------------------- */
wlmtk_window_t *wlmaker_scroll_window(long id)
{
    return ((scroll_window_t*)(intptr_t)id)->window_ptr;
}

/* == Operations =========================================================== */

/** @return WZ_LEFT... from a word, -1 if it is none. */
static int _direction(const char *word_ptr)
{
    if (NULL == word_ptr) return -1;
    if (0 == strcmp(word_ptr, "left")) return WZ_LEFT;
    if (0 == strcmp(word_ptr, "right")) return WZ_RIGHT;
    if (0 == strcmp(word_ptr, "up")) return WZ_UP;
    if (0 == strcmp(word_ptr, "down")) return WZ_DOWN;
    return -1;
}

/**
 * Parses a size: "50%", "800", or a change, as "+10%" and "-40".
 *
 * @param arg_ptr
 * @param current             Present size, for a change.
 * @param full                What 100% are.
 * @param size_ptr            Set on success.
 */
static bool _parse_size(
    const char *arg_ptr,
    int current,
    int full,
    int *size_ptr)
{
    if (NULL == arg_ptr) return false;
    char *end_ptr;
    long v = strtol(arg_ptr, &end_ptr, 10);
    if (end_ptr == arg_ptr || -100000 > v || 100000 < v) return false;
    if ('%' == *end_ptr) {
        if (-100 > v || 100 < v) return false;
        v = v * full / 100;
        ++end_ptr;
    }
    if ('\0' != *end_ptr) return false;
    if ('+' == *arg_ptr || '-' == *arg_ptr) v += current;
    if (16 > v) return false;
    *size_ptr = (int)v;
    return true;
}

/** Width of the active column. */
static wlmaker_scroll_result_t _width(
    strip_t *strip_ptr,
    const wz_view_ctx *ctx_ptr,
    const char *arg_ptr)
{
    wz_scroll *s = &strip_ptr->s;
    int before = s->col[s->active].width;
    if (NULL == arg_ptr) return WLMAKER_SCROLL_INVALID;
    if (0 == strcmp(arg_ptr, "+") || 0 == strcmp(arg_ptr, "next")) {
        wz_scroll_cycle_width(s, ctx_ptr->p, ctx_ptr->area.w, 1);
    } else if (0 == strcmp(arg_ptr, "-") || 0 == strcmp(arg_ptr, "prev")) {
        wz_scroll_cycle_width(s, ctx_ptr->p, ctx_ptr->area.w, -1);
    } else if (0 == strcmp(arg_ptr, "full")) {
        wz_scroll_toggle_full(s, ctx_ptr->p, ctx_ptr->area.w);
    } else if (0 == strcmp(arg_ptr, "expand")) {
        wz_view_expand(s, ctx_ptr, strip_ptr->view);
    } else {
        int width;
        int usable = ctx_ptr->area.w - 2 * ctx_ptr->p->gap_out;
        if (!_parse_size(
                arg_ptr,
                wz_view_col_w(s, ctx_ptr, s->active),
                usable,
                &width)) {
            return WLMAKER_SCROLL_INVALID;
        }
        if ('%' == arg_ptr[strlen(arg_ptr) - 1] &&
            '+' != *arg_ptr && '-' != *arg_ptr) {
            // With the gaps, so that columns adding up to 100% fit exactly.
            wz_scroll_params p = *ctx_ptr->p;
            p.width_pct = atoi(arg_ptr);
            width = wz_scroll_default_width(&p, ctx_ptr->area.w);
        }
        wz_scroll_set_width(s, width);
    }
    return before != s->col[s->active].width ?
        WLMAKER_SCROLL_OK : WLMAKER_SCROLL_UNCHANGED;
}

/** Height of the active window in its column. */
static wlmaker_scroll_result_t _height(
    strip_t *strip_ptr,
    const wz_view_ctx *ctx_ptr,
    const char *arg_ptr)
{
    wz_scroll *s = &strip_ptr->s;
    wz_scroll_col *col_ptr = &s->col[s->active];
    if (NULL == arg_ptr) return WLMAKER_SCROLL_INVALID;
    if (0 == strcmp(arg_ptr, "equal")) {
        wz_scroll_equal_heights(s);
        return WLMAKER_SCROLL_OK;
    }
    if (0 == strcmp(arg_ptr, "auto")) {
        col_ptr->weight[col_ptr->active] = 1.0;
        return WLMAKER_SCROLL_OK;
    }
    if (0 == strcmp(arg_ptr, "+")) arg_ptr = "+10%";
    if (0 == strcmp(arg_ptr, "-")) arg_ptr = "-10%";
    scroll_window_t *w = (scroll_window_t*)(intptr_t)wz_scroll_active_id(s);
    int height;
    if (!_parse_size(
            arg_ptr,
            w->rect.h,
            ctx_ptr->area.h - 2 * ctx_ptr->p->gap_out,
            &height)) {
        return WLMAKER_SCROLL_INVALID;
    }
    return wz_view_set_height(s, ctx_ptr, height) ?
        WLMAKER_SCROLL_OK : WLMAKER_SCROLL_UNCHANGED;
}

/** Scrolls the view, without moving the focus. */
static wlmaker_scroll_result_t _scroll_view(
    strip_t *strip_ptr,
    const wz_view_ctx *ctx_ptr,
    const char *arg_ptr)
{
    wz_scroll *s = &strip_ptr->s;
    double view = strip_ptr->view;
    int dir = _direction(arg_ptr);
    if (WZ_LEFT == dir) {
        // The column beyond the left edge, entirely in view.
        for (int c = s->ncol - 1; 0 <= c; --c) {
            view = wz_view_col_x(s, ctx_ptr, c);
            if (view < strip_ptr->view - 0.5) break;
        }
    } else if (WZ_RIGHT == dir) {
        for (int c = 0; c < s->ncol; ++c) {
            view = wz_view_col_x(s, ctx_ptr, c);
            if (view > strip_ptr->view + 0.5) break;
        }
    } else if (NULL != arg_ptr && 0 != atoi(arg_ptr)) {
        view += atoi(arg_ptr);
    } else {
        return WLMAKER_SCROLL_INVALID;
    }
    view = wz_view_clamp(s, ctx_ptr, view);
    if (view == strip_ptr->view) return WLMAKER_SCROLL_UNCHANGED;
    strip_ptr->view = view;
    strip_ptr->keep_view = true;
    return WLMAKER_SCROLL_OK;
}

/**
 * Has the active column change places with the nearest one on the next output.
 *
 * @return false if there is no such output, or out of memory.
 */
static bool _move_beside(strip_t *strip_ptr, int dir)
{
    strip_t *to_ptr = WZ_LEFT == dir || WZ_RIGHT == dir ?
        _strip_beside(strip_ptr, dir) : NULL;
    if (NULL == to_ptr) return false;
    bool right = WZ_RIGHT == dir;
    if (0 < to_ptr->s.ncol &&
        !_send_column(
            to_ptr, right ? 0 : to_ptr->s.ncol - 1,
            strip_ptr, right ? strip_ptr->s.ncol : 0, false)) return false;
    to_ptr->keep_view = false;
    return _send_column(
        strip_ptr, strip_ptr->s.active,
        to_ptr, right ? 0 : to_ptr->s.ncol, true);
}

/* ------------------------------------------------------------------------- */
wlmaker_scroll_result_t wlmaker_scroll_command(
    wlmaker_scroll_t *scroll_ptr,
    const char *op_ptr,
    const char *arg_ptr)
{
    strip_t *strip_ptr = _strip_of_active_window(scroll_ptr);
    struct wlr_output *o = NULL != strip_ptr ? _strip_output(strip_ptr) : NULL;
    if (NULL == o) return WLMAKER_SCROLL_NO_STRIP;
    wz_view_ctx ctx = _strip_ctx(strip_ptr, o);
    wz_scroll *s = &strip_ptr->s;
    int width = wz_scroll_default_width(ctx.p, ctx.area.w);
    int dir = _direction(arg_ptr);
    bool first = NULL != arg_ptr && 0 == strcmp(arg_ptr, "first");
    bool last = NULL != arg_ptr && 0 == strcmp(arg_ptr, "last");
    long before = wz_scroll_active_id(s);
    bool changed = false;
    bool joined = _joined(scroll_ptr, strip_ptr->workspace_ptr);

    if (joined && (0 == strcmp(op_ptr, "view") ||
                   0 == strcmp(op_ptr, "center"))) {
        // The view follows from the focus: The outputs hold whole columns.
        if (WZ_LEFT != dir && WZ_RIGHT != dir) {
            return WLMAKER_SCROLL_UNCHANGED;
        }
        op_ptr = "focus";
    }
    if (0 == strcmp(op_ptr, "view")) {
        wlmaker_scroll_result_t rv = _scroll_view(strip_ptr, &ctx, arg_ptr);
        if (WLMAKER_SCROLL_OK == rv) wlmaker_scroll_mark(scroll_ptr);
        return rv;
    } else if (0 == strcmp(op_ptr, "center")) {
        strip_ptr->view = wz_view_centered(s, &ctx);
        strip_ptr->keep_view = true;
        wlmaker_scroll_mark(scroll_ptr);
        return WLMAKER_SCROLL_OK;
    } else if (0 == strcmp(op_ptr, "width") ||
               0 == strcmp(op_ptr, "height")) {
        wlmaker_scroll_result_t rv = 'w' == *op_ptr ?
            _width(strip_ptr, &ctx, arg_ptr) :
            _height(strip_ptr, &ctx, arg_ptr);
        if (WLMAKER_SCROLL_OK != rv) return rv;
        changed = true;
    } else if (0 == strcmp(op_ptr, "focus")) {
        if (0 <= dir) {
            if (!_focus(strip_ptr, dir)) return WLMAKER_SCROLL_UNCHANGED;
            wlmaker_scroll_mark(scroll_ptr);
            return WLMAKER_SCROLL_OK;
        }
        if (joined) {
            strip_ptr = _strip_far(strip_ptr, last ? WZ_RIGHT : WZ_LEFT);
            s = &strip_ptr->s;
        }
        if (first) {
            wz_scroll_focus_first(s);
        } else if (last) {
            wz_scroll_focus_last(s);
        } else if (NULL != arg_ptr && 0 < atoi(arg_ptr)) {
            int col = atoi(arg_ptr) - 1;
            while (joined && col >= s->ncol) {
                col -= s->ncol;
                strip_ptr = _strip_beside(strip_ptr, WZ_RIGHT);
                if (NULL == strip_ptr) return WLMAKER_SCROLL_INVALID;
                s = &strip_ptr->s;
            }
            if (col >= s->ncol) return WLMAKER_SCROLL_INVALID;
            wz_scroll_activate(s, s->col[col].id[s->col[col].active]);
        } else {
            return WLMAKER_SCROLL_INVALID;
        }
        changed = before != wz_scroll_active_id(s);
    } else if (0 == strcmp(op_ptr, "move")) {
        if (0 > dir) return WLMAKER_SCROLL_INVALID;
        changed = wz_scroll_move(s, dir, width) ||
            (joined && _move_beside(strip_ptr, dir));
    } else if (0 == strcmp(op_ptr, "move-column")) {
        int to = first ? 0 : last ? s->ncol - 1 :
            WZ_LEFT == dir ? s->active - 1 :
            WZ_RIGHT == dir ? s->active + 1 :
            NULL != arg_ptr ? atoi(arg_ptr) - 1 : -1;
        if (0 > to && 0 > dir) return WLMAKER_SCROLL_INVALID;
        strip_t *far_ptr = joined && (first || last) ?
            _strip_far(strip_ptr, first ? WZ_LEFT : WZ_RIGHT) : strip_ptr;
        if (far_ptr != strip_ptr) {
            changed = _send_column(
                strip_ptr, s->active, far_ptr,
                first ? 0 : far_ptr->s.ncol, true);
            far_ptr->keep_view = false;
        } else {
            changed = wz_scroll_move_column(s, to) ||
                (joined && 0 <= dir && _move_beside(strip_ptr, dir));
        }
    } else if (0 == strcmp(op_ptr, "consume")) {
        if (WZ_LEFT != dir && WZ_RIGHT != dir) return WLMAKER_SCROLL_INVALID;
        changed = wz_scroll_consume(s, dir);
    } else if (0 == strcmp(op_ptr, "join")) {
        // Into the column on that side, or out of its own towards it.
        if (WZ_LEFT != dir && WZ_RIGHT != dir) return WLMAKER_SCROLL_INVALID;
        changed = 1 < s->col[s->active].n ?
            wz_scroll_move(s, dir, width) : wz_scroll_consume(s, dir);
    } else if (0 == strcmp(op_ptr, "expel")) {
        changed = wz_scroll_expel(s, width);
    } else if (0 == strcmp(op_ptr, "tabbed")) {
        wz_scroll_col *col_ptr = &s->col[s->active];
        int tabbed = NULL == arg_ptr || 0 == strcmp(arg_ptr, "toggle") ?
            !col_ptr->tabbed : 0 == strcmp(arg_ptr, "on");
        changed = tabbed != col_ptr->tabbed;
        col_ptr->tabbed = tabbed;
    } else {
        return WLMAKER_SCROLL_INVALID;
    }
    if (!changed) return WLMAKER_SCROLL_UNCHANGED;
    strip_ptr->keep_view = false;
    // A column that went to another strip kept the focus.
    if (before != wz_scroll_active_id(s) && 0 != strncmp(op_ptr, "move", 4)) {
        _strip_activate(strip_ptr);
    }
    wlmaker_scroll_mark(scroll_ptr);
    return WLMAKER_SCROLL_OK;
}

/* == Windows ============================================================== */

/** Returns the state of the window, creating it if asked to. */
scroll_window_t *_window(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr,
    bool create)
{
    if (NULL == window_ptr) return NULL;
    struct wl_listener *listener_ptr = wl_signal_get(
        &wlmtk_window_events(window_ptr)->set_activated, _handle_activated);
    if (NULL != listener_ptr) {
        return BS_CONTAINER_OF(
            listener_ptr, scroll_window_t, activated_listener);
    }
    if (!create) return NULL;

    scroll_window_t *w = logged_calloc(1, sizeof(*w));
    if (NULL == w) return NULL;
    w->scroll_ptr = scroll_ptr;
    w->window_ptr = window_ptr;
    w->seq = ++scroll_ptr->last_seq;
    w->was_fullscreen = wlmtk_window_is_fullscreen(window_ptr);
    bs_dllist_push_back(&scroll_ptr->windows, &w->dlnode);
    wlmtk_util_connect_listener_signal(
        &wlmtk_window_events(window_ptr)->set_activated,
        &w->activated_listener, _handle_activated);
    wlmtk_util_connect_listener_signal(
        &wlmtk_window_events(window_ptr)->state_changed,
        &w->state_changed_listener, _handle_state_changed);
    wlmtk_util_connect_listener_signal(
        &wlmtk_window_events(window_ptr)->title_changed,
        &w->title_changed_listener, _handle_title_changed);
    return w;
}

/* ------------------------------------------------------------------------- */
/** Forgets the window. */
void _window_destroy(scroll_window_t *w)
{
    wlmaker_scroll_t *scroll_ptr = w->scroll_ptr;
    if (scroll_ptr->drag_window_ptr == w) scroll_ptr->drag_window_ptr = NULL;
    if (NULL != w->strip_ptr) _window_take_out(w, false);
    for (bs_dllist_node_t *n = scroll_ptr->windows.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        scroll_window_t *other_ptr = BS_CONTAINER_OF(
            n, scroll_window_t, dlnode);
        if (other_ptr->slot_mate_ptr == w) other_ptr->slot_mate_ptr = NULL;
    }
    wlmtk_util_disconnect_listener(&w->title_changed_listener);
    wlmtk_util_disconnect_listener(&w->state_changed_listener);
    wlmtk_util_disconnect_listener(&w->activated_listener);
    bs_dllist_remove(&scroll_ptr->windows, &w->dlnode);
    free(w);
}

/* ------------------------------------------------------------------------- */
/**
 * Takes the window out of its strip. It remembers the place, to go back to.
 *
 * @param w
 * @param focus_next          If it had the focus: Have the window that the
 *                            strip activates instead be the next one to get
 *                            it, rather than the one used before.
 */
void _window_take_out(scroll_window_t *w, bool focus_next)
{
    strip_t *strip_ptr = w->strip_ptr;
    wz_scroll *s = &strip_ptr->s;
    long id = (long)(intptr_t)w;
    bool was_active = wz_scroll_active_id(s) == id;

    int row, column = wz_scroll_find(s, id, &row);
    if (0 <= column) {
        const wz_scroll_col *col_ptr = &s->col[column];
        w->slot_column = column;
        w->slot_row = row;
        w->slot_width = 0 < col_ptr->restore ?
            col_ptr->restore : col_ptr->width;
        w->slot_mate_ptr = 1 >= col_ptr->n ? NULL :
            (scroll_window_t*)(intptr_t)col_ptr->id[0 < row ? row - 1 : 1];
    }
    wz_scroll_remove(s, id);
    if (0 == s->ncol) _strip_stop(strip_ptr);
    w->strip_ptr = NULL;
    w->placed = false;
    w->covered = false;
    w->requested_width = 0;
    wlmtk_window_set_tabs(w->window_ptr, NULL);
    wlmtk_element_set_clip(wlmtk_window_element(w->window_ptr), NULL);
    wlmtk_window_set_preferred_wlr_output(w->window_ptr, NULL);

    if (!was_active) {
        strip_ptr->keep_view = true;
        return;
    }
    strip_ptr->keep_view = false;
    if (strip_ptr->opened_id == id &&
        wz_scroll_activate(s, strip_ptr->opener_id)) {
        strip_ptr->view = strip_ptr->opener_view;
        strip_ptr->anchor_id = 0;
    }
    strip_ptr->opened_id = 0;

    scroll_window_t *next_ptr =
        (scroll_window_t*)(intptr_t)wz_scroll_active_id(s);
    if (!focus_next || NULL == next_ptr ||
        NULL == strip_ptr->workspace_ptr) return;
    wlmtk_window_t *focused_ptr = wlmtk_workspace_get_activated_window(
        strip_ptr->workspace_ptr);
    if (NULL == focused_ptr || w->window_ptr == focused_ptr) {
        wlmtk_workspace_raise_window(
            strip_ptr->workspace_ptr, next_ptr->window_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** The window leaves the mode, but a strip may still remember it. */
void _window_leave(scroll_window_t *w, bool restore)
{
    w->entered = false;
    w->placed = false;
    w->requested_width = 0;
    wlmtk_window_set_tabs(w->window_ptr, NULL);
    wlmtk_element_set_clip(wlmtk_window_element(w->window_ptr), NULL);
    wlmtk_window_set_preferred_wlr_output(w->window_ptr, NULL);
    w->scroll_ptr->owner.left(
        w->scroll_ptr->owner.ud_ptr, w->window_ptr, restore);
}

/* ------------------------------------------------------------------------- */
/**
 * Has the window at a position, and what is beyond the usable area clipped.
 * Out of view, the window is hidden and stays where it was: The client is not
 * told about positions that nobody sees.
 *
 * A window coming from another output is shown on all of its way.
 *
 * @param w
 * @param area_ptr            Usable area of the strip's output.
 * @param x                   Layout coordinates.
 * @param y
 * @param settled             Whether it stays there: Tells the client.
 */
void _window_show(
    scroll_window_t *w,
    const struct wlr_box *area_ptr,
    int x,
    int y,
    bool settled)
{
    static const struct wlr_box nothing = {};
    wlmtk_window_t *window_ptr = w->window_ptr;
    wlmtk_element_t *element_ptr = wlmtk_window_element(window_ptr);
    if (w == w->scroll_ptr->drag_window_ptr) return;
    w->x = x;
    w->y = y;

    if (w->scroll_ptr->overview) {
        if (w->covered) wlmtk_element_set_clip(element_ptr, &nothing);
        return;
    }
    if (wlmtk_window_is_fullscreen(window_ptr)) {
        bool active = wz_scroll_active_id(&w->strip_ptr->s) ==
            (long)(intptr_t)w;
        wlmtk_element_set_clip(element_ptr, active ? NULL : &nothing);
        return;
    }
    if (0 != wlmtk_window_get_resize_edges(window_ptr)) return;

    if (settled) w->crossing = false;
    struct wlr_box shown = { x, y, w->rect.w, w->rect.h };
    if (w->covered || (!w->crossing &&
                       !wlr_box_intersection(&shown, &shown, area_ptr))) {
        wlmtk_element_set_clip(element_ptr, &nothing);
        return;
    }
    // The bounding box may start beside the element's position.
    struct wlr_box box = wlmtk_window_get_bounding_box(window_ptr);
    int old_x, old_y;
    wlmtk_element_get_position(element_ptr, &old_x, &old_y);
    x += old_x - box.x;
    y += old_y - box.y;
    struct wlr_box clip = {
        .x = area_ptr->x - x, .y = area_ptr->y - y,
        .width = area_ptr->width, .height = area_ptr->height
    };
    wlmtk_element_set_clip(element_ptr, w->crossing ? NULL : &clip);
    if (!settled) {
        wlmtk_element_set_position(element_ptr, x, y);
        w->moved = true;
    } else if (w->moved || x != old_x || y != old_y) {
        wlmtk_workspace_set_window_position(
            wlmtk_window_get_workspace(window_ptr), window_ptr, x, y);
        w->moved = false;
    }
}

/* == Strips =============================================================== */

/** Returns the strip of the workspace and output, creating it if asked to. */
strip_t *_strip(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    bool create)
{
    bool bound = NULL != wlmtk_workspace_get_wlr_output(workspace_ptr);
    const char *name_ptr;
    int number;
    wlmtk_workspace_get_details(workspace_ptr, &name_ptr, &number);

    strip_t *found_ptr = NULL;
    for (bs_dllist_node_t *n = scroll_ptr->strips.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        strip_t *strip_ptr = BS_CONTAINER_OF(n, strip_t, dlnode);
        bool same_output = 0 == strcmp(
            strip_ptr->output_name_ptr, wlr_output_ptr->name);
        if (strip_ptr->workspace_ptr == workspace_ptr &&
            (bound || same_output)) return strip_ptr;
        // Remembered from when the mode was active before.
        if (NULL == strip_ptr->workspace_ptr && same_output &&
            strip_ptr->number == number) found_ptr = strip_ptr;
    }
    if (!create) return NULL;

    if (NULL == found_ptr) {
        found_ptr = logged_calloc(1, sizeof(*found_ptr));
        if (NULL == found_ptr) return NULL;
        found_ptr->output_name_ptr = logged_strdup(wlr_output_ptr->name);
        if (NULL == found_ptr->output_name_ptr) {
            free(found_ptr);
            return NULL;
        }
        found_ptr->scroll_ptr = scroll_ptr;
        wz_scroll_init(&found_ptr->s);
        bs_dllist_push_back(&scroll_ptr->strips, &found_ptr->dlnode);
    }
    found_ptr->workspace_ptr = workspace_ptr;
    return found_ptr;
}

/* ------------------------------------------------------------------------- */
/** Destroys the strip. There must not be any window in it. */
void _strip_destroy(strip_t *strip_ptr)
{
    wlmaker_scroll_t *scroll_ptr = strip_ptr->scroll_ptr;
    _strip_stop(strip_ptr);
    if (scroll_ptr->drag_strip_ptr == strip_ptr) {
        scroll_ptr->drag_strip_ptr = NULL;
    }
    if (scroll_ptr->swipe_strip_ptr == strip_ptr) {
        scroll_ptr->swipe_strip_ptr = NULL;
    }
    if (scroll_ptr->focused_strip_ptr == strip_ptr) {
        scroll_ptr->focused_strip_ptr = NULL;
    }
    for (bs_dllist_node_t *n = scroll_ptr->windows.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        scroll_window_t *w = BS_CONTAINER_OF(n, scroll_window_t, dlnode);
        if (w->home_strip_ptr == strip_ptr) w->home_strip_ptr = NULL;
    }
    bs_dllist_remove(&scroll_ptr->strips, &strip_ptr->dlnode);
    wz_scroll_free(&strip_ptr->s);
    free(strip_ptr->output_name_ptr);
    free(strip_ptr);
}

/* ------------------------------------------------------------------------- */
/** Returns the output of the strip, NULL if it is gone. */
struct wlr_output *_strip_output(const strip_t *strip_ptr)
{
    if (NULL == strip_ptr->workspace_ptr) return NULL;
    struct wlr_output *bound_ptr = wlmtk_workspace_get_wlr_output(
        strip_ptr->workspace_ptr);
    struct wlr_output_layout_output *lo_ptr;
    wl_list_for_each(
        lo_ptr,
        &strip_ptr->scroll_ptr->server_ptr->wlr_output_layout_ptr->outputs,
        link) {
        if (NULL != bound_ptr ?
            lo_ptr->output == bound_ptr :
            0 == strcmp(lo_ptr->output->name, strip_ptr->output_name_ptr)) {
            return lo_ptr->output;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/** Implements @ref wz_view_ctx::min_size. */
static void _min_size(
    __UNUSED__ void *ud_ptr,
    long id,
    int *width_ptr,
    int *height_ptr)
{
    scroll_window_t *w = (scroll_window_t*)(intptr_t)id;
    wlmtk_window_get_min_bounding_size(w->window_ptr, width_ptr, height_ptr);
}

/** Returns what the engine needs for the geometry of the strip. */
wz_view_ctx _strip_ctx(
    const strip_t *strip_ptr,
    struct wlr_output *wlr_output_ptr)
{
    struct wlr_box area = wlmtk_desktop_get_usable_area(
        strip_ptr->scroll_ptr->server_ptr->desktop_ptr, wlr_output_ptr);
    return (wz_view_ctx){
        .p = &strip_ptr->scroll_ptr->cfg_ptr->scroll_p,
        .area = { area.x, area.y, area.width, area.height },
        .min_size = _min_size
    };
}

/** Orders outputs: Below 0 if `a` comes before `b`. */
static int _compare_outputs(
    const struct wlr_output_layout_output *a_ptr,
    const struct wlr_output_layout_output *b_ptr)
{
    return a_ptr->x != b_ptr->x ? a_ptr->x - b_ptr->x : a_ptr->y - b_ptr->y;
}

/* ------------------------------------------------------------------------- */
/**
 * Returns the output next to the given one, from left to right (and from top
 * to bottom, if one is above the other).
 *
 * @param scroll_ptr
 * @param wlr_output_ptr      NULL: Returns the first one in the direction.
 * @param dir                 WZ_LEFT or WZ_RIGHT.
 *
 * @return NULL if there is none.
 */
static struct wlr_output *_output_beside(
    const wlmaker_scroll_t *scroll_ptr,
    struct wlr_output *wlr_output_ptr,
    int dir)
{
    struct wlr_output_layout *layout_ptr =
        scroll_ptr->server_ptr->wlr_output_layout_ptr;
    struct wlr_output_layout_output *from_ptr = NULL == wlr_output_ptr ?
        NULL : wlr_output_layout_get(layout_ptr, wlr_output_ptr);
    struct wlr_output_layout_output *best_ptr = NULL, *lo_ptr;
    int sign = WZ_LEFT == dir ? -1 : 1;
    wl_list_for_each(lo_ptr, &layout_ptr->outputs, link) {
        if (NULL != from_ptr &&
            0 >= sign * _compare_outputs(lo_ptr, from_ptr)) continue;
        if (NULL == best_ptr ||
            0 > sign * _compare_outputs(lo_ptr, best_ptr)) best_ptr = lo_ptr;
    }
    return NULL != best_ptr ? best_ptr->output : NULL;
}

/* ------------------------------------------------------------------------- */
/**
 * Whether the strips of the workspace are one: The columns go on from one
 * output to the next.
 */
bool _joined(
    const wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr)
{
    return scroll_ptr->cfg_ptr->live.joined &&
        NULL == wlmtk_workspace_get_wlr_output(workspace_ptr) &&
        1 < wl_list_length(
            &scroll_ptr->server_ptr->wlr_output_layout_ptr->outputs);
}

/* ------------------------------------------------------------------------- */
/** Returns the strip of the workspace on the next output, NULL if none. */
strip_t *_strip_beside(strip_t *strip_ptr, int dir)
{
    struct wlr_output *o = _strip_output(strip_ptr);
    if (NULL != o) o = _output_beside(strip_ptr->scroll_ptr, o, dir);
    return NULL == o ? NULL : _strip(
        strip_ptr->scroll_ptr, strip_ptr->workspace_ptr, o, true);
}

/* ------------------------------------------------------------------------- */
/** Returns the last strip with any column in the direction, maybe itself. */
strip_t *_strip_far(strip_t *strip_ptr, int dir)
{
    strip_t *far_ptr = strip_ptr;
    while (NULL != (strip_ptr = _strip_beside(strip_ptr, dir))) {
        if (0 < strip_ptr->s.ncol) far_ptr = strip_ptr;
    }
    return far_ptr;
}

/* ------------------------------------------------------------------------- */
/** Puts the window into the strip: Where it was, or beside the active one. */
void _strip_insert(strip_t *strip_ptr, scroll_window_t *w, int width)
{
    wlmaker_scroll_t *scroll_ptr = strip_ptr->scroll_ptr;
    const wz_scroll_params *p_ptr = &scroll_ptr->cfg_ptr->scroll_p;
    wz_scroll *s = &strip_ptr->s;
    long id = (long)(intptr_t)w;

    bool remembered = 0 < w->slot_width;
    if (remembered) width = w->slot_width;
    int column = NULL != w->slot_mate_ptr ?
        wz_scroll_find(s, (long)(intptr_t)w->slot_mate_ptr, NULL) : -1;
    bool maximized = wlmtk_window_is_maximized(w->window_ptr);

    long opener_id = wz_scroll_active_id(s);
    double opener_view = strip_ptr->view;
    if (0 > column || !wz_scroll_put(s, id, column, w->slot_row)) {
        wz_scroll_insert(
            s, id, width,
            remembered ? WZ_SCROLL_INSERT_COLUMN : p_ptr->insert);
        if (!wz_scroll_has(s, id)) return;
        if (remembered) wz_scroll_move_to(s, id, w->slot_column);
        if (!remembered && maximized && !scroll_ptr->entering &&
            0 < strip_ptr->area_width) {
            wz_scroll_toggle_full(s, p_ptr, strip_ptr->area_width);
        }
    }
    strip_ptr->opener_id = opener_id;
    strip_ptr->opener_view = opener_view;
    strip_ptr->opened_id = remembered ? 0 : id;
    strip_ptr->keep_view = false;
    w->strip_ptr = strip_ptr;
    w->slot_width = 0;
    w->slot_mate_ptr = NULL;
}

/* ------------------------------------------------------------------------- */
/**
 * Returns a column width of `strip_ptr` for another area, or other gaps:
 * Presets stay presets.
 */
static int _scaled_width(
    const strip_t *strip_ptr,
    const wz_scroll_params *p_ptr,
    int w,
    int area_width)
{
    if (0 >= w || 0 >= strip_ptr->area_width) return w;
    wz_scroll_params to = *p_ptr;
    wz_scroll_params from = *p_ptr;
    from.gap_in = strip_ptr->gap_in;
    from.gap_out = strip_ptr->gap_out;
    for (int i = -2; i < p_ptr->nwidths; ++i) {
        to.width_pct = -2 == i ? 100 :
            -1 == i ? p_ptr->width_pct : p_ptr->widths[i];
        from.width_pct = to.width_pct;
        int preset = wz_scroll_default_width(&from, strip_ptr->area_width);
        if (2 >= abs(w - preset)) {
            return wz_scroll_default_width(&to, area_width);
        }
    }
    return (int)((int64_t)w * area_width / strip_ptr->area_width);
}

/* ------------------------------------------------------------------------- */
/** Adapts the column widths to the area and the gaps. @return If changed. */
bool _strip_set_area(
    strip_t *strip_ptr,
    const wz_scroll_params *p_ptr,
    int area_width)
{
    if (strip_ptr->area_width == area_width &&
        strip_ptr->gap_in == p_ptr->gap_in &&
        strip_ptr->gap_out == p_ptr->gap_out) return false;
    for (int c = 0; c < strip_ptr->s.ncol; ++c) {
        wz_scroll_col *col_ptr = &strip_ptr->s.col[c];
        col_ptr->width = _scaled_width(
            strip_ptr, p_ptr, col_ptr->width, area_width);
        col_ptr->restore = _scaled_width(
            strip_ptr, p_ptr, col_ptr->restore, area_width);
    }
    strip_ptr->area_width = area_width;
    strip_ptr->gap_in = p_ptr->gap_in;
    strip_ptr->gap_out = p_ptr->gap_out;
    return true;
}

/** Computes the view for the next layout. */
static void _strip_fit(strip_t *strip_ptr, const wz_view_ctx *ctx_ptr)
{
    wz_scroll *s = &strip_ptr->s;
    if (_strip_set_area(strip_ptr, ctx_ptr->p, ctx_ptr->area.w)) {
        strip_ptr->keep_view = false;
    }

    long active_id = wz_scroll_active_id(s);
    bool joined = _joined(strip_ptr->scroll_ptr, strip_ptr->workspace_ptr);
    if (joined && strip_ptr != strip_ptr->scroll_ptr->drag_strip_ptr) {
        // See _flow: Only the outermost have columns out of view.
        bool leftmost = NULL == _output_beside(
            strip_ptr->scroll_ptr, _strip_output(strip_ptr), WZ_LEFT);
        strip_ptr->view = wz_view_clamp(s, ctx_ptr, leftmost ? 1e9 : -1e9);
    } else if (joined) {
        // Scrolled by a drag to the edge, it stays until the drop.
    } else if (strip_ptr->anchor_id == active_id) {
        // What changed on its left does not move the active column.
        strip_ptr->view += wz_view_col_x(s, ctx_ptr, s->active) -
            strip_ptr->anchor_x;
    }
    if (!joined && !strip_ptr->keep_view &&
        strip_ptr != strip_ptr->scroll_ptr->swipe_strip_ptr) {
        strip_ptr->view = wz_view_fit(
            s, ctx_ptr, strip_ptr->view,
            wz_scroll_find(s, strip_ptr->anchor_id, NULL));
    }
    strip_ptr->anchor_id = active_id;
    strip_ptr->anchor_x = wz_view_col_x(s, ctx_ptr, s->active);
    wz_view_hidden(
        s, ctx_ptr, strip_ptr->view, &strip_ptr->nleft, &strip_ptr->nright);
}

/** Has the output's frames drive the strip. */
void _strip_start(strip_t *strip_ptr, struct wlr_output *wlr_output_ptr)
{
    strip_ptr->start_msec = bs_mono_nsec() / 1e6;
    strip_ptr->frame_msec = strip_ptr->start_msec;
    if (strip_ptr->clock_output_ptr != wlr_output_ptr) {
        _strip_stop(strip_ptr);
        strip_ptr->clock_output_ptr = wlr_output_ptr;
        wlmtk_util_connect_listener_signal(
            &wlr_output_ptr->events.frame,
            &strip_ptr->frame_listener,
            _handle_frame);
        wlmtk_util_connect_listener_signal(
            &wlr_output_ptr->events.destroy,
            &strip_ptr->output_destroy_listener,
            _handle_output_destroy);
    }
    wlr_output_schedule_frame(wlr_output_ptr);
}

/* ------------------------------------------------------------------------- */
/** Stops the frames. The windows stay where they are. */
void _strip_stop(strip_t *strip_ptr)
{
    if (NULL == strip_ptr->clock_output_ptr) return;
    strip_ptr->clock_output_ptr = NULL;
    wlmtk_util_disconnect_listener(&strip_ptr->output_destroy_listener);
    wlmtk_util_disconnect_listener(&strip_ptr->frame_listener);
}

/* ------------------------------------------------------------------------- */
/** Returns how far the animation is, from 0 to 1. */
double _strip_progress(const strip_t *strip_ptr)
{
    if (NULL == strip_ptr->clock_output_ptr ||
        strip_ptr == strip_ptr->scroll_ptr->swipe_strip_ptr ||
        0 != strip_ptr->edge_speed) return 1.0;
    double elapsed = bs_mono_nsec() / 1e6 - strip_ptr->start_msec;
    return BS_MIN(1.0, elapsed / BS_MAX(1.0, strip_ptr->duration_msec));
}

/* ------------------------------------------------------------------------- */
/**
 * Shows the windows of the strip.
 *
 * @param strip_ptr
 * @param area_ptr
 * @param done                Progress of the animation, from 0 to 1.
 * @param settled             Whether they stay where they are then.
 */
void _strip_show(
    strip_t *strip_ptr,
    const struct wlr_box *area_ptr,
    double done,
    bool settled)
{
    double rest = pow(1.0 - done, 3);
    for (int c = 0; c < strip_ptr->s.ncol; ++c) {
        const wz_scroll_col *col_ptr = &strip_ptr->s.col[c];
        for (int r = 0; r < col_ptr->n; ++r) {
            scroll_window_t *w = (scroll_window_t*)(intptr_t)col_ptr->id[r];
            _window_show(
                w,
                area_ptr,
                w->rect.x + (int)lround((w->from_x - w->rect.x) * rest),
                w->rect.y + (int)lround((w->from_y - w->rect.y) * rest),
                settled);
        }
    }
}

/** Implements @ref wlmtk_tabs_t::select, for the window having the bar. */
static void _tab_select(void *ud_ptr, size_t tab)
{
    scroll_window_t *w = ud_ptr;
    strip_t *strip_ptr = w->strip_ptr;
    int col = wz_scroll_find(&strip_ptr->s, (long)(intptr_t)w, NULL);
    if (0 > col || (int)tab >= strip_ptr->s.col[col].n) return;
    wz_scroll_activate(&strip_ptr->s, strip_ptr->s.col[col].id[tab]);
    strip_ptr->keep_view = false;
    _strip_activate(strip_ptr);
    wlmaker_scroll_mark(w->scroll_ptr);
}

/** Implements @ref wlmtk_tabs_t::move: The tab shown stays the same. */
static void _tab_move(void *ud_ptr, size_t tab, size_t to)
{
    scroll_window_t *w = ud_ptr;
    wz_scroll *s = &w->strip_ptr->s;
    int col = wz_scroll_find(s, (long)(intptr_t)w, NULL);
    if (0 > col || (int)tab >= s->col[col].n ||
        (int)to >= s->col[col].n) return;
    long active_id = wz_scroll_active_id(s);
    wz_scroll_put(s, s->col[col].id[tab], col, (int)(to > tab ? to + 1 : to));
    wz_scroll_activate(s, (long)(intptr_t)w);
    wz_scroll_activate(s, active_id);
    wlmaker_scroll_mark(w->scroll_ptr);
}

/** Has the windows of the column show its tabs, if it has any. */
static void _column_set_tabs(const wz_scroll_col *col_ptr)
{
    const char *titles[WZ_SCROLL_MAX_ROWS];
    for (int r = 0; r < col_ptr->n; ++r) {
        titles[r] = wlmtk_window_get_title(
            ((scroll_window_t*)(intptr_t)col_ptr->id[r])->window_ptr);
    }
    wlmtk_tabs_t tabs = {
        .titles_ptr = titles,
        .count = (size_t)col_ptr->n,
        .select = _tab_select,
        .move = _tab_move
    };
    for (int r = 0; r < col_ptr->n; ++r) {
        scroll_window_t *w = (scroll_window_t*)(intptr_t)col_ptr->id[r];
        tabs.current = (size_t)r;
        tabs.ud_ptr = w;
        // With another decoration, the content needs another size.
        if (wlmtk_window_set_tabs(
                w->window_ptr, col_ptr->tabbed && 1 < col_ptr->n ?
                &tabs : NULL)) w->requested_width = 0;
    }
}

/** Has all windows of the strip in their place. */
void _strip_settle(strip_t *strip_ptr)
{
    _strip_stop(strip_ptr);
    struct wlr_output *o = _strip_output(strip_ptr);
    if (NULL == o) return;
    struct wlr_box area = wlmtk_desktop_get_usable_area(
        strip_ptr->scroll_ptr->server_ptr->desktop_ptr, o);
    _strip_show(strip_ptr, &area, 1.0, true);
}

/* ------------------------------------------------------------------------- */
/**
 * Lays out the strip: Asks the windows for their sizes, and has them move to
 * their places.
 *
 * @param strip_ptr
 * @param animate             Whether they move there over some time, if the
 *                            configuration has animations.
 */
void _strip_arrange(strip_t *strip_ptr, bool animate)
{
    wlmaker_scroll_t *scroll_ptr = strip_ptr->scroll_ptr;
    struct wlr_output *o = _strip_output(strip_ptr);
    int n = wz_scroll_count(&strip_ptr->s);
    if (NULL == o || 0 == n) {
        _strip_stop(strip_ptr);
        return;
    }
    if (scroll_ptr->items_size < n) {
        wz_view_item *items_ptr = realloc(
            scroll_ptr->items_ptr, 2 * (size_t)n * sizeof(*items_ptr));
        if (NULL == items_ptr) {
            bs_log(BS_ERROR, "scroll: No memory for %d windows", n);
            return;
        }
        scroll_ptr->items_ptr = items_ptr;
        scroll_ptr->items_size = 2 * n;
    }
    for (int c = 0; c < strip_ptr->s.ncol; ++c) {
        _column_set_tabs(&strip_ptr->s.col[c]);
    }
    wz_view_ctx ctx = _strip_ctx(strip_ptr, o);
    _strip_fit(strip_ptr, &ctx);
    wz_view_place(&strip_ptr->s, &ctx, strip_ptr->view,
                  scroll_ptr->items_ptr, n);

    animate = animate && 0 < scroll_ptr->cfg_ptr->live.duration_ms &&
        o->enabled && wlmtk_workspace_shown(strip_ptr->workspace_ptr);
    int shift = (int)lround(strip_ptr->view - strip_ptr->placed_view);
    strip_ptr->placed_view = strip_ptr->view;
    strip_ptr->duration_msec = scroll_ptr->cfg_ptr->live.duration_ms;
    if (0 < strip_ptr->release_speed) {
        // Has it slow down from the speed of the fingers.
        strip_ptr->duration_msec = BS_MAX(
            strip_ptr->duration_msec,
            BS_MIN(3 * strip_ptr->duration_msec,
                   3e3 * abs(shift) / strip_ptr->release_speed));
        strip_ptr->release_speed = 0;
    }
    bool bound = NULL != wlmtk_workspace_get_wlr_output(
        strip_ptr->workspace_ptr);
    bool held = 0 != strip_ptr->edge_speed ||
        strip_ptr == scroll_ptr->swipe_strip_ptr;
    bool moves = false;

    const wz_view_item *item_ptr = scroll_ptr->items_ptr;
    for (int c = 0; c < strip_ptr->s.ncol; ++c) {
        const wz_scroll_col *col_ptr = &strip_ptr->s.col[c];
        for (int r = 0; r < col_ptr->n; ++r, ++item_ptr) {
            scroll_window_t *w = (scroll_window_t*)(intptr_t)item_ptr->id;
            w->rect = item_ptr->r;
            w->covered = col_ptr->tabbed && r != col_ptr->active;
            if (!w->placed) {
                // Comes with the others, as if it had been there before.
                w->x = w->rect.x + shift;
                w->y = w->rect.y;
                w->placed = true;
            }
            if (held) {
                w->x = w->rect.x;
                w->y = w->rect.y;
            }
            w->from_x = w->x;
            w->from_y = w->y;
            moves |= w->x != w->rect.x || w->y != w->rect.y;
            if (!bound) wlmtk_window_set_preferred_wlr_output(w->window_ptr, o);
            if (wlmtk_window_is_fullscreen(w->window_ptr) ||
                w == scroll_ptr->drag_window_ptr ||
                0 != wlmtk_window_get_resize_edges(w->window_ptr)) continue;
            if (w->requested_width != w->rect.w ||
                w->requested_height != w->rect.h) {
                w->requested_width = w->rect.w;
                w->requested_height = w->rect.h;
                wlmtk_window_request_bounding_size(
                    w->window_ptr, w->rect.w, w->rect.h);
            }
        }
    }

    if (held) {
        struct wlr_box area = {
            ctx.area.x, ctx.area.y, ctx.area.w, ctx.area.h };
        _strip_show(strip_ptr, &area, 1.0, false);
        _strip_start(strip_ptr, o);
    } else if (animate && moves) {
        _strip_start(strip_ptr, o);
    } else {
        _strip_settle(strip_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** Gives the focus to the strip's active window. */
void _strip_activate(strip_t *strip_ptr)
{
    scroll_window_t *w =
        (scroll_window_t*)(intptr_t)wz_scroll_active_id(&strip_ptr->s);
    if (NULL == w) return;
    strip_ptr->opened_id = 0;
    strip_ptr->scroll_ptr->commanding = true;
    wlmtk_workspace_activate_window(strip_ptr->workspace_ptr, w->window_ptr);
    wlmtk_workspace_raise_window(strip_ptr->workspace_ptr, w->window_ptr);
    strip_ptr->scroll_ptr->commanding = false;
}

/* ------------------------------------------------------------------------- */
/**
 * Returns the strip of the active window. Without one: The strip of the
 * current workspace, on the output with the pointer.
 */
strip_t *_strip_of_active_window(wlmaker_scroll_t *scroll_ptr)
{
    wlmaker_server_t *server_ptr = scroll_ptr->server_ptr;
    wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_current_workspace(
        server_ptr->desktop_ptr);
    if (!scroll_ptr->active || NULL == ws_ptr) return NULL;
    wlmtk_window_t *window_ptr = wlmtk_workspace_get_activated_window(ws_ptr);
    strip_t *strip_ptr = NULL;
    if (NULL != window_ptr) {
        scroll_window_t *w = _window(scroll_ptr, window_ptr, false);
        strip_ptr = NULL != w ? w->strip_ptr : NULL;
    } else {
        struct wlr_output *o = wlmtk_workspace_get_wlr_output(ws_ptr);
        if (NULL == o) o = wlmaker_server_get_output_at_cursor(server_ptr);
        if (NULL != o) strip_ptr = _strip(scroll_ptr, ws_ptr, o, false);
    }
    return NULL != strip_ptr && 0 < strip_ptr->s.ncol ? strip_ptr : NULL;
}

/* == Relayout ============================================================= */

/**
 * Moves a column to another strip, with the width to match.
 *
 * @param from_ptr
 * @param col                 The column, at `from_ptr`.
 * @param to_ptr
 * @param at                  Its place there.
 * @param activate            Whether it becomes the active column there.
 *
 * @return false if out of memory.
 */
bool _send_column(
    strip_t *from_ptr,
    int col,
    strip_t *to_ptr,
    int at,
    bool activate)
{
    wz_scroll_col c = from_ptr->s.col[col];
    int active = to_ptr->s.active;
    if (!wz_scroll_send_column(&to_ptr->s, at, &from_ptr->s, col)) {
        return false;
    }
    if (!activate && 0 <= active) {
        to_ptr->s.active = active + (active >= at ? 1 : 0);
    }
    if (0 < from_ptr->area_width && 0 < to_ptr->area_width) {
        const wz_scroll_params *p_ptr =
            &to_ptr->scroll_ptr->cfg_ptr->scroll_p;
        wz_scroll_col *col_ptr = &to_ptr->s.col[at];
        col_ptr->width = _scaled_width(
            from_ptr, p_ptr, c.width, to_ptr->area_width);
        col_ptr->restore = _scaled_width(
            from_ptr, p_ptr, c.restore, to_ptr->area_width);
    }
    // Between joined strips, it goes there from where it is.
    bool crossing = to_ptr->workspace_ptr == from_ptr->workspace_ptr &&
        _joined(to_ptr->scroll_ptr, to_ptr->workspace_ptr);
    for (int r = 0; r < c.n; ++r) {
        scroll_window_t *w = (scroll_window_t*)(intptr_t)c.id[r];
        w->strip_ptr = to_ptr;
        w->placed = crossing && w->placed;
        w->crossing = w->placed;
    }
    return true;
}

/** A strip of the joined ones, for @ref _flow. */
typedef struct {
    /** The strip. */
    strip_t                   *strip_ptr;
    /** Its geometry. */
    wz_view_ctx               ctx;
} joined_t;

/** Whether the columns from `first` to `last` fit on the output. */
static bool _fit_together(const joined_t *j_ptr, int first, int last)
{
    const wz_scroll *s = &j_ptr->strip_ptr->s;
    return wz_view_col_x(s, &j_ptr->ctx, last) +
        wz_view_col_w(s, &j_ptr->ctx, last) -
        wz_view_col_x(s, &j_ptr->ctx, first) <=
        j_ptr->ctx.area.w - 2 * j_ptr->ctx.p->gap_out;
}

/** Whether all columns fit on the output. */
static bool _fits(const joined_t *j_ptr)
{
    int n = j_ptr->strip_ptr->s.ncol;
    return 1 >= n || _fit_together(j_ptr, 0, n - 1);
}

/** Whether `to_ptr` has room for the column of `from_ptr` nearest to it. */
static bool _has_room(const joined_t *to_ptr, const joined_t *from_ptr, int dir)
{
    const wz_scroll *s = &from_ptr->strip_ptr->s;
    if (0 == s->ncol) return false;
    if (0 == to_ptr->strip_ptr->s.ncol) return true;
    wz_scroll_col col = s->col[WZ_RIGHT == dir ? s->ncol - 1 : 0];
    col.width = _scaled_width(
        from_ptr->strip_ptr, to_ptr->ctx.p, col.width, to_ptr->ctx.area.w);
    const wz_scroll one = { .col = &col, .ncol = 1 };
    return wz_view_total(&to_ptr->strip_ptr->s, &to_ptr->ctx) +
        to_ptr->ctx.p->gap_in + wz_view_col_w(&one, &to_ptr->ctx, 0) <=
        to_ptr->ctx.area.w - 2 * to_ptr->ctx.p->gap_out;
}

/**
 * Passes the column at the end of a strip on to the next one.
 *
 * @param joined_ptr          The strips, from left to right.
 * @param i                   The strip it leaves.
 * @param dir                 WZ_LEFT or WZ_RIGHT.
 * @param focused_ptr         The strip with the focus. Updated if that goes
 *                            along.
 *
 * @return false if out of memory.
 */
static bool _pass(joined_t *joined_ptr, int i, int dir, int *focused_ptr)
{
    bool right = WZ_RIGHT == dir;
    int to = right ? i + 1 : i - 1;
    strip_t *from_ptr = joined_ptr[i].strip_ptr;
    strip_t *to_ptr = joined_ptr[to].strip_ptr;
    int col = right ? from_ptr->s.ncol - 1 : 0;
    bool focused = *focused_ptr == i && from_ptr->s.active == col;
    if (!_send_column(
            from_ptr, col, to_ptr, right ? 0 : to_ptr->s.ncol, focused)) {
        return false;
    }
    if (focused) {
        *focused_ptr = to;
        to_ptr->keep_view = false;
    }
    return true;
}

/**
 * Has columns move on from the strip at one end, as long as some of it are
 * out of view and another output has room.
 *
 * @param joined_ptr          The strips, from left to right.
 * @param n                   Number of these.
 * @param dir                 Where to: WZ_RIGHT from the first one, WZ_LEFT
 *                            from the last one.
 * @param focused_ptr         See @ref _pass.
 */
static void _fill(joined_t *joined_ptr, int n, int dir, int *focused_ptr)
{
    int step = WZ_RIGHT == dir ? 1 : -1;
    int end = WZ_RIGHT == dir ? 0 : n - 1;
    while (!_fits(&joined_ptr[end])) {
        int to = end + step;
        while (0 <= to && to < n && !_has_room(
                   &joined_ptr[to], &joined_ptr[to - step], dir)) to += step;
        if (0 > to || to >= n) return;
        for (; to != end; to -= step) {
            if (!_has_room(&joined_ptr[to], &joined_ptr[to - step], dir)) {
                break;
            }
            if (!_pass(joined_ptr, to - step, dir, focused_ptr)) return;
        }
    }
}

/**
 * Has the columns that do not fit beside the active one go on to the next
 * outputs.
 *
 * @param joined_ptr          The strips, from left to right.
 * @param n                   Number of these.
 * @param focused_ptr         See @ref _pass.
 */
static void _spill(joined_t *joined_ptr, int n, int *focused_ptr)
{
    for (;;) {
        int i = *focused_ptr;
        const strip_t *strip_ptr = joined_ptr[i].strip_ptr;
        int active = strip_ptr->s.active, last = strip_ptr->s.ncol - 1;
        bool outermost = 0 == i || n - 1 == i;
        // Beyond the first and the last output, columns are out of view.
        int from = 0 == i ? active : 0;
        int to = 0 != i && n - 1 == i ? active : last;
        if (from >= to || (outermost && strip_ptr->keep_view) ||
            _fit_together(&joined_ptr[i], from, to)) break;
        int dir = 0 == i ? WZ_RIGHT : WZ_LEFT;
        if (!outermost &&
            (active < last || _has_room(
                &joined_ptr[i + 1], &joined_ptr[i], WZ_RIGHT))) {
            dir = WZ_RIGHT;
        }
        if (!_pass(joined_ptr, i, dir, focused_ptr)) return;
    }
    for (int i = *focused_ptr - 1; 0 < i; --i) {
        while (!_fits(&joined_ptr[i])) {
            if (!_pass(joined_ptr, i, WZ_LEFT, focused_ptr)) return;
        }
    }
    for (int i = *focused_ptr + 1; i < n - 1; ++i) {
        while (!_fits(&joined_ptr[i])) {
            if (!_pass(joined_ptr, i, WZ_RIGHT, focused_ptr)) return;
        }
    }
}

/**
 * For joined strips: Distributes the columns over the outputs, in their order
 * from left to right. Every column is on one output, and all of it is in view
 * there. Only if the outputs are full, columns are out of view: On the left
 * of the first one, or on the right of the last one.
 */
static void _flow(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
    wlmaker_scroll_t *scroll_ptr = ud_ptr;
    if (!_joined(scroll_ptr, workspace_ptr)) return;

    joined_t joined[OUTPUTS_MAX];
    int n = 0, focused = -1;
    const scroll_window_t *w = _window(
        scroll_ptr, wlmtk_workspace_get_activated_window(workspace_ptr),
        false);
    const strip_t *focused_strip_ptr = NULL != w && NULL != w->strip_ptr ?
        w->strip_ptr : scroll_ptr->focused_strip_ptr;
    for (struct wlr_output *o = _output_beside(scroll_ptr, NULL, WZ_RIGHT);
         NULL != o && n < OUTPUTS_MAX;
         o = _output_beside(scroll_ptr, o, WZ_RIGHT)) {
        strip_t *strip_ptr = _strip(scroll_ptr, workspace_ptr, o, true);
        if (NULL == strip_ptr) return;
        joined[n].strip_ptr = strip_ptr;
        joined[n].ctx = _strip_ctx(strip_ptr, o);
        _strip_set_area(strip_ptr, joined[n].ctx.p, joined[n].ctx.area.w);
        if (0 < strip_ptr->s.ncol &&
            (0 > focused || strip_ptr == focused_strip_ptr)) focused = n;
        ++n;
    }
    if (2 > n || 0 > focused) return;
    if (NULL != w && w->strip_ptr == joined[focused].strip_ptr) {
        wz_scroll_activate(&w->strip_ptr->s, (long)(intptr_t)w);
    }

    _spill(joined, n, &focused);
    _fill(joined, n, WZ_RIGHT, &focused);
    _fill(joined, n, WZ_LEFT, &focused);

    // The focus comes back to columns in view.
    wz_scroll *s = &joined[0].strip_ptr->s;
    while (0 != focused && s->active + 1 < s->ncol &&
           !_fit_together(&joined[0], s->active, s->ncol - 1)) ++s->active;
    s = &joined[n - 1].strip_ptr->s;
    while (n - 1 != focused && 0 < s->active &&
           !_fit_together(&joined[n - 1], 0, s->active)) --s->active;
}

/**
 * For workspaces spanning all outputs: The columns of an output that is gone
 * move to another one, and back once it returns.
 */
static void _follow_outputs(wlmaker_scroll_t *scroll_ptr)
{
    struct wl_list *outputs_ptr =
        &scroll_ptr->server_ptr->wlr_output_layout_ptr->outputs;
    if (wl_list_empty(outputs_ptr)) return;
    struct wlr_output *fallback_ptr = BS_CONTAINER_OF(
        outputs_ptr->next, struct wlr_output_layout_output, link)->output;

    for (bs_dllist_node_t *n = scroll_ptr->strips.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        strip_t *strip_ptr = BS_CONTAINER_OF(n, strip_t, dlnode);
        if (NULL == strip_ptr->workspace_ptr ||
            NULL != wlmtk_workspace_get_wlr_output(
                strip_ptr->workspace_ptr)) continue;

        if (NULL == _strip_output(strip_ptr)) {
            strip_t *to_ptr = _strip(
                scroll_ptr, strip_ptr->workspace_ptr, fallback_ptr, true);
            while (NULL != to_ptr && 0 < strip_ptr->s.ncol) {
                for (int r = 0; r < strip_ptr->s.col[0].n; ++r) {
                    scroll_window_t *w = (scroll_window_t*)(intptr_t)
                        strip_ptr->s.col[0].id[r];
                    if (NULL == w->home_strip_ptr) {
                        w->home_strip_ptr = strip_ptr;
                    }
                }
                if (!_send_column(
                        strip_ptr, 0, to_ptr, to_ptr->s.ncol, false)) break;
            }
            continue;
        }
        for (bs_dllist_node_t *m = scroll_ptr->strips.head_ptr;
             NULL != m;
             m = m->next_ptr) {
            strip_t *from_ptr = BS_CONTAINER_OF(m, strip_t, dlnode);
            if (from_ptr == strip_ptr ||
                from_ptr->workspace_ptr != strip_ptr->workspace_ptr) continue;
            for (int c = 0; c < from_ptr->s.ncol;) {
                scroll_window_t *w = (scroll_window_t*)(intptr_t)
                    from_ptr->s.col[c].id[0];
                if (w->home_strip_ptr != strip_ptr) {
                    ++c;
                    continue;
                }
                for (int r = 0; r < from_ptr->s.col[c].n; ++r) {
                    ((scroll_window_t*)(intptr_t)
                     from_ptr->s.col[c].id[r])->home_strip_ptr = NULL;
                }
                if (!_send_column(
                        from_ptr, c, strip_ptr, strip_ptr->s.ncol, false)) {
                    break;
                }
            }
        }
    }
}

/** Joining windows: By strip, then as on screen or as they were mapped. */
static int _by_strip(const void *a_ptr, const void *b_ptr)
{
    const scroll_window_t *a = *(scroll_window_t *const *)a_ptr;
    const scroll_window_t *b = *(scroll_window_t *const *)b_ptr;
    if (a->joining_strip_ptr != b->joining_strip_ptr) {
        return a->joining_strip_ptr < b->joining_strip_ptr ? -1 : 1;
    }
    if (a->scroll_ptr->entering && 0 == a->joining_strip_ptr->s.ncol) {
        struct wlr_box box_a = wlmtk_window_get_bounding_box(a->window_ptr);
        struct wlr_box box_b = wlmtk_window_get_bounding_box(b->window_ptr);
        int ca = box_a.x + box_a.width / 2, cb = box_b.x + box_b.width / 2;
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    return a->seq < b->seq ? -1 : a->seq > b->seq;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_scroll_send(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    bool column)
{
    strip_t *from_ptr = _strip_of_active_window(scroll_ptr);
    if (NULL == from_ptr) return false;
    strip_t *to_ptr = _strip(scroll_ptr, workspace_ptr, wlr_output_ptr, true);
    if (NULL == to_ptr || from_ptr == to_ptr) return false;
    const wz_scroll_params *p_ptr = &scroll_ptr->cfg_ptr->scroll_p;
    struct wlr_box area = wlmtk_desktop_get_usable_area(
        scroll_ptr->server_ptr->desktop_ptr, wlr_output_ptr);
    if (0 == to_ptr->area_width) _strip_set_area(to_ptr, p_ptr, area.width);

    wz_scroll *s = &from_ptr->s;
    if (!column && 1 < s->col[s->active].n) {
        int width = s->col[s->active].width;
        if (!wz_scroll_expel(s, width)) return false;
    }
    wz_scroll_col c = s->col[s->active];
    int at = to_ptr->s.active + 1;
    if (!_send_column(from_ptr, s->active, to_ptr, at, true)) return false;
    from_ptr->opened_id = 0;
    from_ptr->keep_view = false;
    to_ptr->opened_id = 0;
    to_ptr->keep_view = false;

    if (from_ptr->workspace_ptr != workspace_ptr) {
        _raise_next(from_ptr);
        scroll_ptr->transferring = true;
        for (int i = 1; i <= c.n; ++i) {
            // The active one comes last, and so to the top.
            scroll_window_t *w =
                (scroll_window_t*)(intptr_t)c.id[(c.active + i) % c.n];
            wlmtk_workspace_transfer_window(w->window_ptr, workspace_ptr);
        }
        scroll_ptr->transferring = false;
    }
    wlmaker_scroll_mark(scroll_ptr);
    return true;
}

/**
 * Returns the one of the joined strips that a window opens in: Back beside its
 * mate, or beside the window that had the focus.
 *
 * @param w
 * @param strip_ptr           The strip of the output it is on. Without any
 *                            column, it opens there.
 */
static strip_t *_strip_for_joining(const scroll_window_t *w, strip_t *strip_ptr)
{
    strip_t *beside_ptr = 0 < w->slot_width ?
        (NULL != w->slot_mate_ptr ? w->slot_mate_ptr->strip_ptr : NULL) :
        w->scroll_ptr->focused_strip_ptr;
    return 0 < strip_ptr->s.ncol && NULL != beside_ptr &&
        0 < beside_ptr->s.ncol &&
        beside_ptr->workspace_ptr == strip_ptr->workspace_ptr ?
        beside_ptr : strip_ptr;
}

/**
 * Looks through the windows of a workspace: Who does not belong into a strip
 * leaves it, who does gets @ref scroll_window_t::joining_strip_ptr set.
 */
static void _examine_workspace(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
    wlmaker_scroll_t *scroll_ptr = ud_ptr;
    for (bs_dllist_node_t *n =
             wlmtk_workspace_get_windows_dllist(workspace_ptr)->head_ptr;
         NULL != n;
         n = n->next_ptr) {
        wlmtk_window_t *window_ptr = wlmtk_window_from_dlnode(n);
        scroll_window_t *w = _window(scroll_ptr, window_ptr, true);
        if (NULL == w) continue;
        w->joining_strip_ptr = NULL;

        bool minimized = wlmtk_window_is_minimized(window_ptr);
        bool stays = NULL != w->strip_ptr &&
            wlmtk_window_is_fullscreen(window_ptr);
        if (!stays && !minimized &&
            !scroll_ptr->owner.accepts(scroll_ptr->owner.ud_ptr, window_ptr)) {
            if (NULL != w->strip_ptr) _window_take_out(w, false);
            w->slot_mate_ptr = NULL;
            if (w->entered) _window_leave(w, true);
            continue;
        }
        if (minimized) {
            if (NULL != w->strip_ptr) _window_take_out(w, false);
            continue;
        }
        struct wlr_output *o = NULL != w->strip_ptr ?
            _strip_output(w->strip_ptr) : NULL;
        if (NULL == o) o = wlmtk_window_get_wlr_output(window_ptr);
        if (NULL == o) continue;
        strip_t *strip_ptr = _strip(scroll_ptr, workspace_ptr, o, true);
        if (NULL == strip_ptr || strip_ptr == w->strip_ptr) {
            if (NULL != w->strip_ptr && !w->entered) {
                w->entered = true;
                scroll_ptr->owner.entered(
                    scroll_ptr->owner.ud_ptr, window_ptr);
            }
            continue;
        }
        if (NULL != w->strip_ptr) {
            _window_take_out(w, false);
            w->slot_mate_ptr = NULL;
        } else if (!scroll_ptr->entering &&
                   _joined(scroll_ptr, workspace_ptr)) {
            strip_ptr = _strip_for_joining(w, strip_ptr);
        }
        w->joining_strip_ptr = strip_ptr;
    }
}

/** Inserts the windows that join a strip. */
static void _join(wlmaker_scroll_t *scroll_ptr)
{
    size_t n = 0;
    for (bs_dllist_node_t *d = scroll_ptr->windows.head_ptr;
         NULL != d;
         d = d->next_ptr) {
        scroll_window_t *w = BS_CONTAINER_OF(d, scroll_window_t, dlnode);
        if (NULL != w->joining_strip_ptr) ++n;
    }
    if (0 == n) return;
    scroll_window_t **joining_ptr = logged_calloc(n, sizeof(*joining_ptr));
    if (NULL == joining_ptr) return;
    n = 0;
    for (bs_dllist_node_t *d = scroll_ptr->windows.head_ptr;
         NULL != d;
         d = d->next_ptr) {
        scroll_window_t *w = BS_CONTAINER_OF(d, scroll_window_t, dlnode);
        if (NULL != w->joining_strip_ptr) joining_ptr[n++] = w;
    }
    qsort(joining_ptr, n, sizeof(*joining_ptr), _by_strip);

    for (size_t i = 0; i < n;) {
        strip_t *strip_ptr = joining_ptr[i]->joining_strip_ptr;
        struct wlr_output *o = _strip_output(strip_ptr);
        size_t end = i;
        while (end < n && joining_ptr[end]->joining_strip_ptr == strip_ptr) {
            ++end;
        }
        // Entering the mode, the columns are as wide as the windows were.
        bool keep_width = scroll_ptr->entering && 0 == strip_ptr->s.ncol &&
            1 < end - i;
        for (; i < end; ++i) {
            scroll_window_t *w = joining_ptr[i];
            w->joining_strip_ptr = NULL;
            // A full strip takes no more: The window floats.
            if (NULL == o || WZ_SCROLL_MAX_COLS <= strip_ptr->s.ncol) continue;
            const wz_scroll_params *p_ptr = &scroll_ptr->cfg_ptr->scroll_p;
            struct wlr_box area = wlmtk_desktop_get_usable_area(
                scroll_ptr->server_ptr->desktop_ptr, o);
            struct wlr_box box = wlmtk_window_get_bounding_box(w->window_ptr);
            int width = wz_scroll_default_width(p_ptr, area.width);
            if (keep_width && box.width < area.width - 2 * p_ptr->gap_out) {
                width = box.width;
            }
            if (0 == strip_ptr->area_width) {
                _strip_set_area(strip_ptr, p_ptr, area.width);
            }
            if (!w->entered) {
                w->entered = true;
                scroll_ptr->owner.entered(
                    scroll_ptr->owner.ud_ptr, w->window_ptr);
            }
            _strip_insert(strip_ptr, w, width);
            if (scroll_ptr->entering) {
                // It moves to its place from where it was.
                w->x = box.x;
                w->y = box.y;
                w->placed = true;
            }
        }
    }
    free(joining_ptr);
}

/** Whether a window of the stack is in a strip, or floats. */
static bool _stacked_in_strip(
    wlmaker_scroll_t *scroll_ptr,
    bs_dllist_node_t *dlnode_ptr,
    bool *floating_ptr)
{
    wlmtk_window_t *window_ptr = wlmtk_window_from_element(
        wlmtk_element_from_dlnode(dlnode_ptr));
    scroll_window_t *w = _window(scroll_ptr, window_ptr, false);
    bool in_strip = NULL != w && NULL != w->strip_ptr;
    *floating_ptr = !in_strip && !wlmtk_window_is_fullscreen(window_ptr);
    return in_strip;
}

/** Keeps the floating windows of the workspace above the strips. */
static void _raise_floating(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    wlmaker_scroll_t *scroll_ptr = ud_ptr;
    wlmtk_container_t *container_ptr = BS_CONTAINER_OF(
        wlmtk_workspace_window_element(
            wlmtk_workspace_from_dlnode(dlnode_ptr)),
        wlmtk_container_t,
        super_element);

    bool strip_above = false, floating = false;
    for (bs_dllist_node_t *n = container_ptr->elements.head_ptr;
         NULL != n && !(strip_above && floating);
         n = n->next_ptr) {
        strip_above |= _stacked_in_strip(scroll_ptr, n, &floating);
    }
    if (!strip_above || !floating) return;

    // From the bottom: They keep their order.
    bs_dllist_node_t *top_ptr = container_ptr->elements.head_ptr;
    bs_dllist_node_t *n = container_ptr->elements.tail_ptr;
    for (bool done = false; !done && NULL != n;) {
        bs_dllist_node_t *above_ptr = n->prev_ptr;
        done = n == top_ptr;
        _stacked_in_strip(scroll_ptr, n, &floating);
        if (floating) {
            wlmtk_container_raise_element_to_top(
                container_ptr, wlmtk_element_from_dlnode(n));
        }
        n = above_ptr;
    }
}

/** Destroys the strips without windows, unless windows will come back. */
static void _drop_empty_strips(wlmaker_scroll_t *scroll_ptr)
{
    for (bs_dllist_node_t *n = scroll_ptr->strips.head_ptr; NULL != n;) {
        strip_t *strip_ptr = BS_CONTAINER_OF(n, strip_t, dlnode);
        n = n->next_ptr;
        if (0 < strip_ptr->s.ncol ||
            strip_ptr == scroll_ptr->drag_strip_ptr) continue;
        bool home = false;
        for (bs_dllist_node_t *m = scroll_ptr->windows.head_ptr;
             NULL != m && !home;
             m = m->next_ptr) {
            home = strip_ptr == BS_CONTAINER_OF(
                m, scroll_window_t, dlnode)->home_strip_ptr;
        }
        if (!home) _strip_destroy(strip_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** Has windows and strips match each other. See @ref wlmaker_scroll_mark. */
void _relayout(void *ud_ptr)
{
    wlmaker_scroll_t *scroll_ptr = ud_ptr;
    wlmtk_desktop_t *desktop_ptr = scroll_ptr->server_ptr->desktop_ptr;
    scroll_ptr->idle_source_ptr = NULL;
    if (!scroll_ptr->active) return;

    scroll_ptr->owner.prepare(scroll_ptr->owner.ud_ptr);
    _drop_empty_strips(scroll_ptr);
    _follow_outputs(scroll_ptr);
    wlmtk_desktop_for_each_workspace(
        desktop_ptr, _examine_workspace, scroll_ptr);
    _join(scroll_ptr);
    wlmtk_desktop_for_each_workspace(desktop_ptr, _flow, scroll_ptr);
    _drop_empty_strips(scroll_ptr);

    const wlmtk_workspace_t *current_ptr = wlmtk_desktop_get_current_workspace(
        desktop_ptr);
    for (bs_dllist_node_t *n = scroll_ptr->strips.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        strip_t *strip_ptr = BS_CONTAINER_OF(n, strip_t, dlnode);
        if (NULL == strip_ptr->workspace_ptr) continue;
        scroll_window_t *w = _window(
            scroll_ptr,
            wlmtk_workspace_get_activated_window(strip_ptr->workspace_ptr),
            false);
        if (NULL != w && strip_ptr == w->strip_ptr) {
            wz_scroll_activate(&strip_ptr->s, (long)(intptr_t)w);
            if (current_ptr == strip_ptr->workspace_ptr) {
                scroll_ptr->focused_strip_ptr = strip_ptr;
            }
        }
        _strip_arrange(strip_ptr, true);
    }
    wlmtk_desktop_for_each_workspace(
        desktop_ptr, _raise_floating, scroll_ptr);
    scroll_ptr->entering = false;
    scroll_ptr->owner.arranged(scroll_ptr->owner.ud_ptr);
}

/* == Handlers ============================================================= */

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_desktop_events_t::window_mapped. */
void _handle_window_mapped(struct wl_listener *listener_ptr, void *data_ptr)
{
    wlmaker_scroll_t *scroll_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_scroll_t, window_mapped_listener);
    _window(scroll_ptr, data_ptr, true);
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_desktop_events_t::window_unmapped. */
void _handle_window_unmapped(struct wl_listener *listener_ptr, void *data_ptr)
{
    wlmaker_scroll_t *scroll_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_scroll_t, window_unmapped_listener);
    scroll_window_t *w = _window(scroll_ptr, data_ptr, false);
    if (NULL != w) _window_destroy(w);
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_window_events_t::set_activated: The view follows. */
void _handle_activated(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    scroll_window_t *w = BS_CONTAINER_OF(
        listener_ptr, scroll_window_t, activated_listener);
    wlmaker_scroll_t *scroll_ptr = w->scroll_ptr;
    strip_t *strip_ptr = w->strip_ptr;
    if (!scroll_ptr->active || NULL == strip_ptr ||
        !wlmtk_window_is_activated(w->window_ptr)) return;

    long id = (long)(intptr_t)w;
    if (strip_ptr->opened_id != id) strip_ptr->opened_id = 0;
    wz_scroll_activate(&strip_ptr->s, id);
    // Below the pointer, the view stays: It would bring the next column
    // below the pointer, up to the end of the strip.
    bool visible;
    strip_ptr->keep_view = !scroll_ptr->commanding &&
        wlmtk_desktop_get_focus_follows_pointer(
            scroll_ptr->server_ptr->desktop_ptr) &&
        wlmaker_scroll_has(scroll_ptr, w->window_ptr, NULL, &visible) &&
        visible;
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_window_events_t::state_changed. */
void _handle_state_changed(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    scroll_window_t *w = BS_CONTAINER_OF(
        listener_ptr, scroll_window_t, state_changed_listener);
    wlmaker_scroll_t *scroll_ptr = w->scroll_ptr;
    bool fullscreen = wlmtk_window_is_fullscreen(w->window_ptr);
    bool maximized = wlmtk_window_is_maximized(w->window_ptr);
    bool maximizes = maximized && !w->was_maximized;
    if (fullscreen != w->was_fullscreen || maximized != w->was_maximized) {
        // The window's own size was requested: Ours is due again.
        w->requested_width = 0;
    }
    w->was_fullscreen = fullscreen;
    w->was_maximized = maximized;
    if (!scroll_ptr->active || scroll_ptr->transferring) return;

    strip_t *strip_ptr = w->strip_ptr;
    if (NULL != strip_ptr &&
        (wlmtk_window_is_minimized(w->window_ptr) ||
         wlmtk_window_get_workspace(w->window_ptr) !=
         strip_ptr->workspace_ptr)) {
        _window_take_out(w, true);
    } else if (NULL != strip_ptr && maximizes) {
        // In a strip, maximizing is for the column to fill the area.
        wz_scroll_activate(&strip_ptr->s, (long)(intptr_t)w);
        wz_scroll_toggle_full(
            &strip_ptr->s,
            &scroll_ptr->cfg_ptr->scroll_p,
            strip_ptr->area_width);
        strip_ptr->keep_view = false;
    }
    wlmaker_scroll_mark(scroll_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_window_events_t::title_changed: For the tabs. */
void _handle_title_changed(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    scroll_window_t *w = BS_CONTAINER_OF(
        listener_ptr, scroll_window_t, title_changed_listener);
    if (!w->scroll_ptr->active || NULL == w->strip_ptr) return;
    const wz_scroll *s = &w->strip_ptr->s;
    int col = wz_scroll_find(s, (long)(intptr_t)w, NULL);
    if (0 <= col && s->col[col].tabbed) wlmaker_scroll_mark(w->scroll_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles the output's `frame`: The next step of the animation. */
void _handle_frame(struct wl_listener *listener_ptr, __UNUSED__ void *data_ptr)
{
    strip_t *strip_ptr = BS_CONTAINER_OF(
        listener_ptr, strip_t, frame_listener);
    wlmaker_scroll_t *scroll_ptr = strip_ptr->scroll_ptr;
    struct wlr_output *o = _strip_output(strip_ptr);
    if (NULL == o || o != strip_ptr->clock_output_ptr) {
        _strip_settle(strip_ptr);
        return;
    }
    double now = bs_mono_nsec() / 1e6;
    if (0 != strip_ptr->edge_speed) {
        wz_view_ctx ctx = _strip_ctx(strip_ptr, o);
        strip_ptr->view = wz_view_clamp(
            &strip_ptr->s, &ctx,
            strip_ptr->view +
            strip_ptr->edge_speed * (now - strip_ptr->frame_msec) / 1e3);
        strip_ptr->keep_view = true;
        _strip_arrange(strip_ptr, false);
        return;
    }

    if (strip_ptr == scroll_ptr->swipe_strip_ptr) {
        if (strip_ptr->view != strip_ptr->placed_view) {
            _strip_arrange(strip_ptr, false);
        }
        return;
    }

    double done = _strip_progress(strip_ptr);
    if (1.0 <= done) {
        _strip_settle(strip_ptr);
        return;
    }
    struct wlr_box area = wlmtk_desktop_get_usable_area(
        scroll_ptr->server_ptr->desktop_ptr, o);
    _strip_show(strip_ptr, &area, done, false);
    wlr_output_schedule_frame(o);
}

/* ------------------------------------------------------------------------- */
/** Handles the output's `destroy`, while it drives the strip. */
void _handle_output_destroy(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    strip_t *strip_ptr = BS_CONTAINER_OF(
        listener_ptr, strip_t, output_destroy_listener);
    _strip_stop(strip_ptr);
    wlmaker_scroll_mark(strip_ptr->scroll_ptr);
}

#endif  // WLMAKER_HAVE_ZONES

/* == End of scroll.c ====================================================== */
