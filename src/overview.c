/* ========================================================================= */
/**
 * @file overview.c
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

#include "overview.h"

#include <libbase/libbase.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <xkbcommon/xkbcommon.h>

#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/box.h>
#undef WLR_USE_UNSTABLE

#include "config.h"
#include "input/manager.h"
#include "mirror.h"
#include "toolkit/toolkit.h"

/* == Declarations ========================================================= */

/** Space between two workspaces, in pixels, once open. */
#define GAP_PX 24
/** Width of the borders, in pixels. */
#define BORDER_PX 3
/** Motion before a press becomes a drag, in pixels. */
#define DRAG_PX 8
/** Wheel motion of a touchpad for one step, in pixels. */
#define AXIS_STEP_PX 40.0
/** More workspaces per output than the workspace manager has. */
#define WORKSPACES_MAX 100

/** A window, and the mirror showing it. */
typedef struct {
    /** The window. */
    wlmtk_window_t            *window_ptr;
    /** Its mirror. */
    wlmaker_mirror_t          *mirror_ptr;
    /** Whether the last update showed it. */
    bool                      seen;
} shown_t;

/** A workspace on an output, as shown. */
typedef struct {
    /** The workspace. */
    wlmtk_workspace_t         *workspace_ptr;
    /** The output. */
    struct wlr_output         *wlr_output_ptr;
    /** Its usable area, layout coordinates. */
    struct wlr_box            area;
    /** Where the area of the workspace is shown. */
    struct wlr_box            card;
    /** What of the workspace is shown: Its columns beside the card, too. */
    struct wlr_box            clip;
    /** Zoom, from the area to the card. */
    double                    zoom;
} row_t;

/** Where a window is shown, to find it under the pointer. */
typedef struct {
    /** The window. */
    wlmtk_window_t            *window_ptr;
    /** Index of its row. */
    size_t                    row;
    /** Where it is shown, as far as visible. */
    struct wlr_box            box;
} hit_t;

/** Rectangles of a kind, reused from one update to the next. */
typedef struct {
    /** Tree holding them. */
    struct wlr_scene_tree     *tree_ptr;
    /** The rectangles. */
    struct wlr_scene_rect     **rects_ptr;
    /** Number of rectangles. */
    size_t                    size;
    /** Number of elements at @ref rects_t::rects_ptr. */
    size_t                    allocated;
    /** Number of those used by this update. */
    size_t                    used;
} rects_t;

/** An output, while the overview is shown: Its frames drive the updates. */
typedef struct {
    /** Element of @ref _wlmaker_overview_t::outputs. */
    bs_dllist_node_t          dlnode;
    /** Back-link. */
    wlmaker_overview_t        *overview_ptr;
    /** The output. */
    struct wlr_output         *wlr_output_ptr;
    /** Listener for `wlr_output::events.frame`. */
    struct wl_listener        frame_listener;
} output_t;

/** What a held button does. */
typedef enum {
    /** No button is held, or it does nothing. */
    PRESS_NONE,
    /** Pressed, and not moved yet. */
    PRESS_CLICK,
    /** Drags a window, or its column. */
    PRESS_DRAG,
    /** Scrolls the strip of a workspace. */
    PRESS_STRIP,
} press_t;

/** State of the overview. */
struct _wlmaker_overview_t {
    /** Superclass: Element, shown on the desktop while open. */
    wlmtk_element_t           super_element;
    /** Back-link. */
    wlmaker_server_t          *server_ptr;
    /** Configuration. */
    const wz_config           *cfg_ptr;
    /** Theme. */
    const wz_theme            *theme_ptr;
    /** The scrolling. */
    wlmaker_scroll_t          *scroll_ptr;
    /** The workspaces that come and go. */
    wlmaker_dynamic_workspaces_t *dynamic_ptr;

    /** Whether the element is on the desktop. */
    bool                      shown;
    /** Whether it is to be open, once any animation ends. */
    bool                      open;
    /** How far it is open, from 0 to 1. */
    double                    progress;
    /** Progress when the animation started. */
    double                    from;
    /** When the animation started, in nanoseconds. 0: Nothing moves. */
    uint64_t                  start_nsec;
    /** Idle source of the next update. NULL if none is due. */
    struct wl_event_source    *idle_source_ptr;

    /** The element's tree. NULL while not on the desktop. */
    struct wlr_scene_tree     *tree_ptr;
    /** Behind it all, and behind each workspace. */
    rects_t                   backdrops;
    /** Holds the mirrors of the background. */
    struct wlr_scene_tree     *wallpaper_tree_ptr;
    /** Mirrors of the background, one per row. */
    wlmaker_mirror_t          **wallpapers_ptr;
    /** Number of these. */
    size_t                    wallpapers;
    /** Number of elements at @ref _wlmaker_overview_t::wallpapers_ptr. */
    size_t                    wallpapers_allocated;
    /** Borders. */
    rects_t                   frames;
    /** Holds the mirrors of the windows. */
    struct wlr_scene_tree     *windows_tree_ptr;
    /** The mirror this update put last in that tree. NULL: None yet. */
    struct wlr_scene_node     *top_mirror_node_ptr;
    /** Where a dragged window goes. */
    rects_t                   marks;
    /** Holds the dragged window. */
    struct wlr_scene_tree     *drag_tree_ptr;

    /** Windows with a mirror. */
    shown_t                   *shown_ptr;
    /** Number of these. */
    size_t                    shown_size;
    /** Number of elements at @ref _wlmaker_overview_t::shown_ptr. */
    size_t                    shown_allocated;
    /** Rows shown. */
    row_t                     *rows_ptr;
    /** Number of these. */
    size_t                    rows;
    /** Number of elements at @ref _wlmaker_overview_t::rows_ptr. */
    size_t                    rows_allocated;
    /** Windows shown, from the bottom. */
    hit_t                     *hits_ptr;
    /** Number of these. */
    size_t                    hits;
    /** Number of elements at @ref _wlmaker_overview_t::hits_ptr. */
    size_t                    hits_allocated;
    /** Outputs, while shown: @ref output_t::dlnode. */
    bs_dllist_t               outputs;

    /** Last position of the pointer, layout coordinates. */
    double                    x;
    /** See @ref _wlmaker_overview_t::x. */
    double                    y;
    /** What the held button does. */
    press_t                   press;
    /** The button held. */
    uint32_t                  button;
    /** Where it was pressed. */
    double                    press_x;
    /** See @ref _wlmaker_overview_t::press_x. */
    double                    press_y;
    /** Window it was pressed on. NULL if none. */
    wlmtk_window_t            *window_ptr;
    /** Whether the whole column is dragged. */
    bool                      column;
    /** From the pointer to the dragged window, in shown pixels. */
    double                    grab_x;
    /** See @ref _wlmaker_overview_t::grab_x. */
    double                    grab_y;
    /** Zoom of the dragged window. */
    double                    grab_zoom;
    /** Workspace whose strip is scrolled. */
    wlmtk_workspace_t         *strip_workspace_ptr;
    /** Its output. */
    struct wlr_output         *strip_output_ptr;
    /** Zoom of its row. */
    double                    strip_zoom;
    /** Wheel motion towards the next step, per axis. */
    double                    axis[2];
    /** The pointer left the hot corner since it last opened the overview. */
    bool                      hot_corner_armed;

    /** Listener for @ref wlmtk_desktop_events_t::window_unmapped. */
    struct wl_listener        window_unmapped_listener;
    /** Listener for @ref wlmtk_desktop_events_t::workspace_changed. */
    struct wl_listener        workspace_changed_listener;
    /** Listener for @ref wlmim_events::cursor_position_updated. */
    struct wl_listener        cursor_listener;
};

static void _changed(void *ud_ptr);
static void _show(wlmaker_overview_t *overview_ptr);
static void _hide(wlmaker_overview_t *overview_ptr);
static void _update(void *data_ptr);
static void _end_press(wlmaker_overview_t *overview_ptr, bool cancelled);
static bool _key(xkb_keysym_t keysym, uint32_t modifiers, void *ud_ptr);

static struct wlr_scene_node *_element_create_scene_node(
    wlmtk_element_t *element_ptr,
    struct wlr_scene_tree *wlr_scene_tree_ptr);
static void _element_get_dimensions(
    wlmtk_element_t *element_ptr,
    int *x1_ptr,
    int *y1_ptr,
    int *x2_ptr,
    int *y2_ptr);
static bool _element_pointer_accepts_motion(
    wlmtk_element_t *element_ptr,
    wlmtk_pointer_motion_event_t *motion_event_ptr);
static bool _element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr);
static bool _element_pointer_axis(
    wlmtk_element_t *element_ptr,
    struct wlr_pointer_axis_event *wlr_pointer_axis_event_ptr);
static void _element_pointer_grab_cancel(wlmtk_element_t *element_ptr);

static void _handle_frame(struct wl_listener *listener_ptr, void *data_ptr);
static void _handle_window_unmapped(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_workspace_changed(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_cursor_position_updated(
    struct wl_listener *listener_ptr,
    void *data_ptr);

/** Virtual methods of the element. */
static const wlmtk_element_vmt_t _element_vmt = {
    .create_scene_node = _element_create_scene_node,
    .get_dimensions = _element_get_dimensions,
    .pointer_accepts_motion = _element_pointer_accepts_motion,
    .pointer_button = _element_pointer_button,
    .pointer_axis = _element_pointer_axis,
    .pointer_grab_cancel = _element_pointer_grab_cancel,
};

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmaker_overview_t *wlmaker_overview_create(
    wlmaker_server_t *server_ptr,
    const wz_config *cfg_ptr,
    const wz_theme *theme_ptr,
    wlmaker_scroll_t *scroll_ptr,
    wlmaker_dynamic_workspaces_t *dynamic_ptr)
{
    wlmaker_overview_t *overview_ptr = logged_calloc(
        1, sizeof(*overview_ptr));
    if (NULL == overview_ptr) return NULL;
    overview_ptr->server_ptr = server_ptr;
    overview_ptr->cfg_ptr = cfg_ptr;
    overview_ptr->theme_ptr = theme_ptr;
    overview_ptr->scroll_ptr = scroll_ptr;
    overview_ptr->dynamic_ptr = dynamic_ptr;
    overview_ptr->hot_corner_armed = true;
    if (!wlmtk_element_init(&overview_ptr->super_element)) {
        free(overview_ptr);
        return NULL;
    }
    wlmtk_element_extend(&overview_ptr->super_element, &_element_vmt);
    wlmtk_element_set_visible(&overview_ptr->super_element, true);
    wlmtk_util_connect_listener_signal(
        &wlmim_events(server_ptr->input_manager_ptr)->cursor_position_updated,
        &overview_ptr->cursor_listener,
        _handle_cursor_position_updated);
    return overview_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmaker_overview_destroy(wlmaker_overview_t *overview_ptr)
{
    if (NULL == overview_ptr) return;
    wlmaker_overview_close(overview_ptr);
    wlmtk_util_disconnect_listener(&overview_ptr->cursor_listener);
    if (NULL != overview_ptr->idle_source_ptr) {
        wl_event_source_remove(overview_ptr->idle_source_ptr);
    }
    wlmtk_element_fini(&overview_ptr->super_element);
    free(overview_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmaker_overview_set(wlmaker_overview_t *overview_ptr, bool open)
{
    if (open && (!overview_ptr->cfg_ptr->live.overview ||
                 !wlmaker_scroll_active(overview_ptr->scroll_ptr) ||
                 wlmtk_desktop_locked(
                     overview_ptr->server_ptr->desktop_ptr))) {
        return overview_ptr->open;
    }
    if (open && !overview_ptr->shown) _show(overview_ptr);
    if (!overview_ptr->shown) return false;
    if (open == overview_ptr->open &&
        (open ? 1.0 : 0.0) == overview_ptr->progress) return open;
    if (open != overview_ptr->open) {
        wlmim_set_key_grab(
            overview_ptr->server_ptr->input_manager_ptr,
            open ? _key : NULL, overview_ptr);
    }
    overview_ptr->open = open;
    overview_ptr->from = overview_ptr->progress;
    overview_ptr->start_nsec = bs_mono_nsec();
    wlmaker_overview_mark(overview_ptr);
    return open;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_overview_is_open(const wlmaker_overview_t *overview_ptr)
{
    return overview_ptr->open;
}

/* ------------------------------------------------------------------------- */
void wlmaker_overview_close(wlmaker_overview_t *overview_ptr)
{
    if (overview_ptr->shown) _hide(overview_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_overview_drag(wlmaker_overview_t *overview_ptr, double delta)
{
    if (!overview_ptr->shown && !wlmaker_overview_set(overview_ptr, true)) {
        return;
    }
    if (!overview_ptr->open) wlmaker_overview_set(overview_ptr, true);
    overview_ptr->start_nsec = 0;
    overview_ptr->progress = BS_MAX(
        0.0, BS_MIN(overview_ptr->progress + delta, 1.0));
    wlmaker_overview_mark(overview_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_overview_drag_end(wlmaker_overview_t *overview_ptr, double delta)
{
    if (!overview_ptr->shown) return;
    wlmaker_overview_set(overview_ptr, 0.5 < overview_ptr->progress + delta);
}

/* ------------------------------------------------------------------------- */
void wlmaker_overview_mark(wlmaker_overview_t *overview_ptr)
{
    if (NULL == overview_ptr || !overview_ptr->shown ||
        NULL != overview_ptr->idle_source_ptr) return;
    overview_ptr->idle_source_ptr = wl_event_loop_add_idle(
        wl_display_get_event_loop(overview_ptr->server_ptr->wl_display_ptr),
        _update, overview_ptr);
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/** A mirror changed: See @ref wlmaker_overview_mark. */
void _changed(void *ud_ptr)
{
    wlmaker_overview_mark(ud_ptr);
}

/* ------------------------------------------------------------------------- */
/** Makes room for `size` elements of `element_size` bytes. */
static bool _reserve(
    void **items_ptr_ptr,
    size_t *allocated_ptr,
    size_t size,
    size_t element_size)
{
    if (size <= *allocated_ptr) return true;
    size_t allocated = BS_MAX(size, 2 * *allocated_ptr + 8);
    void *items_ptr = realloc(*items_ptr_ptr, allocated * element_size);
    if (NULL == items_ptr) return false;
    *items_ptr_ptr = items_ptr;
    *allocated_ptr = allocated;
    return true;
}

/* ------------------------------------------------------------------------- */
/** Returns the color, premultiplied as the scene wants it. */
static void _color(uint32_t rgb, double alpha, float color[4])
{
    color[0] = (float)(((rgb >> 16) & 0xff) / 255.0 * alpha);
    color[1] = (float)(((rgb >> 8) & 0xff) / 255.0 * alpha);
    color[2] = (float)((rgb & 0xff) / 255.0 * alpha);
    color[3] = (float)alpha;
}

/* ------------------------------------------------------------------------- */
/** Shows the next rectangle of the kind, if the box is not empty. */
static void _rect(rects_t *rects_ptr, struct wlr_box box, const float color[4])
{
    if (wlr_box_empty(&box) || 0 >= color[3]) return;
    if (rects_ptr->used == rects_ptr->size) {
        if (!_reserve((void**)&rects_ptr->rects_ptr, &rects_ptr->allocated,
                      rects_ptr->size + 1, sizeof(*rects_ptr->rects_ptr))) {
            return;
        }
        struct wlr_scene_rect *rect_ptr = wlr_scene_rect_create(
            rects_ptr->tree_ptr, 0, 0, color);
        if (NULL == rect_ptr) return;
        rects_ptr->rects_ptr[rects_ptr->size++] = rect_ptr;
    }
    struct wlr_scene_rect *rect_ptr = rects_ptr->rects_ptr[rects_ptr->used++];
    wlr_scene_node_set_enabled(&rect_ptr->node, true);
    wlr_scene_node_set_position(&rect_ptr->node, box.x, box.y);
    wlr_scene_rect_set_size(rect_ptr, box.width, box.height);
    wlr_scene_rect_set_color(rect_ptr, color);
}

/* ------------------------------------------------------------------------- */
/** Hides the rectangles of the kind that this update did not use. */
static void _rects_end(rects_t *rects_ptr)
{
    for (size_t i = rects_ptr->used; i < rects_ptr->size; ++i) {
        wlr_scene_node_set_enabled(&rects_ptr->rects_ptr[i]->node, false);
    }
    rects_ptr->used = 0;
}

/* ------------------------------------------------------------------------- */
/** Shows a border around the box, within the clip. */
static void _outline(
    rects_t *rects_ptr,
    struct wlr_box box,
    const float color[4],
    const struct wlr_box *clip_ptr)
{
    const int b = BORDER_PX;
    struct wlr_box sides[4] = {
        { box.x - b, box.y - b, box.width + 2 * b, b },
        { box.x - b, box.y + box.height, box.width + 2 * b, b },
        { box.x - b, box.y, b, box.height },
        { box.x + box.width, box.y, b, box.height },
    };
    for (int i = 0; i < 4; ++i) {
        if (wlr_box_intersection(&sides[i], &sides[i], clip_ptr)) {
            _rect(rects_ptr, sides[i], color);
        }
    }
}

/* ------------------------------------------------------------------------- */
/** Returns the color of highlights, as the zones have it. */
static uint32_t _highlight(const wlmaker_overview_t *overview_ptr)
{
    if (WZ_COLOR_AUTO != overview_ptr->cfg_ptr->highlight) {
        return overview_ptr->cfg_ptr->highlight;
    }
    return overview_ptr->theme_ptr->ftitle1;
}

/* ------------------------------------------------------------------------- */
/** Argument of @ref _collect. */
typedef struct {
    /** Output whose workspaces are collected. */
    struct wlr_output         *wlr_output_ptr;
    /** The workspaces, in order. */
    wlmtk_workspace_t         *workspaces[WORKSPACES_MAX];
    /** Number of these. */
    int                       size;
} collect_t;

/** Iterator: Collects the workspaces shown on the output. */
static void _collect(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    collect_t *c = ud_ptr;
    wlmtk_workspace_t *workspace_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
    struct wlr_output *o = wlmtk_workspace_get_wlr_output(workspace_ptr);
    if (c->size >= WORKSPACES_MAX ||
        (NULL != o && o != c->wlr_output_ptr)) return;
    c->workspaces[c->size++] = workspace_ptr;
}

/** Returns the workspaces shown on the output, in order. */
static collect_t _workspaces(
    wlmaker_overview_t *overview_ptr,
    struct wlr_output *wlr_output_ptr)
{
    collect_t c = { .wlr_output_ptr = wlr_output_ptr };
    wlmtk_desktop_for_each_workspace(
        overview_ptr->server_ptr->desktop_ptr, _collect, &c);
    return c;
}

/* ------------------------------------------------------------------------- */
/** Returns the mirror of the window, adding it if needed. */
static wlmaker_mirror_t *_mirror(
    wlmaker_overview_t *overview_ptr,
    wlmtk_window_t *window_ptr)
{
    for (size_t i = 0; i < overview_ptr->shown_size; ++i) {
        shown_t *shown_ptr = &overview_ptr->shown_ptr[i];
        if (shown_ptr->window_ptr != window_ptr) continue;
        shown_ptr->seen = true;
        return shown_ptr->mirror_ptr;
    }
    if (!_reserve((void**)&overview_ptr->shown_ptr,
                  &overview_ptr->shown_allocated,
                  overview_ptr->shown_size + 1,
                  sizeof(*overview_ptr->shown_ptr))) return NULL;
    wlmaker_mirror_t *mirror_ptr = wlmaker_mirror_create(
        overview_ptr->windows_tree_ptr, _changed,
        overview_ptr);
    if (NULL == mirror_ptr) return NULL;
    overview_ptr->shown_ptr[overview_ptr->shown_size++] = (shown_t){
        .window_ptr = window_ptr, .mirror_ptr = mirror_ptr, .seen = true };
    return mirror_ptr;
}

/* ------------------------------------------------------------------------- */
/** Destroys the mirrors of the windows that the update did not show. */
static void _sweep(wlmaker_overview_t *overview_ptr, bool all)
{
    size_t kept = 0;
    for (size_t i = 0; i < overview_ptr->shown_size; ++i) {
        shown_t shown = overview_ptr->shown_ptr[i];
        if (shown.seen && !all) {
            shown.seen = false;
            overview_ptr->shown_ptr[kept++] = shown;
        } else {
            wlmaker_mirror_destroy(shown.mirror_ptr);
        }
    }
    overview_ptr->shown_size = kept;
}

/* ------------------------------------------------------------------------- */
/** Maps a box of the area of the row to where it is shown. */
static struct wlr_box _to_card(const row_t *row_ptr, struct wlr_box box)
{
    double z = row_ptr->zoom;
    int x = row_ptr->card.x + (int)lround((box.x - row_ptr->area.x) * z);
    int y = row_ptr->card.y + (int)lround((box.y - row_ptr->area.y) * z);
    return (struct wlr_box){
        .x = x,
        .y = y,
        .width = row_ptr->card.x - x +
        (int)lround((box.x + box.width - row_ptr->area.x) * z),
        .height = row_ptr->card.y - y +
        (int)lround((box.y + box.height - row_ptr->area.y) * z)
    };
}

/* ------------------------------------------------------------------------- */
/** Maps a point shown in the row to the area of its workspace. */
static void _from_card(
    const row_t *row_ptr,
    double x,
    double y,
    double *ax_ptr,
    double *ay_ptr)
{
    *ax_ptr = row_ptr->area.x + (x - row_ptr->card.x) / row_ptr->zoom;
    *ay_ptr = row_ptr->area.y + (y - row_ptr->card.y) / row_ptr->zoom;
}

/* ------------------------------------------------------------------------- */
/**
 * Shows the window.
 *
 * @param overview_ptr
 * @param window_ptr
 * @param row_ptr
 * @param place               Where its bounding box is, in the area.
 * @param x_ptr               Where it is shown, if not NULL: Dragged.
 * @param y_ptr
 *
 * @return Where it is shown.
 */
static struct wlr_box _show_window(
    wlmaker_overview_t *overview_ptr,
    wlmtk_window_t *window_ptr,
    const row_t *row_ptr,
    struct wlr_box place,
    const double *x_ptr,
    const double *y_ptr)
{
    wlmtk_element_t *element_ptr = wlmtk_window_element(window_ptr);
    struct wlr_box box = wlmtk_window_get_bounding_box(window_ptr);
    struct wlr_box shown = _to_card(row_ptr, place);
    struct wlr_box clip = row_ptr->clip;
    if (NULL != x_ptr) {
        shown.x = (int)lround(*x_ptr);
        shown.y = (int)lround(*y_ptr);
        clip = shown;
    }
    // Most columns of a long strip are beside the output: No mirror for these.
    struct wlr_box visible;
    if (!wlr_box_intersection(&visible, &shown, &clip)) return visible;

    // The strip has it clipped to the usable area.
    wlmtk_element_set_clip(element_ptr, NULL);
    wlmaker_mirror_t *mirror_ptr = _mirror(overview_ptr, window_ptr);
    if (NULL == element_ptr->wlr_scene_node_ptr || NULL == mirror_ptr ||
        wlr_box_empty(&box)) return (struct wlr_box){};

    // Fullscreen windows take the place of their column.
    double kx = (double)place.width / box.width;
    double ky = (double)place.height / box.height;
    int ex, ey;
    wlmtk_element_get_position(element_ptr, &ex, &ey);
    double z = (double)shown.width / BS_MAX(1, place.width);
    wlmaker_mirror_update(
        mirror_ptr, element_ptr->wlr_scene_node_ptr,
        shown.x - (box.x - ex) * kx * z,
        shown.y - (box.y - ey) * ky * z,
        kx * z, ky * z, &clip);

    // Stacks relative to the previous mirror: Unchanged order, no damage.
    struct wlr_scene_node *node_ptr = wlmaker_mirror_node(mirror_ptr);
    if (NULL != x_ptr && NULL != node_ptr) {
        wlr_scene_node_reparent(node_ptr, overview_ptr->drag_tree_ptr);
    } else if (NULL != node_ptr &&
               node_ptr != overview_ptr->top_mirror_node_ptr) {
        wlr_scene_node_reparent(node_ptr, overview_ptr->windows_tree_ptr);
        if (NULL == overview_ptr->top_mirror_node_ptr) {
            wlr_scene_node_lower_to_bottom(node_ptr);
        } else {
            wlr_scene_node_place_above(
                node_ptr, overview_ptr->top_mirror_node_ptr);
        }
        overview_ptr->top_mirror_node_ptr = node_ptr;
    }
    return visible;
}

/* ------------------------------------------------------------------------- */
/**
 * Returns where the window is in the area of the output.
 *
 * @return false if it is not shown on that output.
 */
static bool _place(
    wlmaker_overview_t *overview_ptr,
    wlmtk_window_t *window_ptr,
    const row_t *row_ptr,
    struct wlr_box *place_ptr)
{
    struct wlr_box box = wlmtk_window_get_bounding_box(window_ptr);
    struct wlr_output *o;
    bool covered;
    if (wlmaker_scroll_get_place(
            overview_ptr->scroll_ptr, window_ptr, place_ptr, &covered, &o)) {
        if (!wlmtk_window_is_fullscreen(window_ptr)) {
            place_ptr->width = box.width;
            place_ptr->height = box.height;
        }
        return !covered && o == row_ptr->wlr_output_ptr;
    }
    *place_ptr = box;
    return NULL != wlmtk_workspace_get_wlr_output(row_ptr->workspace_ptr) ||
        wlmtk_window_get_wlr_output(window_ptr) == row_ptr->wlr_output_ptr;
}

/* ------------------------------------------------------------------------- */
/** Shows the windows of a container, from the bottom. */
static void _show_windows(
    wlmaker_overview_t *overview_ptr,
    size_t row,
    wlmtk_element_t *container_element_ptr)
{
    const row_t *row_ptr = &overview_ptr->rows_ptr[row];
    wlmtk_container_t *container_ptr = BS_CONTAINER_OF(
        container_element_ptr, wlmtk_container_t, super_element);
    wlmtk_workspace_t *current_ptr = wlmtk_desktop_get_current_workspace(
        overview_ptr->server_ptr->desktop_ptr);
    float color[4];
    _color(_highlight(overview_ptr), overview_ptr->progress, color);

    for (bs_dllist_node_t *n = container_ptr->elements.tail_ptr;
         NULL != n;
         n = n->prev_ptr) {
        wlmtk_window_t *window_ptr = wlmtk_window_from_element(
            wlmtk_element_from_dlnode(n));
        struct wlr_box place;
        if (wlmtk_window_is_minimized(window_ptr) ||
            (PRESS_DRAG == overview_ptr->press &&
             window_ptr == overview_ptr->window_ptr) ||
            !_place(overview_ptr, window_ptr, row_ptr, &place)) continue;
        struct wlr_box shown = _show_window(
            overview_ptr, window_ptr, row_ptr, place, NULL, NULL);
        if (wlr_box_empty(&shown) ||
            !_reserve((void**)&overview_ptr->hits_ptr,
                      &overview_ptr->hits_allocated,
                      overview_ptr->hits + 1,
                      sizeof(*overview_ptr->hits_ptr))) continue;
        overview_ptr->hits_ptr[overview_ptr->hits++] = (hit_t){
            .window_ptr = window_ptr, .row = row, .box = shown };
        if (row_ptr->workspace_ptr == current_ptr &&
            wlmtk_window_is_activated(window_ptr)) {
            _outline(&overview_ptr->frames, _to_card(row_ptr, place), color,
                     &row_ptr->clip);
        }
    }
}

/* ------------------------------------------------------------------------- */
/** Returns the mirror of the background for the next row. */
static wlmaker_mirror_t *_wallpaper(wlmaker_overview_t *overview_ptr)
{
    if (overview_ptr->wallpapers == overview_ptr->wallpapers_allocated) {
        size_t allocated = overview_ptr->wallpapers_allocated;
        if (!_reserve((void**)&overview_ptr->wallpapers_ptr, &allocated,
                      overview_ptr->wallpapers + 1,
                      sizeof(*overview_ptr->wallpapers_ptr))) return NULL;
        for (size_t i = overview_ptr->wallpapers_allocated; i < allocated;
             ++i) {
            overview_ptr->wallpapers_ptr[i] = NULL;
        }
        overview_ptr->wallpapers_allocated = allocated;
    }
    wlmaker_mirror_t **mirror_ptr_ptr =
        &overview_ptr->wallpapers_ptr[overview_ptr->wallpapers];
    if (NULL == *mirror_ptr_ptr) {
        *mirror_ptr_ptr = wlmaker_mirror_create(
            overview_ptr->wallpaper_tree_ptr, _changed,
            overview_ptr);
        if (NULL == *mirror_ptr_ptr) return NULL;
    }
    ++overview_ptr->wallpapers;
    return *mirror_ptr_ptr;
}

/* ------------------------------------------------------------------------- */
/** Shows the workspaces of an output. */
static void _show_output(
    wlmaker_overview_t *overview_ptr,
    struct wlr_output *wlr_output_ptr)
{
    wlmtk_desktop_t *desktop_ptr = overview_ptr->server_ptr->desktop_ptr;
    struct wlr_box area = wlmtk_desktop_get_usable_area(
        desktop_ptr, wlr_output_ptr);
    if (wlr_box_empty(&area)) return;
    double p = overview_ptr->progress;
    double z = 1.0 + (overview_ptr->cfg_ptr->live.zoom_pct / 100.0 - 1.0) * p;
    uint32_t background =
        overview_ptr->server_ptr->style_ptr->desktop.background_color;
    float backdrop[4], base[4], border[4];
    _color(background, p, backdrop);
    // Half as bright, so the cards stand out on a plain desktop too.
    for (int i = 0; i < 3; ++i) backdrop[i] /= 2;
    _color(background, 1.0, base);
    _color(_highlight(overview_ptr), p, border);
    struct wlr_box output_box;
    wlr_output_layout_get_box(overview_ptr->server_ptr->wlr_output_layout_ptr,
                              wlr_output_ptr, &output_box);
    _rect(&overview_ptr->backdrops, output_box, backdrop);

    collect_t c = _workspaces(overview_ptr, wlr_output_ptr);
    wlmtk_workspace_t *shown_ptr = wlmtk_desktop_get_shown_workspace(
        desktop_ptr, wlr_output_ptr);
    double position = wlmaker_dynamic_workspaces_position(
        overview_ptr->dynamic_ptr, wlr_output_ptr);
    for (int i = 0; 0 > position && i < c.size; ++i) {
        if (c.workspaces[i] == shown_ptr) position = i;
    }
    int width = (int)lround(area.width * z);
    int height = (int)lround(area.height * z);
    double pitch = height + GAP_PX * p;
    wlmtk_layer_t *background_layer_ptr = wlmtk_desktop_get_layer(
        desktop_ptr, WLMTK_DESKTOP_LAYER_BACKGROUND);
    struct wlr_scene_node *wallpaper_node_ptr =
        wlmtk_layer_element(background_layer_ptr)->wlr_scene_node_ptr;

    for (int i = 0; i < c.size; ++i) {
        row_t row = {
            .workspace_ptr = c.workspaces[i],
            .wlr_output_ptr = wlr_output_ptr,
            .area = area,
            .card = {
                .x = area.x + (area.width - width) / 2,
                .y = area.y + (area.height - height) / 2 +
                (int)lround((i - BS_MAX(0, position)) * pitch),
                .width = width,
                .height = height
            },
            .zoom = z
        };
        row.clip = (struct wlr_box){
            area.x, row.card.y, area.width, row.card.height };
        if (!wlr_box_intersection(&row.clip, &row.clip, &area) ||
            !_reserve((void**)&overview_ptr->rows_ptr,
                      &overview_ptr->rows_allocated,
                      overview_ptr->rows + 1,
                      sizeof(*overview_ptr->rows_ptr))) continue;
        size_t index = overview_ptr->rows++;
        overview_ptr->rows_ptr[index] = row;

        struct wlr_box card;
        if (wlr_box_intersection(&card, &row.card, &row.clip)) {
            _rect(&overview_ptr->backdrops, card, base);
            wlmaker_mirror_t *mirror_ptr = _wallpaper(overview_ptr);
            if (NULL != mirror_ptr) {
                wlmaker_mirror_update(
                    mirror_ptr, wallpaper_node_ptr,
                    row.card.x - area.x * z, row.card.y - area.y * z,
                    z, z, &card);
            }
        }
        if (row.workspace_ptr ==
            wlmtk_desktop_get_current_workspace(desktop_ptr)) {
            _outline(&overview_ptr->frames, row.card, border, &area);
        }
        _show_windows(overview_ptr, index,
                      wlmtk_workspace_window_element(row.workspace_ptr));
        _show_windows(overview_ptr, index,
                      wlmtk_workspace_fullscreen_element(row.workspace_ptr));
    }
}

/* ------------------------------------------------------------------------- */
/** Returns the row at the point, or NULL. */
static row_t *_row_at(wlmaker_overview_t *overview_ptr, double x, double y)
{
    for (size_t i = 0; i < overview_ptr->rows; ++i) {
        row_t *row_ptr = &overview_ptr->rows_ptr[i];
        if (wlr_box_contains_point(&row_ptr->clip, x, y)) return row_ptr;
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/** A workspace looked up by @ref _has_workspace. */
typedef struct {
    /** The workspace. */
    const wlmtk_workspace_t   *workspace_ptr;
    /** Whether the desktop has it. */
    bool                      found;
} lookup_t;

/** Callback of @ref _has_workspace, for each workspace. */
static void _lookup(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    lookup_t *lookup_ptr = ud_ptr;
    if (wlmtk_workspace_from_dlnode(dlnode_ptr) == lookup_ptr->workspace_ptr) {
        lookup_ptr->found = true;
    }
}

/** Whether `workspace_ptr` is (still) one of the desktop's workspaces. */
static bool _has_workspace(
    wlmtk_desktop_t *desktop_ptr,
    const wlmtk_workspace_t *workspace_ptr)
{
    lookup_t lookup = { .workspace_ptr = workspace_ptr };
    wlmtk_desktop_for_each_workspace(desktop_ptr, _lookup, &lookup);
    return lookup.found;
}

/* ------------------------------------------------------------------------- */
/** Returns the window at the point, or NULL. */
static hit_t *_hit_at(wlmaker_overview_t *overview_ptr, double x, double y)
{
    for (size_t i = overview_ptr->hits; 0 < i; --i) {
        hit_t *hit_ptr = &overview_ptr->hits_ptr[i - 1];
        if (wlr_box_contains_point(&hit_ptr->box, x, y)) return hit_ptr;
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/**
 * Returns the row a new workspace would go before, for a drop between rows.
 *
 * @param overview_ptr
 * @param x
 * @param y
 * @param wlr_output_ptr_ptr  Set to the output.
 * @param before_ptr_ptr      Set to the workspace it goes before. NULL: At
 *                            the end.
 *
 * @return Whether the point is between rows, where a workspace may be added.
 */
static bool _gap_at(
    wlmaker_overview_t *overview_ptr,
    double x,
    double y,
    struct wlr_output **wlr_output_ptr_ptr,
    wlmtk_workspace_t **before_ptr_ptr)
{
    if (!wlmaker_dynamic_workspaces_active(overview_ptr->dynamic_ptr) ||
        NULL != _row_at(overview_ptr, x, y)) return false;
    *wlr_output_ptr_ptr = NULL;
    *before_ptr_ptr = NULL;
    int nearest = INT32_MAX;
    for (size_t i = 0; i < overview_ptr->rows; ++i) {
        row_t *row_ptr = &overview_ptr->rows_ptr[i];
        if (!wlr_box_contains_point(&row_ptr->area, x, y)) continue;
        *wlr_output_ptr_ptr = row_ptr->wlr_output_ptr;
        int distance = row_ptr->card.y - (int)y;
        if (0 < distance && distance < nearest) {
            nearest = distance;
            *before_ptr_ptr = row_ptr->workspace_ptr;
        }
    }
    return NULL != *wlr_output_ptr_ptr;
}

/* ------------------------------------------------------------------------- */
/** Shows where the dragged window goes. */
static void _show_drag(wlmaker_overview_t *overview_ptr)
{
    wlmtk_window_t *window_ptr = overview_ptr->window_ptr;
    float color[4];
    _color(_highlight(overview_ptr), 0.4, color);
    double x = overview_ptr->x, y = overview_ptr->y;
    row_t *row_ptr = _row_at(overview_ptr, x, y);
    struct wlr_output *o;
    wlmtk_workspace_t *before_ptr;
    struct wlr_box box;
    if (NULL != row_ptr) {
        double ax, ay;
        _from_card(row_ptr, x, y, &ax, &ay);
        if (wlmaker_scroll_preview_drop(
                overview_ptr->scroll_ptr, window_ptr,
                row_ptr->workspace_ptr, row_ptr->wlr_output_ptr, ax, ay,
                overview_ptr->column, &box)) {
            box = _to_card(row_ptr, box);
            if (wlr_box_intersection(&box, &box, &row_ptr->clip)) {
                _rect(&overview_ptr->marks, box, color);
            }
        }
    } else if (_gap_at(overview_ptr, x, y, &o, &before_ptr)) {
        for (size_t i = 0; i < overview_ptr->rows; ++i) {
            row_t *r = &overview_ptr->rows_ptr[i];
            if (r->wlr_output_ptr != o) continue;
            box = (struct wlr_box){
                r->card.x, (int)y - BORDER_PX, r->card.width, 2 * BORDER_PX };
            _color(_highlight(overview_ptr), 1.0, color);
            _rect(&overview_ptr->marks, box, color);
            break;
        }
    }

    // The window follows the pointer, at the size it had.
    struct wlr_box place = wlmtk_window_get_bounding_box(window_ptr);
    struct wlr_output *own_ptr;
    bool covered;
    if (wlmaker_scroll_get_place(overview_ptr->scroll_ptr, window_ptr,
                                 &box, &covered, &own_ptr) &&
        wlmtk_window_is_fullscreen(window_ptr)) {
        place.width = box.width;
        place.height = box.height;
    }
    row_t drag = {
        .area = place,
        .card = place,
        .zoom = overview_ptr->grab_zoom
    };
    double left = x - overview_ptr->grab_x, top = y - overview_ptr->grab_y;
    _show_window(overview_ptr, window_ptr, &drag, place, &left, &top);
}

/* ------------------------------------------------------------------------- */
/** Updates what is shown, and advances the animation. */
void _update(void *data_ptr)
{
    wlmaker_overview_t *overview_ptr = data_ptr;
    overview_ptr->idle_source_ptr = NULL;
    if (!overview_ptr->shown) return;
    if (wlmtk_desktop_locked(overview_ptr->server_ptr->desktop_ptr) ||
        !wlmaker_scroll_active(overview_ptr->scroll_ptr)) {
        _hide(overview_ptr);
        return;
    }

    bool moving = 0 != overview_ptr->start_nsec;
    if (moving) {
        double to = overview_ptr->open ? 1.0 : 0.0;
        double done = (bs_mono_nsec() - overview_ptr->start_nsec) / 1e6 /
            BS_MAX(1, overview_ptr->cfg_ptr->live.duration_ms);
        if (0 >= overview_ptr->cfg_ptr->live.duration_ms || 1.0 <= done) {
            overview_ptr->progress = to;
            overview_ptr->start_nsec = 0;
        } else {
            overview_ptr->progress = to + (overview_ptr->from - to) *
                pow(1.0 - done, 3);
        }
    }
    if (!overview_ptr->open && 0 == overview_ptr->start_nsec &&
        PRESS_NONE == overview_ptr->press) {
        _hide(overview_ptr);
        return;
    }

    // Each change to an enabled node updates the whole scene. When all mirrors
    // are new or move, that is done once, as the overview is enabled again.
    bool all = moving || 0 == overview_ptr->shown_size;
    if (all) {
        wlr_scene_node_set_enabled(&overview_ptr->tree_ptr->node, false);
    }

    overview_ptr->rows = 0;
    overview_ptr->hits = 0;
    overview_ptr->wallpapers = 0;
    overview_ptr->top_mirror_node_ptr = NULL;
    struct wlr_output_layout_output *lo_ptr;
    wl_list_for_each(
        lo_ptr, &overview_ptr->server_ptr->wlr_output_layout_ptr->outputs,
        link) {
        if (lo_ptr->output->enabled) _show_output(overview_ptr, lo_ptr->output);
    }
    if (PRESS_DRAG == overview_ptr->press) _show_drag(overview_ptr);
    for (size_t i = overview_ptr->wallpapers;
         i < overview_ptr->wallpapers_allocated &&
             NULL != overview_ptr->wallpapers_ptr[i];
         ++i) {
        wlmaker_mirror_update(
            overview_ptr->wallpapers_ptr[i], NULL, 0, 0, 1, 1, NULL);
    }
    _rects_end(&overview_ptr->backdrops);
    _rects_end(&overview_ptr->frames);
    _rects_end(&overview_ptr->marks);
    _sweep(overview_ptr, false);
    if (all) {
        wlr_scene_node_set_enabled(&overview_ptr->tree_ptr->node, true);
    }

    if (0 != overview_ptr->start_nsec) {
        wl_list_for_each(
            lo_ptr,
            &overview_ptr->server_ptr->wlr_output_layout_ptr->outputs,
            link) {
            wlr_output_schedule_frame(lo_ptr->output);
        }
    }
}

/* ------------------------------------------------------------------------- */
/** Puts the overview on the desktop, closed. */
void _show(wlmaker_overview_t *overview_ptr)
{
    wlmtk_desktop_t *desktop_ptr = overview_ptr->server_ptr->desktop_ptr;
    overview_ptr->shown = true;
    overview_ptr->progress = 0;
    wlmtk_desktop_set_overview(desktop_ptr, &overview_ptr->super_element);
    wlmaker_scroll_set_overview(overview_ptr->scroll_ptr, true);
    wlmaker_dynamic_workspaces_set_overview(overview_ptr->dynamic_ptr, true);

    struct wlr_output_layout_output *lo_ptr;
    wl_list_for_each(
        lo_ptr, &overview_ptr->server_ptr->wlr_output_layout_ptr->outputs,
        link) {
        output_t *output_ptr = logged_calloc(1, sizeof(*output_ptr));
        if (NULL == output_ptr) continue;
        output_ptr->overview_ptr = overview_ptr;
        output_ptr->wlr_output_ptr = lo_ptr->output;
        wlmtk_util_connect_listener_signal(
            &lo_ptr->output->events.frame,
            &output_ptr->frame_listener,
            _handle_frame);
        bs_dllist_push_back(&overview_ptr->outputs, &output_ptr->dlnode);
    }
    wlmtk_desktop_events_t *e = wlmtk_desktop_events(desktop_ptr);
    wlmtk_util_connect_listener_signal(
        &e->window_unmapped,
        &overview_ptr->window_unmapped_listener,
        _handle_window_unmapped);
    wlmtk_util_connect_listener_signal(
        &e->workspace_changed,
        &overview_ptr->workspace_changed_listener,
        _handle_workspace_changed);
}

/* ------------------------------------------------------------------------- */
/** Takes the overview from the desktop: The windows are back. */
void _hide(wlmaker_overview_t *overview_ptr)
{
    if (overview_ptr->open) {
        wlmim_set_key_grab(
            overview_ptr->server_ptr->input_manager_ptr, NULL, NULL);
    }
    _end_press(overview_ptr, true);
    overview_ptr->shown = false;
    overview_ptr->open = false;
    overview_ptr->start_nsec = 0;
    overview_ptr->progress = 0;
    wlmtk_util_disconnect_listener(&overview_ptr->workspace_changed_listener);
    wlmtk_util_disconnect_listener(&overview_ptr->window_unmapped_listener);
    while (!bs_dllist_empty(&overview_ptr->outputs)) {
        output_t *output_ptr = BS_CONTAINER_OF(
            bs_dllist_pop_front(&overview_ptr->outputs), output_t, dlnode);
        wlmtk_util_disconnect_listener(&output_ptr->frame_listener);
        free(output_ptr);
    }

    // Disabled first: Updates the scene once, not for each mirror.
    wlr_scene_node_set_enabled(&overview_ptr->tree_ptr->node, false);
    _sweep(overview_ptr, true);
    for (size_t i = 0; i < overview_ptr->wallpapers_allocated; ++i) {
        wlmaker_mirror_destroy(overview_ptr->wallpapers_ptr[i]);
    }
    free(overview_ptr->wallpapers_ptr);
    overview_ptr->wallpapers_ptr = NULL;
    overview_ptr->wallpapers = overview_ptr->wallpapers_allocated = 0;
    rects_t *kinds[] = {
        &overview_ptr->backdrops, &overview_ptr->frames, &overview_ptr->marks
    };
    for (size_t i = 0; i < sizeof(kinds) / sizeof(*kinds); ++i) {
        free(kinds[i]->rects_ptr);
        *kinds[i] = (rects_t){};
    }
    overview_ptr->rows = overview_ptr->hits = 0;

    wlmtk_desktop_set_overview(overview_ptr->server_ptr->desktop_ptr, NULL);
    wlmaker_dynamic_workspaces_set_overview(overview_ptr->dynamic_ptr, false);
    wlmaker_scroll_set_overview(overview_ptr->scroll_ptr, false);
}

/* ------------------------------------------------------------------------- */
/** Switches to the workspace, and activates the window if given. */
static void _go_to(
    wlmaker_overview_t *overview_ptr,
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr)
{
    wlmtk_desktop_switch_to_workspace(
        overview_ptr->server_ptr->desktop_ptr, workspace_ptr);
    if (NULL == window_ptr) return;
    wlmtk_workspace_activate_window(workspace_ptr, window_ptr);
    wlmtk_workspace_raise_window(workspace_ptr, window_ptr);
}

/* ------------------------------------------------------------------------- */
/** Switches to the next workspace of the output, or the one before. */
static void _step(
    wlmaker_overview_t *overview_ptr,
    struct wlr_output *wlr_output_ptr,
    int by)
{
    wlmtk_desktop_t *desktop_ptr = overview_ptr->server_ptr->desktop_ptr;
    if (NULL == wlr_output_ptr) return;
    collect_t c = _workspaces(overview_ptr, wlr_output_ptr);
    wlmtk_workspace_t *shown_ptr = wlmtk_desktop_get_shown_workspace(
        desktop_ptr, wlr_output_ptr);
    for (int i = 0; i < c.size; ++i) {
        if (c.workspaces[i] != shown_ptr) continue;
        int to = BS_MAX(0, BS_MIN(i + by, c.size - 1));
        _go_to(overview_ptr, c.workspaces[to], NULL);
        return;
    }
}

/* ------------------------------------------------------------------------- */
/** Moves the dragged window to where it was dropped. */
static void _drop(wlmaker_overview_t *overview_ptr)
{
    wlmtk_window_t *window_ptr = overview_ptr->window_ptr;
    double x = overview_ptr->x, y = overview_ptr->y;
    row_t *row_ptr = _row_at(overview_ptr, x, y);
    row_t row = {};
    struct wlr_output *o;
    wlmtk_workspace_t *before_ptr;
    if (NULL != row_ptr) {
        row = *row_ptr;
    } else if (_gap_at(overview_ptr, x, y, &o, &before_ptr)) {
        // In the area of the output: A row of it maps the position.
        for (size_t i = 0; i < overview_ptr->rows; ++i) {
            if (overview_ptr->rows_ptr[i].wlr_output_ptr == o) {
                row = overview_ptr->rows_ptr[i];
            }
        }
        row.workspace_ptr = wlmaker_dynamic_workspaces_insert_before(
            overview_ptr->dynamic_ptr, o, before_ptr);
        if (NULL == row.workspace_ptr) return;
    } else {
        return;
    }

    double ax, ay;
    _from_card(&row, x, y, &ax, &ay);
    struct wlr_box place;
    bool covered;
    if (wlmaker_scroll_get_place(
            overview_ptr->scroll_ptr, window_ptr, &place, &covered, &o)) {
        wlmaker_scroll_drop(overview_ptr->scroll_ptr, window_ptr,
                            row.workspace_ptr, row.wlr_output_ptr, ax, ay,
                            overview_ptr->column);
        return;
    }

    // A floating window: Its top left corner where it was dropped.
    if (wlmtk_window_get_workspace(window_ptr) != row.workspace_ptr) {
        wlmtk_workspace_transfer_window(window_ptr, row.workspace_ptr);
    }
    struct wlr_box box = wlmtk_window_get_bounding_box(window_ptr);
    int ex, ey;
    wlmtk_element_get_position(wlmtk_window_element(window_ptr), &ex, &ey);
    _from_card(&row, x - overview_ptr->grab_x, y - overview_ptr->grab_y,
               &ax, &ay);
    wlmtk_workspace_set_window_position(
        row.workspace_ptr, window_ptr,
        (int)lround(ax) + ex - box.x, (int)lround(ay) + ey - box.y);
}

/* ------------------------------------------------------------------------- */
/** Ends what the held button does. */
void _end_press(wlmaker_overview_t *overview_ptr, bool cancelled)
{
    press_t press = overview_ptr->press;
    overview_ptr->press = PRESS_NONE;
    wlmtk_element_t *element_ptr = &overview_ptr->super_element;
    if ((PRESS_DRAG == press || PRESS_STRIP == press) &&
        NULL != element_ptr->parent_container_ptr) {
        wlmtk_container_pointer_grab_release(
            element_ptr->parent_container_ptr, element_ptr);
    }
    if (PRESS_STRIP == press) {
        wlmaker_scroll_swipe_end(overview_ptr->scroll_ptr, 0);
    } else if (PRESS_DRAG == press && !cancelled) {
        _drop(overview_ptr);
    }
    overview_ptr->window_ptr = NULL;
    wlmaker_overview_mark(overview_ptr);
}

/* ------------------------------------------------------------------------- */
/** A click, where the button was pressed. */
static void _click(wlmaker_overview_t *overview_ptr)
{
    double x = overview_ptr->press_x, y = overview_ptr->press_y;
    hit_t *hit_ptr = _hit_at(overview_ptr, x, y);
    row_t *row_ptr = _row_at(overview_ptr, x, y);
    if (NULL != hit_ptr) {
        _go_to(overview_ptr,
               overview_ptr->rows_ptr[hit_ptr->row].workspace_ptr,
               hit_ptr->window_ptr);
    } else if (NULL != row_ptr) {
        _go_to(overview_ptr, row_ptr->workspace_ptr, NULL);
    }
    wlmaker_overview_set(overview_ptr, false);
}

/* ------------------------------------------------------------------------- */
/** Keys while open: It has the keyboard. */
bool _key(xkb_keysym_t keysym, uint32_t modifiers, void *ud_ptr)
{
    wlmaker_overview_t *overview_ptr = ud_ptr;
    wlmim_t *im_ptr = overview_ptr->server_ptr->input_manager_ptr;
    if (wlmtk_desktop_locked(overview_ptr->server_ptr->desktop_ptr)) {
        _hide(overview_ptr);
        return false;
    }
    if (0 != (modifiers &
              (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO))) {
        // The bindings work as usual; their keys do not reach the client.
        wlmim_set_key_grab(im_ptr, NULL, NULL);
        wlmim_process_key(im_ptr, keysym, modifiers);
        if (overview_ptr->open && !wlmim_has_key_grab(im_ptr)) {
            wlmim_set_key_grab(im_ptr, _key, overview_ptr);
        }
        return true;
    }

    struct wlr_output *o = wlmtk_workspace_get_wlr_output(
        wlmtk_desktop_get_current_workspace(
            overview_ptr->server_ptr->desktop_ptr));
    if (NULL == o) {
        o = wlmaker_server_get_output_at_cursor(overview_ptr->server_ptr);
    }
    switch (keysym) {
    case XKB_KEY_Escape:
        if (PRESS_DRAG == overview_ptr->press) {
            _end_press(overview_ptr, true);
            break;
        }
        // fall through
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
    case XKB_KEY_space:
        wlmaker_overview_set(overview_ptr, false);
        break;
    case XKB_KEY_Left:
    case XKB_KEY_Right:
        wlmaker_scroll_command(
            overview_ptr->scroll_ptr, "focus",
            XKB_KEY_Left == keysym ? "left" : "right");
        break;
    case XKB_KEY_Home:
    case XKB_KEY_End:
        wlmaker_scroll_command(
            overview_ptr->scroll_ptr, "focus",
            XKB_KEY_Home == keysym ? "first" : "last");
        break;
    case XKB_KEY_Up:
    case XKB_KEY_Page_Up:
        _step(overview_ptr, o, -1);
        break;
    case XKB_KEY_Down:
    case XKB_KEY_Page_Down:
        _step(overview_ptr, o, 1);
        break;
    default:
        break;
    }
    wlmaker_overview_mark(overview_ptr);
    return true;
}

/* ------------------------------------------------------------------------- */
/** Implements @ref wlmtk_element_vmt_t::create_scene_node. */
struct wlr_scene_node *_element_create_scene_node(
    wlmtk_element_t *element_ptr,
    struct wlr_scene_tree *wlr_scene_tree_ptr)
{
    wlmaker_overview_t *overview_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_overview_t, super_element);
    struct wlr_scene_tree *tree_ptr = wlr_scene_tree_create(
        wlr_scene_tree_ptr);
    if (NULL == tree_ptr) return NULL;
    struct wlr_scene_tree **trees[] = {
        &overview_ptr->backdrops.tree_ptr,
        &overview_ptr->wallpaper_tree_ptr,
        &overview_ptr->frames.tree_ptr,
        &overview_ptr->windows_tree_ptr,
        &overview_ptr->marks.tree_ptr,
        &overview_ptr->drag_tree_ptr,
    };
    for (size_t i = 0; i < sizeof(trees) / sizeof(*trees); ++i) {
        *trees[i] = wlr_scene_tree_create(tree_ptr);
        if (NULL == *trees[i]) {
            wlr_scene_node_destroy(&tree_ptr->node);
            return NULL;
        }
    }
    overview_ptr->tree_ptr = tree_ptr;
    return &tree_ptr->node;
}

/* ------------------------------------------------------------------------- */
/** Implements @ref wlmtk_element_vmt_t::get_dimensions: All outputs. */
void _element_get_dimensions(
    wlmtk_element_t *element_ptr,
    int *x1_ptr,
    int *y1_ptr,
    int *x2_ptr,
    int *y2_ptr)
{
    wlmaker_overview_t *overview_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_overview_t, super_element);
    struct wlr_box box;
    wlr_output_layout_get_box(
        overview_ptr->server_ptr->wlr_output_layout_ptr, NULL, &box);
    if (NULL != x1_ptr) *x1_ptr = box.x;
    if (NULL != y1_ptr) *y1_ptr = box.y;
    if (NULL != x2_ptr) *x2_ptr = box.x + box.width;
    if (NULL != y2_ptr) *y2_ptr = box.y + box.height;
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::pointer_accepts_motion: Within the
 * usable areas. The panels around them, as the Dock, stay usable.
 */
bool _element_pointer_accepts_motion(
    wlmtk_element_t *element_ptr,
    wlmtk_pointer_motion_event_t *motion_event_ptr)
{
    wlmaker_overview_t *overview_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_overview_t, super_element);
    double x = motion_event_ptr->x, y = motion_event_ptr->y;
    double dx = x - overview_ptr->x;
    overview_ptr->x = x;
    overview_ptr->y = y;

    if (PRESS_CLICK == overview_ptr->press &&
        DRAG_PX <= hypot(x - overview_ptr->press_x, y - overview_ptr->press_y)) {
        hit_t *hit_ptr = _hit_at(
            overview_ptr, overview_ptr->press_x, overview_ptr->press_y);
        row_t *row_ptr = _row_at(
            overview_ptr, overview_ptr->press_x, overview_ptr->press_y);
        overview_ptr->press = PRESS_NONE;
        if (BTN_LEFT == overview_ptr->button && NULL != hit_ptr) {
            overview_ptr->press = PRESS_DRAG;
            overview_ptr->window_ptr = hit_ptr->window_ptr;
            overview_ptr->grab_x = overview_ptr->press_x - hit_ptr->box.x;
            overview_ptr->grab_y = overview_ptr->press_y - hit_ptr->box.y;
            overview_ptr->grab_zoom =
                overview_ptr->rows_ptr[hit_ptr->row].zoom;
        } else if (BTN_LEFT != overview_ptr->button && NULL != row_ptr) {
            overview_ptr->press = PRESS_STRIP;
            overview_ptr->strip_workspace_ptr = row_ptr->workspace_ptr;
            overview_ptr->strip_output_ptr = row_ptr->wlr_output_ptr;
            overview_ptr->strip_zoom = row_ptr->zoom;
            dx = x - overview_ptr->press_x;
        }
        if (PRESS_NONE != overview_ptr->press &&
            NULL != element_ptr->parent_container_ptr) {
            wlmtk_container_pointer_grab(
                element_ptr->parent_container_ptr, element_ptr);
        }
    }
    if (PRESS_STRIP == overview_ptr->press) {
        wlmaker_scroll_swipe(
            overview_ptr->scroll_ptr, overview_ptr->strip_workspace_ptr,
            overview_ptr->strip_output_ptr, -dx / overview_ptr->strip_zoom);
    }
    if (PRESS_DRAG == overview_ptr->press) wlmaker_overview_mark(overview_ptr);
    if (PRESS_NONE != overview_ptr->press &&
        PRESS_CLICK != overview_ptr->press) return true;

    for (size_t i = 0; i < overview_ptr->rows; ++i) {
        if (wlr_box_contains_point(&overview_ptr->rows_ptr[i].area, x, y)) {
            if (NULL != motion_event_ptr->pointer_ptr) {
                wlmtk_pointer_set_cursor(motion_event_ptr->pointer_ptr,
                                         WLMTK_POINTER_CURSOR_DEFAULT);
            }
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------------- */
/** Implements @ref wlmtk_element_vmt_t::pointer_button. */
bool _element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    wlmaker_overview_t *overview_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_overview_t, super_element);
    if (WLMTK_BUTTON_DOWN == button_event_ptr->type) {
        if (PRESS_NONE != overview_ptr->press) return true;
        overview_ptr->press = PRESS_CLICK;
        overview_ptr->button = button_event_ptr->button;
        overview_ptr->press_x = overview_ptr->x;
        overview_ptr->press_y = overview_ptr->y;
        overview_ptr->column =
            0 != (button_event_ptr->keyboard_modifiers & WLR_MODIFIER_SHIFT);
        return true;
    }
    if (WLMTK_BUTTON_UP != button_event_ptr->type ||
        button_event_ptr->button != overview_ptr->button) return true;
    if (PRESS_CLICK == overview_ptr->press) {
        overview_ptr->press = PRESS_NONE;
        if (BTN_LEFT == overview_ptr->button) _click(overview_ptr);
        return true;
    }
    _end_press(overview_ptr, false);
    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::pointer_axis: The wheel switches
 * workspaces; sideways, or with Shift, it moves through the columns.
 */
bool _element_pointer_axis(
    wlmtk_element_t *element_ptr,
    struct wlr_pointer_axis_event *wlr_pointer_axis_event_ptr)
{
    wlmaker_overview_t *overview_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_overview_t, super_element);
    struct wlr_pointer_axis_event *e = wlr_pointer_axis_event_ptr;
    struct wlr_keyboard *keyboard_ptr = wlr_seat_get_keyboard(
        overview_ptr->server_ptr->wlr_seat_ptr);
    bool shift = NULL != keyboard_ptr &&
        0 != (wlr_keyboard_get_modifiers(keyboard_ptr) & WLR_MODIFIER_SHIFT);
    int axis = WL_POINTER_AXIS_HORIZONTAL_SCROLL == e->orientation || shift;
    overview_ptr->axis[axis] += 0 != e->delta_discrete ?
        e->delta_discrete / 120.0 : e->delta / AXIS_STEP_PX;
    double steps = trunc(overview_ptr->axis[axis]);
    if (0 == steps) return true;
    overview_ptr->axis[axis] -= steps;

    row_t *row_ptr = _row_at(overview_ptr, overview_ptr->x, overview_ptr->y);
    for (int i = 0; i < fabs(steps); ++i) {
        if (axis) {
            wlmaker_scroll_command(
                overview_ptr->scroll_ptr, "focus", 0 < steps ? "right" : "left");
        } else {
            _step(overview_ptr,
                  NULL != row_ptr ? row_ptr->wlr_output_ptr :
                  wlmaker_server_get_output_at_cursor(overview_ptr->server_ptr),
                  0 < steps ? 1 : -1);
        }
    }
    wlmaker_overview_mark(overview_ptr);
    return true;
}

/* ------------------------------------------------------------------------- */
/** Implements @ref wlmtk_element_vmt_t::pointer_grab_cancel. */
void _element_pointer_grab_cancel(wlmtk_element_t *element_ptr)
{
    wlmaker_overview_t *overview_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_overview_t, super_element);
    if (PRESS_STRIP == overview_ptr->press) {
        wlmaker_scroll_swipe_end(overview_ptr->scroll_ptr, 0);
    }
    overview_ptr->press = PRESS_NONE;
    overview_ptr->window_ptr = NULL;
    wlmaker_overview_mark(overview_ptr);
}

/* == Handlers ============================================================= */

/* ------------------------------------------------------------------------- */
/** Handles the output's `frame`: Animations of the overview and the strips. */
void _handle_frame(struct wl_listener *listener_ptr, __UNUSED__ void *data_ptr)
{
    output_t *output_ptr = BS_CONTAINER_OF(
        listener_ptr, output_t, frame_listener);
    wlmaker_overview_mark(output_ptr->overview_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_desktop_events_t::window_unmapped. */
void _handle_window_unmapped(struct wl_listener *listener_ptr, void *data_ptr)
{
    wlmaker_overview_t *overview_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_overview_t, window_unmapped_listener);
    if (data_ptr == overview_ptr->window_ptr) {
        _end_press(overview_ptr, true);
    }
    // Until the next update, a click there finds nothing.
    size_t kept = 0;
    for (size_t i = 0; i < overview_ptr->hits; ++i) {
        if (overview_ptr->hits_ptr[i].window_ptr == data_ptr) continue;
        overview_ptr->hits_ptr[kept++] = overview_ptr->hits_ptr[i];
    }
    overview_ptr->hits = kept;
    wlmaker_overview_mark(overview_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_desktop_events_t::workspace_changed. */
void _handle_workspace_changed(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_overview_t *overview_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_overview_t, workspace_changed_listener);
    wlmtk_desktop_t *desktop_ptr = overview_ptr->server_ptr->desktop_ptr;
    // A removed workspace: Its rows and windows are out of the hit test until
    // the next update, and a strip scrolled there stops.
    for (size_t i = 0; i < overview_ptr->rows; ++i) {
        if (_has_workspace(desktop_ptr, overview_ptr->rows_ptr[i].workspace_ptr)) {
            continue;
        }
        overview_ptr->rows = 0;
        overview_ptr->hits = 0;
        break;
    }
    if (PRESS_STRIP == overview_ptr->press &&
        !_has_workspace(desktop_ptr, overview_ptr->strip_workspace_ptr)) {
        _end_press(overview_ptr, true);
    }
    wlmaker_overview_mark(overview_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles the cursor's motion: The top left corner opens the overview. */
void _handle_cursor_position_updated(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmaker_overview_t *overview_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_overview_t, cursor_listener);
    struct wlr_cursor *cursor_ptr = data_ptr;
    if (!overview_ptr->cfg_ptr->live.hot_corner) return;
    struct wlr_output *o = wlr_output_layout_output_at(
        overview_ptr->server_ptr->wlr_output_layout_ptr,
        cursor_ptr->x, cursor_ptr->y);
    if (NULL == o) return;
    struct wlr_box box;
    wlr_output_layout_get_box(
        overview_ptr->server_ptr->wlr_output_layout_ptr, o, &box);
    if (cursor_ptr->x >= box.x + 1 || cursor_ptr->y >= box.y + 1) {
        overview_ptr->hot_corner_armed = true;
        return;
    }
    if (!overview_ptr->hot_corner_armed ||
        0 < overview_ptr->server_ptr->wlr_seat_ptr->pointer_state.button_count) {
        return;
    }
    wlmtk_workspace_t *workspace_ptr = wlmtk_desktop_get_shown_workspace(
        overview_ptr->server_ptr->desktop_ptr, o);
    wlmtk_window_t *window_ptr = NULL != workspace_ptr ?
        wlmtk_workspace_get_activated_window(workspace_ptr) : NULL;
    if (NULL != window_ptr && wlmtk_window_is_fullscreen(window_ptr)) return;
    overview_ptr->hot_corner_armed = false;
    wlmaker_overview_set(overview_ptr, !overview_ptr->open);
}

#endif  // WLMAKER_HAVE_ZONES

/* == End of overview.c ==================================================== */
