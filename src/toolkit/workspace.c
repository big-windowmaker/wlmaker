/* ========================================================================= */
/**
 * @file workspace.c
 *
 * @copyright
 * Copyright (c) 2026 Philipp Kaeser (kaeser@gubbe.ch)
 * Copyright 2023 Google LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "workspace.h"

#include <libbase/libbase.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wayland-util.h>

#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/edges.h>
#undef WLR_USE_UNSTABLE

#include "container.h"
#include "fsm.h"
#include "input.h"
#include "test.h"  // IWYU pragma: keep
#include "tile.h"
#include "util.h"

/* == Declarations ========================================================= */

/** State of the workspace. */
struct _wlmtk_workspace_t {
    /** Container that holds the windows, ie. the window layer. */
    wlmtk_container_t         window_container;
    /** Original virtual method table. We're overwriting parts. */
    wlmtk_element_vmt_t       orig_window_super_element_vmt;
    /** Container that holds the fullscreen elements. Should have only one. */
    wlmtk_container_t         fullscreen_container;

    /** Link to the @ref wlmtk_desktop_t this workspace is attached to. */
    wlmtk_desktop_t           *desktop_ptr;
    /** An element of @ref wlmtk_desktop_t::workspaces. */
    bs_dllist_node_t          dlnode;

    /** Name of the workspace. */
    char                      *name_ptr;
    /** Index of this workspace. */
    int                       index;

    /** Current FSM state. */
    wlmtk_fsm_t               fsm;

    /** Whether this workspace is enabled, ie. can have activated windows. */
    bool                      enabled;
    /** See @ref wlmtk_workspace_shown. */
    bool                      shown;

    /** List of toplevel windows. Via @ref wlmtk_window_t::dlnode. */
    bs_dllist_t               windows;

    /** The activated window. */
    wlmtk_window_t           *activated_window_ptr;
    /** The most recent activated window, if none is activated now. */
    wlmtk_window_t           *formerly_activated_window_ptr;

    /** The grabbed window. */
    wlmtk_window_t           *grabbed_window_ptr;
    /** Motion X */
    int                       motion_x;
    /** Motion Y */
    int                       motion_y;
    /** Element's X position when initiating a move or resize. */
    int                       initial_x;
    /** Element's Y position when initiating a move or resize. */
    int                       initial_y;
    /** Window's width when initiazing the resize. */
    int                       initial_width;
    /** Window's height  when initiazing the resize. */
    int                       initial_height;
    /** Edges currently active for resizing: `enum wlr_edges`. */
    uint32_t                  resize_edges;
    /** Button whose release ends the move or resize (BTN_LEFT by default). */
    uint32_t                  release_button;
    /** Whether the grab is a move (signals @ref wlmtk_desktop_events_t). */
    bool                      moving;
    /** Whether an interactive resize is going on (for window_resize_end). */
    bool                      resizing;

    /** Top left X coordinate of workspace. */
    int                       x1;
    /** Top left Y coordinate of workspace. */
    int                       y1;
    /** Bottom right X coordinate of workspace. */
    int                       x2;
    /** Bottom right Y coordinate of workspace. */
    int                       y2;

    /** Window placement: Counter for stacking windows. OK to overflow. */
    uint32_t                  position_counter;

    /** Copy of the tile's style, for dimensions; */
    struct wlmtk_tile_style   tile_style;

    /** Listener for @ref wlmtk_element_events_t::pointer_leave. */
    struct wl_listener        element_pointer_leave_listener;
    /** Listener for @ref wlmtk_element_events_t::pointer_motion. */
    struct wl_listener        element_pointer_motion_listener;

    /** Output extents, holds @ref wlmtk_workspace_output_extents::avlnode. */
    bs_avltree_t              *output_tree_ptr;

    // Elements below not owned by wlmtk_workspace_t.
    /** Output layout. */
    struct wlr_output_layout *wlr_output_layout_ptr;
    /** The output the workspace is bound to. NULL: Spans all. */
    struct wlr_output         *wlr_output_ptr;
    /** Where that output was, or the one before. Empty if never bound. */
    struct wlr_box            output_box;
};

/** Stores output extents, for sizing fullscreen and maximized surfaces. */
struct wlmtk_workspace_output_extents {
    /** Tree node, see @ref wlmtk_workspace_t::output_tree_ptr. */
    bs_avltree_node_t         avlnode;
    /** The output the extents are stored for. */
    struct wlr_output         *wlr_output_ptr;
    /** The output's extents. Use for fullscreen windows. */
    struct wlr_box            extents;
    /**
     * Usable area, after computing exclusive layer panels. Use this for
     * maximized windows.
     */
    struct wlr_box            usable_area;
};

static void _wlmtk_workspace_window_element_destroy(wlmtk_element_t *element_ptr);
static void _wlmtk_workspace_window_element_get_dimensions(
    wlmtk_element_t *element_ptr,
    int *left_ptr,
    int *top_ptr,
    int *right_ptr,
    int *bottom_ptr);
static bool _wlmtk_workspace_window_element_pointer_accepts_motion(
    wlmtk_element_t *element_ptr,
    wlmtk_pointer_motion_event_t *motion_event_ptr);
static void _wlmtk_workspace_window_element_pointer_grab_cancel(
    wlmtk_element_t *element_ptr);
static bool _wlmtk_workspace_window_element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr);

static void _wlmtk_workspace_handle_element_pointer_leave(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmtk_workspace_handle_element_pointer_motion(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmtk_window_reposition_window(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr);
static bool _wlmtk_workspace_window_overlaps(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr);
static void _wlmtk_workspace_pointer_position(
    wlmtk_workspace_t *workspace_ptr,
    double *x_ptr,
    double *y_ptr);
static void _wlmtk_workspace_place_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr,
    const wlmtk_window_placement_hint_t *hint_ptr);
static struct wlr_box _wlmtk_workspace_usable_area(
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr);

/** Which window move signal to emit. */
enum {
    WLMTK_WS_MOVE_BEGIN, WLMTK_WS_MOVE_MOTION, WLMTK_WS_MOVE_END, WLMTK_WS_RESIZE_END
};
static void _wlmtk_workspace_emit_move(wlmtk_workspace_t *workspace_ptr, int which);
static bool pfsm_move_begin(wlmtk_fsm_t *fsm_ptr, void *ud_ptr);
static bool pfsm_move_motion(wlmtk_fsm_t *fsm_ptr, void *ud_ptr);
static bool pfsm_resize_begin(wlmtk_fsm_t *fsm_ptr, void *ud_ptr);
static bool pfsm_resize_motion(wlmtk_fsm_t *fsm_ptr, void *ud_ptr);
static bool pfsm_reset(wlmtk_fsm_t *fsm_ptr, void *ud_ptr);

struct wlmtk_workspace_output_extents *wlmtk_workspace_output_extents_create(
    struct wlr_output_layout *wlr_output_layout_ptr,
    struct wlr_output *wlr_output_ptr);
static int _wlmtk_workspace_output_extents_cmp(
    const bs_avltree_node_t *node_ptr,
    const void *key_ptr);
static void _wlmtk_workspace_output_extents_destroy(bs_avltree_node_t *node_ptr);

/* == Data ================================================================= */

/** States of the pointer FSM. */
typedef enum {
    PFSMS_PASSTHROUGH,
    PFSMS_MOVE,
    PFSMS_RESIZE
} pointer_state_t;

/** Events for the pointer FSM. */
typedef enum {
    PFSME_BEGIN_MOVE,
    PFSME_BEGIN_RESIZE,
    PFSME_RELEASED,
    PFSME_MOTION,
    PFSME_RESET,
} pointer_state_event_t;

/** Extensions to the workspace's super element's virtual methods. */
const wlmtk_element_vmt_t     workspace_window_element_vmt = {
    .destroy = _wlmtk_workspace_window_element_destroy,
    .get_dimensions = _wlmtk_workspace_window_element_get_dimensions,
    .pointer_accepts_motion = _wlmtk_workspace_window_element_pointer_accepts_motion,
    .pointer_grab_cancel = _wlmtk_workspace_window_element_pointer_grab_cancel,
    .pointer_button = _wlmtk_workspace_window_element_pointer_button,
};

/** Finite state machine definition for pointer events. */
static const wlmtk_fsm_transition_t pfsm_transitions[] = {
    { PFSMS_PASSTHROUGH, PFSME_BEGIN_MOVE, PFSMS_MOVE, pfsm_move_begin },
    { PFSMS_MOVE, PFSME_MOTION, PFSMS_MOVE, pfsm_move_motion },
    { PFSMS_MOVE, PFSME_RELEASED, PFSMS_PASSTHROUGH, pfsm_reset },
    { PFSMS_MOVE, PFSME_RESET, PFSMS_PASSTHROUGH, pfsm_reset },
    { PFSMS_PASSTHROUGH, PFSME_BEGIN_RESIZE, PFSMS_RESIZE, pfsm_resize_begin },
    { PFSMS_RESIZE, PFSME_MOTION, PFSMS_RESIZE, pfsm_resize_motion },
    { PFSMS_RESIZE, PFSME_RELEASED, PFSMS_PASSTHROUGH, pfsm_reset },
    { PFSMS_RESIZE, PFSME_RESET, PFSMS_PASSTHROUGH, pfsm_reset },
    WLMTK_FSM_TRANSITION_SENTINEL,
};

/** For window placement: Pixel distance between each stacked position. */
static const int _wlmtk_workspace_placement_step = 24;

static wlmtk_window_t *_wlmtk_workspace_topmost_visible_window(
    wlmtk_workspace_t *workspace_ptr);
static bool _wlmtk_workspace_release_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr);
static void _wlmtk_workspace_remove_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr);
static void _wlmtk_workspace_reactivate(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr);
static void _wlmtk_workspace_refocus_moved_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_container_t *container_ptr,
    wlmtk_window_t *window_ptr);
static void _wlmtk_workspace_stack_fullscreen_for(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr);

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmtk_workspace_t *wlmtk_workspace_create(
    struct wlr_output_layout *wlr_output_layout_ptr,
    const char *name_ptr,
    const struct wlmtk_tile_style *tile_style_ptr)
{
    wlmtk_workspace_t *workspace_ptr =
        logged_calloc(1, sizeof(wlmtk_workspace_t));
    if (NULL == workspace_ptr) return NULL;
    workspace_ptr->wlr_output_layout_ptr = wlr_output_layout_ptr;
    workspace_ptr->tile_style = *tile_style_ptr;
    workspace_ptr->name_ptr = logged_strdup(name_ptr);
    if (NULL == workspace_ptr->name_ptr) {
        wlmtk_workspace_destroy(workspace_ptr);
        return NULL;
    }

    if (!wlmtk_container_init(&workspace_ptr->window_container)) {
        wlmtk_workspace_destroy(workspace_ptr);
        return NULL;
    }
    workspace_ptr->orig_window_super_element_vmt = wlmtk_element_extend(
        &workspace_ptr->window_container.super_element,
        &workspace_window_element_vmt);
    wlmtk_util_connect_listener_signal(
        &workspace_ptr->window_container.super_element.events.pointer_leave,
        &workspace_ptr->element_pointer_leave_listener,
        _wlmtk_workspace_handle_element_pointer_leave);
    wlmtk_util_connect_listener_signal(
        &workspace_ptr->window_container.super_element.events.pointer_motion,
        &workspace_ptr->element_pointer_motion_listener,
        _wlmtk_workspace_handle_element_pointer_motion);

    if (!wlmtk_container_init(&workspace_ptr->fullscreen_container)) {
        wlmtk_workspace_destroy(workspace_ptr);
        return NULL;
    }

    workspace_ptr->output_tree_ptr = bs_avltree_create(
        _wlmtk_workspace_output_extents_cmp,
        _wlmtk_workspace_output_extents_destroy);
    if (NULL == workspace_ptr->output_tree_ptr) {
        wlmtk_workspace_destroy(workspace_ptr);
        return NULL;
    }

    wlmtk_fsm_init(&workspace_ptr->fsm, pfsm_transitions, PFSMS_PASSTHROUGH);

    wlmtk_workspace_refresh_output_layout(workspace_ptr);
    return workspace_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_destroy(wlmtk_workspace_t *ws_ptr)
{
    wlmtk_util_disconnect_listener(&ws_ptr->element_pointer_leave_listener);
    wlmtk_util_disconnect_listener(&ws_ptr->element_pointer_motion_listener);

    if (NULL != ws_ptr->output_tree_ptr) {
        bs_avltree_destroy(ws_ptr->output_tree_ptr);
        ws_ptr->output_tree_ptr = NULL;
    }

    BS_ASSERT(NULL ==
              ws_ptr->fullscreen_container.super_element.parent_container_ptr);
    wlmtk_container_fini(&ws_ptr->fullscreen_container);
    BS_ASSERT(NULL ==
              ws_ptr->window_container.super_element.parent_container_ptr);
    wlmtk_container_fini(&ws_ptr->window_container);

    if (NULL != ws_ptr->name_ptr) {
        free(ws_ptr->name_ptr);
        ws_ptr->name_ptr = NULL;
    }
    free(ws_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_set_details(
    wlmtk_workspace_t *workspace_ptr,
    int index)
{
    workspace_ptr->index = index;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_get_details(
    wlmtk_workspace_t *workspace_ptr,
    const char **name_ptr_ptr,
    int *index_ptr)
{
    *index_ptr = workspace_ptr->index;
    *name_ptr_ptr = workspace_ptr->name_ptr;
}

/* ------------------------------------------------------------------------- */
bool wlmtk_workspace_set_name(
    wlmtk_workspace_t *workspace_ptr,
    const char *name_ptr)
{
    char *new_name_ptr = logged_strdup(name_ptr);
    if (NULL == new_name_ptr) return false;
    free(workspace_ptr->name_ptr);
    workspace_ptr->name_ptr = new_name_ptr;
    return true;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_set_wlr_output(
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr)
{
    workspace_ptr->wlr_output_ptr = wlr_output_ptr;
    if (NULL == wlr_output_ptr) return;

    struct wlr_box from = workspace_ptr->output_box;
    struct wlr_box to;
    wlr_output_layout_get_box(
        workspace_ptr->wlr_output_layout_ptr, wlr_output_ptr, &to);
    if (wlr_box_empty(&to)) return;
    workspace_ptr->output_box = to;

    for (bs_dllist_node_t *dlnode_ptr = workspace_ptr->windows.head_ptr;
         NULL != dlnode_ptr;
         dlnode_ptr = dlnode_ptr->next_ptr) {
        wlmtk_workspace_shift_window(
            wlmtk_window_from_dlnode(dlnode_ptr), &from, &to);
    }
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_shift_window(
    wlmtk_window_t *window_ptr,
    const struct wlr_box *from_ptr,
    const struct wlr_box *to_ptr)
{
    wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(window_ptr);
    struct wlr_box box = wlmtk_window_get_bounding_box(window_ptr);
    double center_x = box.x + box.width / 2.0;
    double center_y = box.y + box.height / 2.0;
    if (!wlr_box_contains_point(to_ptr, center_x, center_y)) {
        int x = box.x, y = box.y;
        if (wlr_box_contains_point(from_ptr, center_x, center_y)) {
            x += to_ptr->x - from_ptr->x;
            y += to_ptr->y - from_ptr->y;
        }
        x = BS_MAX(
            to_ptr->x, BS_MIN(x, to_ptr->x + to_ptr->width - box.width));
        y = BS_MAX(
            to_ptr->y, BS_MIN(y, to_ptr->y + to_ptr->height - box.height));
        int element_x, element_y;
        wlmtk_element_get_position(
            wlmtk_window_element(window_ptr), &element_x, &element_y);
        wlmtk_workspace_set_window_position(
            workspace_ptr, window_ptr,
            element_x + x - box.x, element_y + y - box.y);
    }
    if (wlmtk_window_is_fullscreen(window_ptr) ||
        wlmtk_window_is_maximized(window_ptr)) {
        _wlmtk_window_reposition_window(
            wlmtk_dlnode_from_window(window_ptr), workspace_ptr);
    }
}

/* ------------------------------------------------------------------------- */
struct wlr_output *wlmtk_workspace_get_wlr_output(
    wlmtk_workspace_t *workspace_ptr)
{
    return workspace_ptr->wlr_output_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_set_shown(wlmtk_workspace_t *workspace_ptr, bool shown)
{
    workspace_ptr->shown = shown;
    wlmtk_element_set_visible(
        &workspace_ptr->window_container.super_element, shown);
    wlmtk_element_set_visible(
        &workspace_ptr->fullscreen_container.super_element, shown);
}

/* ------------------------------------------------------------------------- */
bool wlmtk_workspace_shown(wlmtk_workspace_t *workspace_ptr)
{
    return workspace_ptr->shown;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_refresh_output_layout(wlmtk_workspace_t *workspace_ptr)
{
    struct wlr_box extents;
    wlr_output_layout_get_box(
        workspace_ptr->wlr_output_layout_ptr, NULL, &extents);
    workspace_ptr->x1 = extents.x;
    workspace_ptr->y1 = extents.y;
    workspace_ptr->x2 = extents.x + extents.width;
    workspace_ptr->y2 = extents.y + extents.height;

    // Reset the extents entry for each output.
    bs_avltree_flush(workspace_ptr->output_tree_ptr);
    struct wlr_output_layout_output *wlr_output_layout_output_ptr;
    wl_list_for_each(
        wlr_output_layout_output_ptr,
        &workspace_ptr->wlr_output_layout_ptr->outputs,
        link) {

        struct wlmtk_workspace_output_extents *extents_ptr =
            wlmtk_workspace_output_extents_create(
                workspace_ptr->wlr_output_layout_ptr,
                wlr_output_layout_output_ptr->output);
        if (NULL != extents_ptr) {
            bs_avltree_insert(
                workspace_ptr->output_tree_ptr,
                extents_ptr->wlr_output_ptr,
                &extents_ptr->avlnode,
                true);
        }
    }

    bs_dllist_for_each(
        &workspace_ptr->windows,
        _wlmtk_window_reposition_window,
        workspace_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_set_maximize_extents(
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    const struct wlr_box *extents_ptr)
{
    struct wlmtk_workspace_output_extents *e = BS_CONTAINER_OF(
        bs_avltree_lookup(workspace_ptr->output_tree_ptr, wlr_output_ptr),
        struct wlmtk_workspace_output_extents,
        avlnode);
    if (NULL == e) {
        bs_log(BS_WARNING, "Workspace %p: wlr_output %p not found",
               workspace_ptr, wlr_output_ptr);
        return;
    }

    if (wlr_box_equal(&e->usable_area, extents_ptr)) return;

    e->usable_area = *extents_ptr;

    bs_dllist_for_each(
        &workspace_ptr->windows,
        _wlmtk_window_reposition_window,
        workspace_ptr);
}

/* ------------------------------------------------------------------------- */
struct wlr_box wlmtk_workspace_get_maximize_extents(
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr)
{
    struct wlmtk_workspace_output_extents *output_extents_ptr;
    if (NULL == wlr_output_ptr) {
        // Pick first output that was added to the layout.
        if (wl_list_empty(&workspace_ptr->wlr_output_layout_ptr->outputs)) {
            return (struct wlr_box){};
        }
        wlr_output_ptr = BS_CONTAINER_OF(
            workspace_ptr->wlr_output_layout_ptr->outputs.next,
            struct wlr_output_layout_output,
            link)->output;
    }

    output_extents_ptr = BS_CONTAINER_OF(
        bs_avltree_lookup(workspace_ptr->output_tree_ptr, wlr_output_ptr),
        struct wlmtk_workspace_output_extents,
        avlnode);
    if (NULL == output_extents_ptr) return (struct wlr_box){};

    return output_extents_ptr->usable_area;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_confine_within(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr)
{
    // Only act if the window belongs to this workspace.
    if (workspace_ptr != wlmtk_window_get_workspace(window_ptr)) return;

    struct wlr_box box = {
        .x = workspace_ptr->x1,
        .y = workspace_ptr->y1,
        .width = workspace_ptr->x2 - workspace_ptr->x1,
        .height = workspace_ptr->y2 - workspace_ptr->y1 };

    struct wlr_box elem_box = wlmtk_element_get_dimensions_box(
        wlmtk_window_element(window_ptr));
    int x, y;
    wlmtk_element_get_position(wlmtk_window_element(window_ptr), &x, &y);

    int max_x = x - elem_box.x + elem_box.width;
    if (max_x > box.width) x -= max_x - box.width;

    int max_y = y - elem_box.y + elem_box.height;
    if (max_y > box.height) y -= max_y - box.height;

    if (x < box.x) x = box.x;
    if (y < box.y) y = box.y;

    wlmtk_workspace_set_window_position(workspace_ptr, window_ptr, x, y);
}

/* ------------------------------------------------------------------------- */
struct wlr_output_layout *wlmtk_workspace_get_wlr_output_layout(
    wlmtk_workspace_t *workspace_ptr)
{
    return workspace_ptr->wlr_output_layout_ptr;
}

/* ------------------------------------------------------------------------- */
struct wlr_box wlmtk_workspace_get_fullscreen_extents(
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr)
{
    struct wlmtk_workspace_output_extents *output_extents_ptr;
    if (NULL == wlr_output_ptr) {
        // Pick first output that was added to the layout.
        if (wl_list_empty(&workspace_ptr->wlr_output_layout_ptr->outputs)) {
            return (struct wlr_box){};
        }
        wlr_output_ptr = BS_CONTAINER_OF(
            workspace_ptr->wlr_output_layout_ptr->outputs.next,
            struct wlr_output_layout_output,
            link)->output;
    }

    output_extents_ptr = BS_CONTAINER_OF(
        bs_avltree_lookup(workspace_ptr->output_tree_ptr, wlr_output_ptr),
        struct wlmtk_workspace_output_extents,
        avlnode);
    if (NULL == output_extents_ptr) return (struct wlr_box){};

    return output_extents_ptr->extents;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_enable(wlmtk_workspace_t *workspace_ptr, bool enabled)
{
    if (workspace_ptr->enabled == enabled) return;

    workspace_ptr->enabled = enabled;
    if (!enabled) {
        wlmtk_workspace_activate_window(workspace_ptr, NULL);
    } else {
        wlmtk_workspace_activate_window(
            workspace_ptr,
            workspace_ptr->formerly_activated_window_ptr);
    }
}

/* ------------------------------------------------------------------------- */
bool wlmtk_workspace_enabled(wlmtk_workspace_t *workspace_ptr)
{
    return workspace_ptr->enabled;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_map_window(wlmtk_workspace_t *workspace_ptr,
                                wlmtk_window_t *window_ptr)
{
    wlmtk_workspace_map_window_with_hint(workspace_ptr, window_ptr, NULL);
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_map_window_with_hint(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr,
    const wlmtk_window_placement_hint_t *hint_ptr)
{
    BS_ASSERT(NULL == wlmtk_window_get_workspace(window_ptr));

    _wlmtk_workspace_place_window(workspace_ptr, window_ptr, hint_ptr);

    wlmtk_element_set_visible(wlmtk_window_element(window_ptr), true);
    wlmtk_container_add_element(
        &workspace_ptr->window_container,
        wlmtk_window_element(window_ptr));
    bs_dllist_push_front(&workspace_ptr->windows,
                         wlmtk_dlnode_from_window(window_ptr));
    wlmtk_window_set_workspace(window_ptr, workspace_ptr);
    _wlmtk_workspace_reactivate(workspace_ptr, window_ptr);

    if (NULL != workspace_ptr->desktop_ptr) {
        wl_signal_emit(
            &wlmtk_desktop_events(workspace_ptr->desktop_ptr)->window_mapped,
            window_ptr);
    }
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_unmap_window(wlmtk_workspace_t *workspace_ptr,
                                   wlmtk_window_t *window_ptr)
{
    BS_ASSERT(workspace_ptr == wlmtk_window_get_workspace(window_ptr));

    bool need_activation = _wlmtk_workspace_release_window(
        workspace_ptr, window_ptr);
    wlmtk_element_set_visible(wlmtk_window_element(window_ptr), false);
    _wlmtk_workspace_remove_window(workspace_ptr, window_ptr);
    if (NULL != workspace_ptr->desktop_ptr) {
        wl_signal_emit(
            &wlmtk_desktop_events(workspace_ptr->desktop_ptr)->window_unmapped,
            window_ptr);
    }

    wlmtk_window_set_minimized(window_ptr, false);

    if (need_activation) {
        // FIXME: What about raising?
        _wlmtk_workspace_reactivate(
            workspace_ptr, _wlmtk_workspace_topmost_visible_window(workspace_ptr));
    }
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_transfer_window(
    wlmtk_window_t *window_ptr,
    wlmtk_workspace_t *to_ptr)
{
    wlmtk_workspace_t *from_ptr = wlmtk_window_get_workspace(window_ptr);
    if (from_ptr == to_ptr) return;

    bool need_activation = _wlmtk_workspace_release_window(
        from_ptr, window_ptr);
    _wlmtk_workspace_remove_window(from_ptr, window_ptr);

    wlmtk_container_add_element(
        &to_ptr->window_container, wlmtk_window_element(window_ptr));
    bs_dllist_push_front(
        &to_ptr->windows, wlmtk_dlnode_from_window(window_ptr));
    wlmtk_window_set_workspace(window_ptr, to_ptr);
    if (!wlmtk_window_is_minimized(window_ptr)) {
        _wlmtk_workspace_reactivate(to_ptr, window_ptr);
    }

    if (need_activation) {
        _wlmtk_workspace_reactivate(
            from_ptr, _wlmtk_workspace_topmost_visible_window(from_ptr));
    }

    if (NULL != to_ptr->desktop_ptr) {
        wl_signal_emit(
            &wlmtk_desktop_events(to_ptr->desktop_ptr)->window_transferred,
            window_ptr);
    }
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_send_window(
    wlmtk_window_t *window_ptr,
    wlmtk_workspace_t *to_ptr)
{
    struct wlr_output *from_output_ptr = wlmtk_window_get_wlr_output(
        window_ptr);
    wlmtk_workspace_transfer_window(window_ptr, to_ptr);
    if (NULL == from_output_ptr || NULL == to_ptr->wlr_output_ptr ||
        from_output_ptr == to_ptr->wlr_output_ptr) return;

    struct wlr_box from, to;
    wlr_output_layout_get_box(
        to_ptr->wlr_output_layout_ptr, from_output_ptr, &from);
    wlr_output_layout_get_box(
        to_ptr->wlr_output_layout_ptr, to_ptr->wlr_output_ptr, &to);
    wlmtk_workspace_shift_window(window_ptr, &from, &to);
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_set_window_position(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr,
    int x,
    int y)
{
    if (workspace_ptr != wlmtk_window_get_workspace(window_ptr)) return;
    wlmtk_element_set_position(wlmtk_window_element(window_ptr), x, y);
    wlmtk_window_position_changed(window_ptr);
}

/* ------------------------------------------------------------------------- */
bs_dllist_t *wlmtk_workspace_get_windows_dllist(
    wlmtk_workspace_t *workspace_ptr)
{
    return &workspace_ptr->windows;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_window_to_fullscreen(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr,
    bool fullscreen)
{
    BS_ASSERT(workspace_ptr == wlmtk_window_get_workspace(window_ptr));
    BS_ASSERT(fullscreen == wlmtk_window_is_fullscreen(window_ptr));

    if (fullscreen) {
        BS_ASSERT(
            bs_dllist_contains(
                &workspace_ptr->window_container.elements,
                wlmtk_dlnode_from_element(wlmtk_window_element(window_ptr))));

        // TODO(kaeser@gubbe.ch): Add a method to just reparent an element. The
        // current implementation will destroy, then re-create each of the
        // scene nodes.
        wlmtk_container_remove_element(
            &workspace_ptr->window_container,
            wlmtk_window_element(window_ptr));
        wlmtk_container_add_element(
            &workspace_ptr->fullscreen_container,
            wlmtk_window_element(window_ptr));
        _wlmtk_workspace_refocus_moved_window(
            workspace_ptr, &workspace_ptr->fullscreen_container, window_ptr);

    } else if (wlmtk_window_element(window_ptr)->parent_container_ptr ==
               &workspace_ptr->window_container) {
        // Fullscreen, but stacked with the other windows (another window is
        // activated): Already in the window container.
        wlmtk_workspace_raise_window(workspace_ptr, window_ptr);
        _wlmtk_workspace_reactivate(workspace_ptr, window_ptr);

    } else {
        BS_ASSERT(
            bs_dllist_contains(
                &workspace_ptr->fullscreen_container.elements,
                wlmtk_dlnode_from_element(wlmtk_window_element(window_ptr))));

        wlmtk_container_remove_element(
            &workspace_ptr->fullscreen_container,
            wlmtk_window_element(window_ptr));
        wlmtk_container_add_element(
            &workspace_ptr->window_container,
            wlmtk_window_element(window_ptr));
        _wlmtk_workspace_refocus_moved_window(
            workspace_ptr, &workspace_ptr->window_container, window_ptr);

        // The un-fullscreened window will come on top of the container. Also
        // reflect that in @ref wlmtk_workspace_t::windows.
        bs_dllist_remove(&workspace_ptr->windows,
                         wlmtk_dlnode_from_window(window_ptr));
        bs_dllist_push_front(&workspace_ptr->windows,
                             wlmtk_dlnode_from_window(window_ptr));
    }
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_begin_window_move(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr)
{
    BS_ASSERT(NULL != workspace_ptr);
    BS_ASSERT(workspace_ptr == wlmtk_window_get_workspace(window_ptr));
    wlmtk_fsm_event(&workspace_ptr->fsm, PFSME_BEGIN_MOVE, window_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_begin_window_resize(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr,
    uint32_t edges)
{
    BS_ASSERT(NULL != workspace_ptr);
    BS_ASSERT(workspace_ptr == wlmtk_window_get_workspace(window_ptr));
    workspace_ptr->resize_edges = edges;
    wlmtk_fsm_event(&workspace_ptr->fsm, PFSME_BEGIN_RESIZE, window_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_set_release_button(
    wlmtk_workspace_t *workspace_ptr,
    uint32_t button)
{
    workspace_ptr->release_button = button;
}

/* ------------------------------------------------------------------------- */
/** Acticates `window_ptr`. Will de-activate an earlier window. */
void wlmtk_workspace_activate_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr)
{
    // On another output than the current workspace: The focus goes there.
    if (NULL != window_ptr && !workspace_ptr->enabled &&
        workspace_ptr->shown && NULL != workspace_ptr->desktop_ptr &&
        !wlmtk_desktop_locked(workspace_ptr->desktop_ptr)) {
        wlmtk_desktop_switch_to_workspace(
            workspace_ptr->desktop_ptr, workspace_ptr);
    }

    // Nothing to do.
    if (workspace_ptr->activated_window_ptr == window_ptr) return;

    if (NULL != workspace_ptr->activated_window_ptr) {
        wlmtk_window_t *w_ptr = workspace_ptr->activated_window_ptr;
        workspace_ptr->formerly_activated_window_ptr =
            workspace_ptr->activated_window_ptr;
        workspace_ptr->activated_window_ptr = NULL;
        wlmtk_window_set_activated(w_ptr, false);
    }

    if (NULL != window_ptr) {
        if (workspace_ptr->enabled) {
            _wlmtk_workspace_stack_fullscreen_for(workspace_ptr, window_ptr);
            workspace_ptr->activated_window_ptr = window_ptr;
            wlmtk_window_set_activated(window_ptr, true);
        }
        workspace_ptr->formerly_activated_window_ptr = window_ptr;
    }
}

/* ------------------------------------------------------------------------- */
wlmtk_window_t *wlmtk_workspace_get_activated_window(
    wlmtk_workspace_t *workspace_ptr)
{
    return workspace_ptr->activated_window_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_activate_previous_window(
    wlmtk_workspace_t *workspace_ptr)
{
    bs_dllist_node_t *dlnode_ptr = NULL;
    if (NULL != workspace_ptr->activated_window_ptr) {
        dlnode_ptr = wlmtk_dlnode_from_window(
            workspace_ptr->activated_window_ptr);
        dlnode_ptr = dlnode_ptr->prev_ptr;
    }
    if (NULL == dlnode_ptr) {
        dlnode_ptr = workspace_ptr->windows.tail_ptr;
    }

    if (NULL == dlnode_ptr) return;

    wlmtk_workspace_activate_window(
        workspace_ptr, wlmtk_window_from_dlnode(dlnode_ptr));
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_activate_next_window(
    wlmtk_workspace_t *workspace_ptr)
{
    bs_dllist_node_t *dlnode_ptr = NULL;
    if (NULL != workspace_ptr->activated_window_ptr) {
        dlnode_ptr = wlmtk_dlnode_from_window(
            workspace_ptr->activated_window_ptr);
        dlnode_ptr = dlnode_ptr->next_ptr;
    }
    if (NULL == dlnode_ptr) {
        dlnode_ptr = workspace_ptr->windows.head_ptr;
    }

    if (NULL == dlnode_ptr) return;

    wlmtk_workspace_activate_window(
        workspace_ptr, wlmtk_window_from_dlnode(dlnode_ptr));
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_raise_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr)
{
    BS_ASSERT(workspace_ptr == wlmtk_window_get_workspace(window_ptr));

    // Raising a minimized window restores it.
    if (wlmtk_window_is_minimized(window_ptr)) {
        wlmtk_element_set_visible(wlmtk_window_element(window_ptr), true);
        wlmtk_window_set_minimized(window_ptr, false);
    }

    // No raising if this window isn't int the window container, eg. when
    // being full-screen.
    if (wlmtk_window_element(window_ptr)->parent_container_ptr !=
        &workspace_ptr->window_container) return;

    bs_dllist_remove(&workspace_ptr->windows,
                     wlmtk_dlnode_from_window(window_ptr));
    bs_dllist_push_front(&workspace_ptr->windows,
                         wlmtk_dlnode_from_window(window_ptr));
    wlmtk_container_raise_element_to_top(&workspace_ptr->window_container,
                                         wlmtk_window_element(window_ptr));
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_minimize_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr)
{
    BS_ASSERT(workspace_ptr == wlmtk_window_get_workspace(window_ptr));
    if (wlmtk_window_is_minimized(window_ptr)) return;

    if (workspace_ptr->grabbed_window_ptr == window_ptr) {
        wlmtk_fsm_event(&workspace_ptr->fsm, PFSME_RESET, NULL);
    }

    wlmtk_element_set_visible(wlmtk_window_element(window_ptr), false);
    wlmtk_window_set_minimized(window_ptr, true);

    if (workspace_ptr->activated_window_ptr == window_ptr) {
        wlmtk_workspace_activate_window(
            workspace_ptr,
            _wlmtk_workspace_topmost_visible_window(workspace_ptr));
    }
}

/* ------------------------------------------------------------------------- */
wlmtk_element_t *wlmtk_workspace_window_element(wlmtk_workspace_t *workspace_ptr)
{
    return &workspace_ptr->window_container.super_element;
}

/* ------------------------------------------------------------------------- */
wlmtk_element_t *wlmtk_workspace_fullscreen_element(
    wlmtk_workspace_t *workspace_ptr)
{
    return &workspace_ptr->fullscreen_container.super_element;
}

/* ------------------------------------------------------------------------- */
wlmtk_desktop_t *wlmtk_workspace_get_desktop(wlmtk_workspace_t *workspace_ptr)
{
    return workspace_ptr->desktop_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_workspace_set_desktop(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_desktop_t *desktop_ptr)
{
    workspace_ptr->desktop_ptr = desktop_ptr;
}

/* ------------------------------------------------------------------------- */
bs_dllist_node_t *wlmtk_dlnode_from_workspace(
    wlmtk_workspace_t *workspace_ptr)
{
    return &workspace_ptr->dlnode;
}

/* ------------------------------------------------------------------------- */
wlmtk_workspace_t *wlmtk_workspace_from_dlnode(
    bs_dllist_node_t *dlnode_ptr)
{
    if (NULL == dlnode_ptr) return NULL;
    return BS_CONTAINER_OF(dlnode_ptr, wlmtk_workspace_t, dlnode);
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/**
 * @return The topmost visible (ie. not minimized) window in the workspace's
 *     window container, or NULL if there is none.
 */
wlmtk_window_t *_wlmtk_workspace_topmost_visible_window(
    wlmtk_workspace_t *workspace_ptr)
{
    // The fullscreen container is above the window container.
    wlmtk_container_t *containers[] = {
        &workspace_ptr->fullscreen_container,
        &workspace_ptr->window_container
    };
    for (size_t i = 0; i < sizeof(containers) / sizeof(containers[0]); ++i) {
        for (bs_dllist_node_t *dlnode_ptr = containers[i]->elements.head_ptr;
             NULL != dlnode_ptr;
             dlnode_ptr = dlnode_ptr->next_ptr) {
            wlmtk_element_t *element_ptr =
                wlmtk_element_from_dlnode(dlnode_ptr);
            if (!element_ptr->visible) continue;
            return wlmtk_window_from_element(element_ptr);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/**
 * Ends what the workspace does with the window: Move or resize, activation.
 *
 * @return Whether another window should be activated instead.
 */
bool _wlmtk_workspace_release_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr)
{
    bool need_activation = false;

    if (workspace_ptr->grabbed_window_ptr == window_ptr) {
        wlmtk_fsm_event(&workspace_ptr->fsm, PFSME_RESET, NULL);
        BS_ASSERT(NULL == workspace_ptr->grabbed_window_ptr);
    }

    if (workspace_ptr->activated_window_ptr == window_ptr) {
        wlmtk_workspace_activate_window(workspace_ptr, NULL);
        need_activation = true;
    }
    if (workspace_ptr->formerly_activated_window_ptr == window_ptr) {
        workspace_ptr->formerly_activated_window_ptr = NULL;
        need_activation = true;
    }
    return need_activation;
}

/* ------------------------------------------------------------------------- */
/** Takes the window out of the workspace's container and list. */
void _wlmtk_workspace_remove_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr)
{
    // A fullscreen window is in the window container while another window
    // is activated (see @ref _wlmtk_workspace_stack_fullscreen_for).
    wlmtk_container_remove_element(
        wlmtk_window_element(window_ptr)->parent_container_ptr,
        wlmtk_window_element(window_ptr));
    bs_dllist_remove(&workspace_ptr->windows,
                     wlmtk_dlnode_from_window(window_ptr));
    wlmtk_window_set_workspace(window_ptr, NULL);
}

/* ------------------------------------------------------------------------- */
/**
 * Gives `window_ptr` the focus again, after it moved between the window and
 * the fullscreen container.
 *
 * Removing the element from its container drops the keyboard focus of the
 * containers above it, while the window and its surface stay activated. An
 * activated window only needs that focus chain re-established: De-activating
 * and re-activating it would tell the client that it lost the focus, and a
 * fullscreen game (SDL, Wine) minimizes itself when it loses the focus.
 *
 * @param workspace_ptr
 * @param container_ptr       The container `window_ptr` was just added to.
 * @param window_ptr
 */
void _wlmtk_workspace_refocus_moved_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_container_t *container_ptr,
    wlmtk_window_t *window_ptr)
{
    if (workspace_ptr->activated_window_ptr != window_ptr) {
        _wlmtk_workspace_reactivate(workspace_ptr, window_ptr);
        return;
    }
    wlmtk_container_set_keyboard_focus_element(
        container_ptr, wlmtk_window_element(window_ptr), true);
}

/* ------------------------------------------------------------------------- */
/**
 * Activates `window_ptr` after the workspace's windows changed, without
 * taking the focus from the current workspace.
 *
 * @ref wlmtk_workspace_activate_window switches to a disabled workspace that
 * is shown on another output: right for the user's click, wrong for a window
 * mapped, closed, moved or made fullscreen there. A disabled workspace only
 * notes `window_ptr`, for when it is enabled.
 *
 * @param workspace_ptr
 * @param window_ptr          May be NULL.
 */
void _wlmtk_workspace_reactivate(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr)
{
    if (workspace_ptr->enabled) {
        wlmtk_workspace_activate_window(workspace_ptr, window_ptr);
    } else {
        workspace_ptr->formerly_activated_window_ptr = window_ptr;
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Stacks the fullscreen windows for activating `window_ptr`.
 *
 * A fullscreen window is above the other windows (and the Dock, Clip and
 * panels) only while it is activated (EWMH). A window that gets activated
 * over it -- a game or a launcher started from Steam's Big Picture, a dialog
 * -- would otherwise have the keyboard focus, but stay hidden behind it.
 *
 * If `window_ptr` is fullscreen: Brings it back to the fullscreen container.
 * Otherwise, each fullscreen window overlapping it moves to the window
 * container, right below `window_ptr`. Call before activating `window_ptr`.
 *
 * @param workspace_ptr
 * @param window_ptr
 */
void _wlmtk_workspace_stack_fullscreen_for(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr)
{
    wlmtk_element_t *element_ptr = wlmtk_window_element(window_ptr);
    if (wlmtk_window_is_fullscreen(window_ptr)) {
        if (element_ptr->parent_container_ptr !=
            &workspace_ptr->window_container) return;
        wlmtk_container_remove_element(
            &workspace_ptr->window_container, element_ptr);
        wlmtk_container_add_element(
            &workspace_ptr->fullscreen_container, element_ptr);
        bs_dllist_remove(&workspace_ptr->windows,
                         wlmtk_dlnode_from_window(window_ptr));
        bs_dllist_push_front(&workspace_ptr->windows,
                             wlmtk_dlnode_from_window(window_ptr));
        return;
    }
    if (element_ptr->parent_container_ptr !=
        &workspace_ptr->window_container) return;

    struct wlr_box box = wlmtk_window_get_bounding_box(window_ptr);
    // Each one below the previous one moved: They keep their order.
    wlmtk_window_t *above_ptr = window_ptr;
    bs_dllist_node_t *dlnode_ptr =
        workspace_ptr->fullscreen_container.elements.head_ptr;
    while (NULL != dlnode_ptr) {
        wlmtk_element_t *fs_element_ptr = wlmtk_element_from_dlnode(dlnode_ptr);
        dlnode_ptr = dlnode_ptr->next_ptr;
        wlmtk_window_t *fs_window_ptr = wlmtk_window_from_element(
            fs_element_ptr);
        struct wlr_box fs_box = wlmtk_window_get_bounding_box(fs_window_ptr);
        struct wlr_box intersection;
        if (!wlr_box_intersection(&intersection, &box, &fs_box)) continue;

        // Right below `above_ptr`: Atop the element below it, if any.
        bs_dllist_node_t *below_ptr = wlmtk_dlnode_from_element(
            wlmtk_window_element(above_ptr))->next_ptr;
        wlmtk_container_remove_element(
            &workspace_ptr->fullscreen_container, fs_element_ptr);
        wlmtk_container_add_element_atop(
            &workspace_ptr->window_container,
            NULL != below_ptr ? wlmtk_element_from_dlnode(below_ptr) : NULL,
            fs_element_ptr);

        // Also right after `above_ptr` in @ref wlmtk_workspace_t::windows.
        bs_dllist_node_t *fs_win_dlnode_ptr =
            wlmtk_dlnode_from_window(fs_window_ptr);
        bs_dllist_remove(&workspace_ptr->windows, fs_win_dlnode_ptr);
        bs_dllist_node_t *after_ptr =
            wlmtk_dlnode_from_window(above_ptr)->next_ptr;
        if (NULL != after_ptr) {
            bs_dllist_insert_node_before(
                &workspace_ptr->windows, after_ptr, fs_win_dlnode_ptr);
        } else {
            bs_dllist_push_back(&workspace_ptr->windows, fs_win_dlnode_ptr);
        }
        above_ptr = fs_window_ptr;
    }
}

/* ------------------------------------------------------------------------- */
/** Virtual destructor, wraps to our dtor. */
void _wlmtk_workspace_window_element_destroy(wlmtk_element_t *element_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_workspace_t, window_container.super_element);
    wlmtk_workspace_destroy(workspace_ptr);
}

/* ------------------------------------------------------------------------- */
/** Returns the workspace area. */
void _wlmtk_workspace_window_element_get_dimensions(
    wlmtk_element_t *element_ptr,
    int *left_ptr,
    int *top_ptr,
    int *right_ptr,
    int *bottom_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_workspace_t, window_container.super_element);

    if (NULL != left_ptr) *left_ptr = workspace_ptr->x1;
    if (NULL != top_ptr) *top_ptr = workspace_ptr->y1;
    if (NULL != right_ptr) *right_ptr = workspace_ptr->x2;
    if (NULL != bottom_ptr) *bottom_ptr = workspace_ptr->y2;
}

/* ------------------------------------------------------------------------- */
/**
 * Whether pointer motion is accepted to the workspace.
 *
 * If there is an ongoing move or resize operation, the workspace will grab
 * the pointer, and respond `true` to all calls, until the move or resize
 * resets.
 *
 * @param element_ptr
 * @param motion_event_ptr
 *
 * @return Whether a pointer motion is accepted.
 */
bool _wlmtk_workspace_window_element_pointer_accepts_motion(
    wlmtk_element_t *element_ptr,
    wlmtk_pointer_motion_event_t *motion_event_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_workspace_t, window_container.super_element);

    if (NULL != workspace_ptr->grabbed_window_ptr) return true;
    return workspace_ptr->orig_window_super_element_vmt.pointer_accepts_motion(
        element_ptr, motion_event_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Grab cancelled: Reset motion or resize operation, and cancel the grab of
 * the window holding it (eg. an open right-click menu).
 *
 * @param element_ptr
 */
void _wlmtk_workspace_window_element_pointer_grab_cancel(
    wlmtk_element_t *element_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_workspace_t, window_container.super_element);
    wlmtk_fsm_event(&workspace_ptr->fsm, PFSME_RESET, NULL);
    workspace_ptr->orig_window_super_element_vmt.pointer_grab_cancel(
        element_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Extends wlmtk_container_t::pointer_button.
 *
 * @param element_ptr
 * @param button_event_ptr
 *
 * @return Whether the button event was consumed.
 */
bool _wlmtk_workspace_window_element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_workspace_t, window_container.super_element);

    // TODO(kaeser@gubbe.ch): We should retract as to which event had triggered
    // the move, and then figure out the exit condition (button up? key? ...)
    // from there.
    // See xdg_toplevel::move doc at https://wayland.app/protocols/xdg-shell.
    // The button that began it ends it: the left one by default, the right
    // one for a resize begun by the window's drag modifier (Ctrl+Alt).
    uint32_t release = 0 != workspace_ptr->release_button ?
        workspace_ptr->release_button : BTN_LEFT;
    if (button_event_ptr->button == release &&
        button_event_ptr->type == WLMTK_BUTTON_UP) {
        wlmtk_fsm_event(&workspace_ptr->fsm, PFSME_RELEASED, NULL);
    }

    return workspace_ptr->orig_window_super_element_vmt.pointer_button(
        element_ptr, button_event_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_element_events_t::pointer_leave. Reset state machine. */
void _wlmtk_workspace_handle_element_pointer_leave(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_workspace_t, element_pointer_leave_listener);
    wlmtk_fsm_event(&workspace_ptr->fsm, PFSME_RESET, NULL);
}

/* ------------------------------------------------------------------------- */
/** @ref wlmtk_element_events_t::pointer_motion. Feeds into state machine. */
void _wlmtk_workspace_handle_element_pointer_motion(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_workspace_t, element_pointer_motion_listener);
    wlmtk_fsm_event(&workspace_ptr->fsm, PFSME_MOTION, NULL);
}

/* ------------------------------------------------------------------------- */
/** Repositions the window. To be called when output layout changes. */
void _wlmtk_window_reposition_window(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr)
{
    wlmtk_window_t *window_ptr = wlmtk_window_from_dlnode(dlnode_ptr);
    wlmtk_workspace_t *workspace_ptr = ud_ptr;

    // No re-positioning if extents are zero.
    if (workspace_ptr->x1 >= workspace_ptr->x2 ||
        workspace_ptr->y1 >= workspace_ptr->y2) {
        return;
    }

    // Fullscreen window? Re-position it. We commit right away, to re-position
    // the element.
    if (wlmtk_window_is_fullscreen(window_ptr)) {
        wlmtk_window_request_fullscreen(window_ptr, true);
        struct wlr_box fsbox = wlmtk_workspace_get_fullscreen_extents(
            workspace_ptr,
            wlmtk_window_get_wlr_output(window_ptr));
        wlmtk_workspace_set_window_position(
            workspace_ptr, window_ptr, fsbox.x, fsbox.y);
        return;
    }

    // Maximized window? Re-request maximized, will polll the size.
    if (wlmtk_window_is_maximized(window_ptr)) {
        wlmtk_window_request_maximized(window_ptr, true);
        struct wlr_box box = wlmtk_workspace_get_maximize_extents(
            workspace_ptr,
            wlmtk_window_get_wlr_output(window_ptr));
        wlmtk_workspace_set_window_position(
            workspace_ptr, window_ptr, box.x, box.y);
        return;
    }

    // Otherwise: See if the window dimensions (still) intersect. If yes: OK.
    struct wlr_box wbox = wlmtk_window_get_bounding_box(window_ptr);
    if (wlr_output_layout_intersects(
            workspace_ptr->wlr_output_layout_ptr, NULL, &wbox)) return;

    // Otherwise: Re-position.
    double closest_x, closest_y;
    wlr_output_layout_closest_point(
        workspace_ptr->wlr_output_layout_ptr,
        NULL,  // reference.
        wbox.x + wbox.width / 2.0, wbox.y + wbox.height / 2.0,
        &closest_x, &closest_y);

    // May return NULL, but that's handled by wlr_output_layout_get_box().
    struct wlr_output *closest_wlr_output_ptr = wlr_output_layout_output_at(
        workspace_ptr->wlr_output_layout_ptr, closest_x, closest_y);
    struct wlr_box output_box;
    wlr_output_layout_get_box(
        workspace_ptr->wlr_output_layout_ptr,
        closest_wlr_output_ptr,
        &output_box);
    if (wlr_box_empty(&output_box)) {
        bs_log(BS_WARNING, "No nearby output found to re-position window %p",
               window_ptr);
        return;
    }

    wlmtk_workspace_set_window_position(
        workspace_ptr, window_ptr, output_box.x, output_box.y);
    wlmtk_window_request_size(window_ptr, &wbox);
}

/* ------------------------------------------------------------------------- */
/** Iterator for `bs_dllist_any`: Does window at `dlnode_ptr` overlap? */
bool _wlmtk_workspace_window_overlaps(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr)
{
    struct wlr_box *window_box_ptr = ud_ptr;

    wlmtk_window_t *iter_window_ptr = wlmtk_window_from_dlnode(dlnode_ptr);
    struct wlr_box iter_box = wlmtk_window_get_bounding_box(iter_window_ptr);

    struct wlr_box intersection_box;
    return wlr_box_intersection(&intersection_box, window_box_ptr, &iter_box);
}

/* ------------------------------------------------------------------------- */
/**
 * Returns the area usable for windows on `wlr_output_ptr`: The maximization
 * extents, or the output's box before the first layout.
 */
struct wlr_box _wlmtk_workspace_usable_area(
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr)
{
    // The desktop's layout keeps it up to date: Output extents minus the
    // exclusive zones of panels in all layers.
    struct wlr_box box = wlmtk_workspace_get_maximize_extents(
        workspace_ptr, wlr_output_ptr);
    if (!wlr_box_empty(&box)) return box;
    if (NULL == wlr_output_ptr) {
        if (wl_list_empty(&workspace_ptr->wlr_output_layout_ptr->outputs)) {
            return box;
        }
        struct wlr_output_layout_output *wolo_ptr = BS_CONTAINER_OF(
            workspace_ptr->wlr_output_layout_ptr->outputs.next,
            struct wlr_output_layout_output, link);
        wlr_output_ptr = wolo_ptr->output;
    }
    wlr_output_layout_get_box(
        workspace_ptr->wlr_output_layout_ptr, wlr_output_ptr, &box);
    return box;
}

/* ------------------------------------------------------------------------- */
/** Iterator: Whether the window at `dlnode_ptr` has its top-left at `ud_ptr`. */
static bool _wlmtk_workspace_window_at(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr)
{
    wlmtk_window_t *window_ptr = wlmtk_window_from_dlnode(dlnode_ptr);
    struct wlr_box *pos_ptr = ud_ptr;
    if (!wlmtk_window_element(window_ptr)->visible) return false;
    struct wlr_box box = wlmtk_window_get_bounding_box(window_ptr);
    return box.x == pos_ptr->x && box.y == pos_ptr->y;
}

/* ------------------------------------------------------------------------- */
/**
 * Smart placement: Looks for a spot in the usable area where the window does
 * not overlap others, scanning row by row in steps of the window's size. If
 * none is found, stacks windows at @ref _wlmtk_workspace_placement_step
 * pixels apart.
 *
 * @param workspace_ptr
 * @param usable_ptr
 * @param wbox                The window's bounding box. Position is updated.
 *
 * @return The top-left position for the bounding box.
 */
static struct wlr_box _wlmtk_workspace_place_smart(
    wlmtk_workspace_t *workspace_ptr,
    const struct wlr_box *usable_ptr,
    struct wlr_box wbox)
{
    for (wbox.y = usable_ptr->y;
         wbox.y + wbox.height <= usable_ptr->y + usable_ptr->height;
         wbox.y += wbox.height) {
        for (wbox.x = usable_ptr->x;
             wbox.x + wbox.width <= usable_ptr->x + usable_ptr->width;
             wbox.x += wbox.width) {
            if (!bs_dllist_any(&workspace_ptr->windows,
                               _wlmtk_workspace_window_overlaps,
                               &wbox)) return wbox;
        }
    }

    const unsigned n = _wlmtk_workspace_placement_step;
    unsigned max_steps = BS_MAX(
        1u, BS_MIN(usable_ptr->width / n - 2, usable_ptr->height / n - 2));
    unsigned steps = workspace_ptr->position_counter++ % max_steps + 1;
    wbox.x = usable_ptr->x + steps * n;
    wbox.y = usable_ptr->y + steps * n;
    return wbox;
}

/* ------------------------------------------------------------------------- */
/**
 * Where the pointer is, in layout coordinates, for placing a new window.
 *
 * The window container only learns pointer motion while no element above it
 * takes the pointer: Over the Dock, the Clip, a panel, a menu or a fullscreen
 * window, its last motion is stale -- possibly on another output, or never
 * set (NAN), which places new windows on the first output. The desktop is
 * the root element and sees every motion, in layout coordinates.
 *
 * @param workspace_ptr
 * @param x_ptr
 * @param y_ptr
 */
void _wlmtk_workspace_pointer_position(wlmtk_workspace_t *workspace_ptr,
                                       double *x_ptr, double *y_ptr)
{
    const wlmtk_pointer_motion_event_t *mev_ptr =
        &workspace_ptr->window_container.super_element.last_pointer_motion_event;
    if (NULL != workspace_ptr->desktop_ptr) {
        const wlmtk_pointer_motion_event_t *dmev_ptr =
            &wlmtk_desktop_element(
                workspace_ptr->desktop_ptr)->last_pointer_motion_event;
        if (isfinite(dmev_ptr->x) && isfinite(dmev_ptr->y)) mev_ptr = dmev_ptr;
    }
    *x_ptr = mev_ptr->x;
    *y_ptr = mev_ptr->y;
}

/* ------------------------------------------------------------------------- */
/**
 * Window placement: Sets the initial position of a window being mapped.
 *
 * A window is placed only once: When mapped again (eg. moved to another
 * workspace), it keeps its position, just confined to the workspace.
 *
 * The window goes to the requested position (eg. X11 clients' geometry), or
 * is centered on its parent (for transients), or is placed according to the
 * desktop's policy (@ref wlmtk_window_placement_t): Centered in the usable
 * area of the output under the pointer -- cascaded, if exactly covering
 * another window -- or 'smart'. The area usable for windows excludes the
 * exclusive zones of panels, and the window is kept within (if it is larger,
 * at the top-left), so the title bar is always reachable.
 *
 * @param workspace_ptr
 * @param window_ptr
 * @param hint_ptr            May be NULL.
 */
void _wlmtk_workspace_place_window(wlmtk_workspace_t *workspace_ptr,
                                   wlmtk_window_t *window_ptr,
                                   const wlmtk_window_placement_hint_t *hint_ptr)
{
    if (wlmtk_window_is_placed(window_ptr)) {
        wlmtk_workspace_confine_within(workspace_ptr, window_ptr);
        return;
    }
    struct wlr_box wbox = wlmtk_window_get_bounding_box(window_ptr);
    if (0 >= wbox.width || 0 >= wbox.height) {
        wlmtk_workspace_confine_within(workspace_ptr, window_ptr);
        return;
    }
    wlmtk_window_set_placed(window_ptr);

    // Offset of the bounding box from the element's position.
    int ex, ey;
    wlmtk_element_get_position(wlmtk_window_element(window_ptr), &ex, &ey);
    int dx = wbox.x - ex, dy = wbox.y - ey;

    // The output: Of the workspace, the parent, the requested position, or the
    // pointer.
    double px, py;
    _wlmtk_workspace_pointer_position(workspace_ptr, &px, &py);
    struct wlr_box parent_box = {};
    if (NULL != hint_ptr && NULL != hint_ptr->parent_ptr) {
        parent_box = wlmtk_window_get_bounding_box(hint_ptr->parent_ptr);
        px = parent_box.x + parent_box.width / 2;
        py = parent_box.y + parent_box.height / 2;
    } else if (NULL != hint_ptr && hint_ptr->has_position) {
        px = hint_ptr->x;
        py = hint_ptr->y;
    }
    struct wlr_output *wlr_output_ptr = workspace_ptr->wlr_output_ptr;
    if (NULL == wlr_output_ptr) {
        wlr_output_ptr = wlr_output_layout_output_at(
            workspace_ptr->wlr_output_layout_ptr, px, py);
    }
    struct wlr_box usable = _wlmtk_workspace_usable_area(
        workspace_ptr, wlr_output_ptr);
    if (wlr_box_empty(&usable)) return;

    wlmtk_window_placement_t policy = WLMTK_WINDOW_PLACEMENT_SMART;
    if (NULL != workspace_ptr->desktop_ptr) {
        policy = wlmtk_desktop_get_window_placement(workspace_ptr->desktop_ptr);
    }

    if (NULL != hint_ptr && NULL != hint_ptr->parent_ptr) {
        wbox.x = parent_box.x + (parent_box.width - wbox.width) / 2;
        wbox.y = parent_box.y + (parent_box.height - wbox.height) / 2;
    } else if (NULL != hint_ptr && hint_ptr->has_position) {
        wbox.x = hint_ptr->x;
        wbox.y = hint_ptr->y;
    } else if (WLMTK_WINDOW_PLACEMENT_CENTER == policy) {
        wbox.x = usable.x + (usable.width - wbox.width) / 2;
        wbox.y = usable.y + (usable.height - wbox.height) / 2;
        // Cascade, rather than exactly covering another window.
        for (int i = 0;
             i < 32 && bs_dllist_any(&workspace_ptr->windows,
                                     _wlmtk_workspace_window_at, &wbox);
             ++i) {
            wbox.x += _wlmtk_workspace_placement_step;
            wbox.y += _wlmtk_workspace_placement_step;
        }
    } else {
        wbox = _wlmtk_workspace_place_smart(workspace_ptr, &usable, wbox);
    }

    // Keep it within the usable area. If larger, align at the top-left.
    if (NULL == hint_ptr || !hint_ptr->has_position || !hint_ptr->exact) {
        wbox.x = BS_MAX(usable.x, BS_MIN(wbox.x, usable.x + usable.width - wbox.width));
        wbox.y = BS_MAX(usable.y, BS_MIN(wbox.y, usable.y + usable.height - wbox.height));
    }

    wlmtk_element_set_position(
        wlmtk_window_element(window_ptr), wbox.x - dx, wbox.y - dy);
    wlmtk_window_position_changed(window_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Emits one of the window move signals of the desktop, if attached to one:
 * Lets window organizers (eg. zones) follow an interactive move.
 */
void _wlmtk_workspace_emit_move(wlmtk_workspace_t *workspace_ptr, int which)
{
    if (NULL == workspace_ptr->desktop_ptr ||
        NULL == workspace_ptr->grabbed_window_ptr) return;
    wlmtk_window_move_event_t ev = {
        .window_ptr = workspace_ptr->grabbed_window_ptr,
        .x = workspace_ptr->window_container.super_element.last_pointer_motion_event.x,
        .y = workspace_ptr->window_container.super_element.last_pointer_motion_event.y,
    };
    wlmtk_desktop_events_t *e = wlmtk_desktop_events(workspace_ptr->desktop_ptr);
    struct wl_signal *s = which == WLMTK_WS_MOVE_BEGIN ? &e->window_move_begin :
        which == WLMTK_WS_MOVE_MOTION ? &e->window_move_motion :
        which == WLMTK_WS_RESIZE_END ? &e->window_resize_end : &e->window_move_end;
    wl_signal_emit(s, &ev);
}

/* ------------------------------------------------------------------------- */
/** Initiates a move. */
bool pfsm_move_begin(wlmtk_fsm_t *fsm_ptr, void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        fsm_ptr, wlmtk_workspace_t, fsm);

    workspace_ptr->grabbed_window_ptr = ud_ptr;
    workspace_ptr->motion_x =
        workspace_ptr->window_container.super_element.last_pointer_motion_event.x;
    workspace_ptr->motion_y =
        workspace_ptr->window_container.super_element.last_pointer_motion_event.y;

    wlmtk_element_get_position(
        wlmtk_window_element(workspace_ptr->grabbed_window_ptr),
        &workspace_ptr->initial_x,
        &workspace_ptr->initial_y);

    workspace_ptr->moving = true;
    _wlmtk_workspace_emit_move(workspace_ptr, WLMTK_WS_MOVE_BEGIN);

    // TODO(kaeser@gubbe.ch): When in move mode, set (and keep) a corresponding
    // cursor image.

    wlmtk_element_t *e = wlmtk_workspace_window_element(workspace_ptr);
    if (NULL != e->parent_container_ptr) {
        wlmtk_container_pointer_grab(e->parent_container_ptr, e);
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/** Handles motion during a move. */
bool pfsm_move_motion(wlmtk_fsm_t *fsm_ptr, __UNUSED__ void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        fsm_ptr, wlmtk_workspace_t, fsm);

    double rel_x =
        workspace_ptr->window_container.super_element.last_pointer_motion_event.x -
        workspace_ptr->motion_x;
    double rel_y =
        workspace_ptr->window_container.super_element.last_pointer_motion_event.y -
        workspace_ptr->motion_y;

    wlmtk_workspace_set_window_position(
        workspace_ptr,
        workspace_ptr->grabbed_window_ptr,
        workspace_ptr->initial_x + rel_x,
        workspace_ptr->initial_y + rel_y);

    _wlmtk_workspace_emit_move(workspace_ptr, WLMTK_WS_MOVE_MOTION);
    return true;
}

/* ------------------------------------------------------------------------- */
/** Initiates a resize. */
bool pfsm_resize_begin(wlmtk_fsm_t *fsm_ptr, void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        fsm_ptr, wlmtk_workspace_t, fsm);

    workspace_ptr->grabbed_window_ptr = ud_ptr;
    workspace_ptr->motion_x =
        workspace_ptr->window_container.super_element.last_pointer_motion_event.x;
    workspace_ptr->motion_y =
        workspace_ptr->window_container.super_element.last_pointer_motion_event.y;

    wlmtk_element_get_position(
        wlmtk_window_element(workspace_ptr->grabbed_window_ptr),
        &workspace_ptr->initial_x,
        &workspace_ptr->initial_y);

    struct wlr_box box = wlmtk_window_get_size(
        workspace_ptr->grabbed_window_ptr);
    workspace_ptr->initial_width = box.width;
    workspace_ptr->initial_height = box.height;

    wlmtk_window_set_resize_edges(
        workspace_ptr->grabbed_window_ptr,
        workspace_ptr->resize_edges);

    wlmtk_element_t *e = wlmtk_workspace_window_element(workspace_ptr);
    if (NULL != e->parent_container_ptr) {
        wlmtk_container_pointer_grab(e->parent_container_ptr, e);
    }
    workspace_ptr->resizing = true;
    return true;
}

/* ------------------------------------------------------------------------- */
/** Handles motion during a resize. */
bool pfsm_resize_motion(wlmtk_fsm_t *fsm_ptr, __UNUSED__ void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        fsm_ptr, wlmtk_workspace_t, fsm);

    double rel_x =
        workspace_ptr->window_container.super_element.last_pointer_motion_event.x -
        workspace_ptr->motion_x;
    double rel_y =
        workspace_ptr->window_container.super_element.last_pointer_motion_event.y -
        workspace_ptr->motion_y;

    // Update new boundaries by the relative movement.
    int top = workspace_ptr->initial_y;
    int bottom = workspace_ptr->initial_y + workspace_ptr->initial_height;
    if (workspace_ptr->resize_edges & WLR_EDGE_TOP) {
        top += rel_y;
        if (top >= bottom) top = bottom - 1;
    } else if (workspace_ptr->resize_edges & WLR_EDGE_BOTTOM) {
        bottom += rel_y;
        if (bottom <= top) bottom = top + 1;
    }

    int left = workspace_ptr->initial_x;
    int right = workspace_ptr->initial_x + workspace_ptr->initial_width;
    if (workspace_ptr->resize_edges & WLR_EDGE_LEFT) {
        left += rel_x;
        if (left >= right) left = right - 1 ;
    } else if (workspace_ptr->resize_edges & WLR_EDGE_RIGHT) {
        right += rel_x;
        if (right <= left) right = left + 1;
    }

    struct wlr_box box = {
        .width = right - left, .height = bottom - top
    };
    wlmtk_window_request_size(
        workspace_ptr->grabbed_window_ptr, &box);
    return true;
}

/* ------------------------------------------------------------------------- */
/** Resets the state machine. */
bool pfsm_reset(wlmtk_fsm_t *fsm_ptr, __UNUSED__ void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = BS_CONTAINER_OF(
        fsm_ptr, wlmtk_workspace_t, fsm);

    wlmtk_window_set_resize_edges(workspace_ptr->grabbed_window_ptr, 0);
    workspace_ptr->release_button = BTN_LEFT;

    if (workspace_ptr->moving) {
        _wlmtk_workspace_emit_move(workspace_ptr, WLMTK_WS_MOVE_END);
        workspace_ptr->moving = false;
    }
    if (workspace_ptr->resizing) {
        _wlmtk_workspace_emit_move(workspace_ptr, WLMTK_WS_RESIZE_END);
        workspace_ptr->resizing = false;
    }
    workspace_ptr->grabbed_window_ptr = NULL;
    wlmtk_element_t *e = wlmtk_workspace_window_element(workspace_ptr);
    if (NULL != e->parent_container_ptr) {
        wlmtk_container_pointer_grab_release(e->parent_container_ptr, e);
    }
    return true;
}


/* ------------------------------------------------------------------------- */
/** Creates output extents information. */
struct wlmtk_workspace_output_extents *wlmtk_workspace_output_extents_create(
    struct wlr_output_layout *wlr_output_layout_ptr,
    struct wlr_output *wlr_output_ptr)
{
    struct wlmtk_workspace_output_extents *e = logged_calloc(1, sizeof(*e));
    if (NULL == e) return NULL;
    e->wlr_output_ptr = wlr_output_ptr;

    // Get extents for fullscreen. Also store this as usable; this will be
    // overridden by @ref wlmtk_workspace_set_maximize_extents.
    wlr_output_layout_get_box(
        wlr_output_layout_ptr,
        wlr_output_ptr,
        &e->extents);
    e->usable_area = e->extents;
    return e;
}

/* ------------------------------------------------------------------------- */
/** Comparator, using @ref wlmtk_workspace_output_extents::wlr_output_ptr. */
int _wlmtk_workspace_output_extents_cmp(
    const bs_avltree_node_t *node_ptr,
    const void *key_ptr)
{
    struct wlmtk_workspace_output_extents *e = BS_CONTAINER_OF(
        node_ptr, struct wlmtk_workspace_output_extents, avlnode);
    return bs_avltree_cmp_ptr(e->wlr_output_ptr, key_ptr);
}

/* ------------------------------------------------------------------------- */
/** Destroys the output extents structure. */
void _wlmtk_workspace_output_extents_destroy(bs_avltree_node_t *node_ptr)
{
    struct wlmtk_workspace_output_extents *e = BS_CONTAINER_OF(
        node_ptr, struct wlmtk_workspace_output_extents, avlnode);
    e->wlr_output_ptr = NULL;
    e->extents = (struct wlr_box){};
    e->usable_area = (struct wlr_box){};
    free(e);
}

/* == Unit tests =========================================================== */

static void test_create_destroy(bs_test_t *test_ptr);
static void test_map_unmap(bs_test_t *test_ptr);
static void test_transfer(bs_test_t *test_ptr);
static void test_move(bs_test_t *test_ptr);
static void test_unmap_during_move(bs_test_t *test_ptr);
static void test_grab_cancel(bs_test_t *test_ptr);
static void test_resize(bs_test_t *test_ptr);
static void test_enable(bs_test_t *test_ptr);
static void test_activate(bs_test_t *test_ptr);
static void test_activate_cycling(bs_test_t *test_ptr);
static void test_minimize(bs_test_t *test_ptr);
static void test_placement_center(bs_test_t *test_ptr);
static void test_placement_pointer_output(bs_test_t *test_ptr);
static void test_multi_output_extents(bs_test_t *test_ptr);
static void test_multi_output_reposition(bs_test_t *test_ptr);
static void test_output_windows(bs_test_t *test_ptr);
static void test_send(bs_test_t *test_ptr);
static void test_window_position(bs_test_t *test_ptr);
static void test_reposition(bs_test_t *test_ptr);
static void test_fullscreen_keeps_activation(bs_test_t *test_ptr);
static void test_fullscreen_stacking(bs_test_t *test_ptr);
static void test_fullscreen_stacking_order(bs_test_t *test_ptr);

static void *_wlmtk_workspace_test_setup(void);
static void _wlmtk_workspace_test_teardown(void *setup_context_ptr);
static void _wlmtk_workspace_test_unmap_and_destroy_window(
    bs_dllist_node_t *dlnode_ptr, void *ud_ptr);

/** Test cases */
static const bs_test_case_t _wlmtk_workspace_test_cases[] = {
    { 1, "create_destroy", test_create_destroy },
    { 1, "map_unmap", test_map_unmap },
    { 1, "transfer", test_transfer },
    { 1, "move", test_move },
    { 1, "unmap_during_move", test_unmap_during_move },
    { 1, "grab_cancel", test_grab_cancel },
    { 1, "resize", test_resize },
    { 1, "enable", test_enable } ,
    { 1, "activate", test_activate },
    { 1, "activate_cycling", test_activate_cycling },
    { 1, "minimize", test_minimize },
    { 1, "placement_center", test_placement_center },
    { 1, "placement_pointer_output", test_placement_pointer_output },
    { 1, "multi_output_extents", test_multi_output_extents },
    { 1, "multi_output_reposition", test_multi_output_reposition },
    { 1, "output_windows", test_output_windows },
    { 1, "send", test_send },
    { 1, "window_position", test_window_position },
    { 1, "reposition", test_reposition },
    { 1, "fullscreen_keeps_activation", test_fullscreen_keeps_activation },
    { 1, "fullscreen_stacking", test_fullscreen_stacking },
    { 1, "fullscreen_stacking_order", test_fullscreen_stacking_order },
    BS_TEST_CASE_SENTINEL()
};

/** Tile style used in tests. */
static const struct wlmtk_tile_style _wlmtk_workspace_test_tile_style = {
    .size = 64
};

/** Context for workspace tests. */
struct _wlmtk_workspace_test_context {
    /** Display. */
    struct wl_display         *wl_display_ptr;
    /** The output layout. */
    struct wlr_output_layout  *wlr_output_layout_ptr;
    /** Workspace for the output layout. */
    wlmtk_workspace_t         *workspace_ptr;
};

const bs_test_set_t wlmtk_workspace_test_set = BS_TEST_SET_CONTEXT(
    true, "workspace", _wlmtk_workspace_test_cases,
    _wlmtk_workspace_test_setup, _wlmtk_workspace_test_teardown);

/* ------------------------------------------------------------------------- */
/** Context setup for workspace tests. */
void *_wlmtk_workspace_test_setup(void)
{
    struct _wlmtk_workspace_test_context *c_ptr = calloc(1, sizeof(*c_ptr));
    if (NULL == c_ptr) return NULL;

    c_ptr->wl_display_ptr = wl_display_create();
    if (NULL == c_ptr->wl_display_ptr) goto error;

    c_ptr->wlr_output_layout_ptr = wlr_output_layout_create(
        c_ptr->wl_display_ptr);
    if (NULL == c_ptr->wlr_output_layout_ptr) goto error;

    c_ptr->workspace_ptr = wlmtk_workspace_create(
        c_ptr->wlr_output_layout_ptr,
        "t",
        &_wlmtk_workspace_test_tile_style);
    if (NULL == c_ptr->workspace_ptr) goto error;

    return c_ptr;

error:
    _wlmtk_workspace_test_teardown(c_ptr);
    return NULL;
}

/* ------------------------------------------------------------------------- */
/** Context teardown for workspace tests. */
void _wlmtk_workspace_test_teardown(void *setup_context_ptr)
{
    struct _wlmtk_workspace_test_context *c_ptr = setup_context_ptr;

    if (NULL != c_ptr->workspace_ptr) {
        bs_dllist_for_each(
            &c_ptr->workspace_ptr->windows,
            _wlmtk_workspace_test_unmap_and_destroy_window,
            c_ptr->workspace_ptr);
        wlmtk_workspace_destroy(c_ptr->workspace_ptr);
    }

    if (NULL != c_ptr->wlr_output_layout_ptr) {
        wlr_output_layout_destroy(c_ptr->wlr_output_layout_ptr);
    }
    if (NULL != c_ptr->wl_display_ptr) {
        wl_display_destroy(c_ptr->wl_display_ptr);
    }
    free(c_ptr);
}

/* ------------------------------------------------------------------------- */
/** Iterator for `bs_dllist_for_each`: Unmaps and destroys any window. */
void _wlmtk_workspace_test_unmap_and_destroy_window(
    bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    wlmtk_window_t *window_ptr = wlmtk_window_from_dlnode(dlnode_ptr);
    wlmtk_workspace_t *workspace_ptr = ud_ptr;

    wlmtk_workspace_unmap_window(workspace_ptr, window_ptr);
    wlmtk_window_destroy(window_ptr);
}

/* ------------------------------------------------------------------------- */
/** Exercises workspace create & destroy methods. */
void test_create_destroy(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 100, .height = 200, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, -10, -20);

    wlmtk_workspace_t *workspace_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, workspace_ptr);
    struct wlr_box box = { .x = -10, .y = -20, .width = 36, .height = 136 };
    wlmtk_workspace_set_maximize_extents(workspace_ptr, &output, &box);

    BS_TEST_VERIFY_EQ(
        test_ptr,
        wlr_output_layout_ptr,
        wlmtk_workspace_get_wlr_output_layout(workspace_ptr));

    box = (struct wlr_box){ .x = -10, .y = -20, .width = 100, .height = 200 };
    workspace_ptr->x1 = -10;
    workspace_ptr->y1 = -20;
    workspace_ptr->x2 = 90;
    workspace_ptr->y2 = 180;

    box = wlmtk_workspace_get_maximize_extents(workspace_ptr, NULL);
    BS_TEST_VERIFY_EQ(test_ptr, -10, box.x);
    BS_TEST_VERIFY_EQ(test_ptr, -20, box.y);
    BS_TEST_VERIFY_EQ(test_ptr, 36, box.width);
    BS_TEST_VERIFY_EQ(test_ptr, 136, box.height);

    box = wlmtk_workspace_get_fullscreen_extents(workspace_ptr, NULL);
    BS_TEST_VERIFY_EQ(test_ptr, -10, box.x);
    BS_TEST_VERIFY_EQ(test_ptr, -20, box.y);
    BS_TEST_VERIFY_EQ(test_ptr, 100, box.width);
    BS_TEST_VERIFY_EQ(test_ptr, 200, box.height);

    const char *name_ptr;
    int index;
    wlmtk_workspace_set_details(workspace_ptr, 42);
    wlmtk_workspace_get_details(workspace_ptr, &name_ptr, &index);
    BS_TEST_VERIFY_STREQ(test_ptr, "t", name_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 42, index);

    wlmtk_workspace_destroy(workspace_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Verifies that mapping and unmapping windows works. */
void test_map_unmap(bs_test_t *test_ptr)
{
    struct wlr_scene *wlr_scene_ptr = wlr_scene_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_scene_ptr);
    struct wl_display *wl_display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wl_display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(wl_display_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 20, 10);
    struct wlmtk_desktop_style ds = {};
    wlmtk_desktop_t *desktop_ptr = wlmtk_desktop_create(
        wlr_scene_ptr, &ds, wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, desktop_ptr);
    wlmtk_workspace_t *workspace_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "test", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, workspace_ptr);
    wlmtk_desktop_add_workspace(desktop_ptr, workspace_ptr);

    wlmtk_util_test_listener_t mapped, unmapped;
    wlmtk_util_connect_test_listener(
        &wlmtk_desktop_events(desktop_ptr)->window_mapped, &mapped);
    wlmtk_util_connect_test_listener(
        &wlmtk_desktop_events(desktop_ptr)->window_unmapped, &unmapped);

    bs_dllist_t *wdl_ptr = wlmtk_workspace_get_windows_dllist(workspace_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 0, bs_dllist_size(wdl_ptr));

    wlmtk_window_t *w = wlmtk_test_window_create(NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);

    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_element(w)->visible);
    wlmtk_workspace_map_window(workspace_ptr, w);
    BS_TEST_VERIFY_NEQ(
        test_ptr, NULL, wlmtk_window_element(w)->wlr_scene_node_ptr);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_element(w)->visible);
    BS_TEST_VERIFY_EQ(test_ptr, 1, bs_dllist_size(wdl_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, 1, mapped.calls);
    BS_TEST_VERIFY_EQ(test_ptr, w, mapped.last_data_ptr);

    int x, y;
    wlmtk_element_get_position(wlmtk_window_element(w), &x, &y);
    BS_TEST_VERIFY_EQ(test_ptr, 0, x);
    BS_TEST_VERIFY_EQ(test_ptr, 0, y);

    wlmtk_workspace_unmap_window(workspace_ptr, w);
    BS_TEST_VERIFY_EQ(
        test_ptr, NULL, wlmtk_window_element(w)->wlr_scene_node_ptr);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_element(w)->visible);
    BS_TEST_VERIFY_EQ(test_ptr, 0, bs_dllist_size(wdl_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, 1, unmapped.calls);
    BS_TEST_VERIFY_EQ(test_ptr, w, mapped.last_data_ptr);

    wlmtk_util_disconnect_test_listener(&mapped);
    wlmtk_util_disconnect_test_listener(&unmapped);
    wlmtk_window_destroy(w);
    wlmtk_desktop_remove_workspace(desktop_ptr, workspace_ptr);
    wlmtk_workspace_destroy(workspace_ptr);
    wlmtk_desktop_destroy(desktop_ptr);
    wl_display_destroy(wl_display_ptr);
    wlr_scene_node_destroy(&wlr_scene_ptr->tree.node);
}

/* ------------------------------------------------------------------------- */
/** Transfers windows: They stay mapped, and keep their states. */
void test_transfer(bs_test_t *test_ptr)
{
    struct _wlmtk_workspace_test_context *c_ptr = bs_test_context(test_ptr);
    wlmtk_workspace_t *from_ptr = c_ptr->workspace_ptr;
    wlmtk_workspace_t *to_ptr = wlmtk_workspace_create(
        c_ptr->wlr_output_layout_ptr, "to", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, to_ptr);
    wlmtk_workspace_enable(from_ptr, true);

    wlmtk_window_t *w1 = wlmtk_test_window_create(NULL);
    wlmtk_window_t *w2 = wlmtk_test_window_create(NULL);
    wlmtk_workspace_map_window(from_ptr, w1);
    wlmtk_workspace_map_window(from_ptr, w2);
    BS_TEST_VERIFY_EQ(
        test_ptr, w2, wlmtk_workspace_get_activated_window(from_ptr));

    wlmtk_workspace_set_window_position(from_ptr, w2, 7, 8);
    wlmtk_workspace_transfer_window(w2, to_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, to_ptr, wlmtk_window_get_workspace(w2));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_element(w2)->visible);
    BS_TEST_VERIFY_EQ(test_ptr, 7, wlmtk_window_element(w2)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 8, wlmtk_window_element(w2)->y);
    BS_TEST_VERIFY_EQ(test_ptr, 1, bs_dllist_size(&from_ptr->windows));
    BS_TEST_VERIFY_EQ(test_ptr, 1, bs_dllist_size(&to_ptr->windows));

    // The workspace left behind activates what remains there. The other one
    // activates the window once it is enabled.
    BS_TEST_VERIFY_EQ(
        test_ptr, w1, wlmtk_workspace_get_activated_window(from_ptr));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w2));
    wlmtk_workspace_enable(from_ptr, false);
    wlmtk_workspace_enable(to_ptr, true);
    BS_TEST_VERIFY_EQ(
        test_ptr, w2, wlmtk_workspace_get_activated_window(to_ptr));

    // Minimized: Stays so.
    wlmtk_workspace_minimize_window(to_ptr, w2);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_minimized(w2));
    wlmtk_workspace_transfer_window(w2, from_ptr);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_minimized(w2));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_element(w2)->visible);
    BS_TEST_VERIFY_EQ(test_ptr, 0, bs_dllist_size(&to_ptr->windows));

    wlmtk_workspace_destroy(to_ptr);
}

/* ------------------------------------------------------------------------- */
/** Tests moving a window. */
void test_move(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);

    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_element_set_visible(wlmtk_workspace_window_element(ws_ptr), true);

    wlmtk_fake_element_t *fe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr);
    wlmtk_fake_element_set_dimensions(fe_ptr, 10, 2);
    wlmtk_window_t *w = wlmtk_test_window_create(&fe_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);
    wlmtk_workspace_map_window(ws_ptr, w);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_window_element(w)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_window_element(w)->y);

    wlmtk_pointer_motion_event_t mev = { .x = 0, .y = 0 };
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_element_pointer_motion(wlmtk_workspace_window_element(ws_ptr), &mev));

    // Starts a move for the window. Will move it...
    wlmtk_workspace_begin_window_move(ws_ptr, w);
    mev = (wlmtk_pointer_motion_event_t){ .x = 1, .y = 2 };
    wlmtk_element_pointer_motion(wlmtk_workspace_window_element(ws_ptr), &mev);
    BS_TEST_VERIFY_EQ(test_ptr, 1, wlmtk_window_element(w)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 2, wlmtk_window_element(w)->y);

    // Releases the button. Should end the move.
    wlmtk_button_event_t button_event = {
        .button = BTN_LEFT,
        .type = WLMTK_BUTTON_UP,
        .time_msec = 44,
    };
    wlmtk_element_pointer_button(
        wlmtk_workspace_window_element(ws_ptr),
        &button_event);
    BS_TEST_VERIFY_EQ(test_ptr, NULL, ws_ptr->grabbed_window_ptr);

    // More motion, no longer updates the position.
    mev = (wlmtk_pointer_motion_event_t){ .x = 3, .y = 4 };
    wlmtk_element_pointer_motion(wlmtk_workspace_window_element(ws_ptr), &mev);
    BS_TEST_VERIFY_EQ(test_ptr, 1, wlmtk_window_element(w)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 2, wlmtk_window_element(w)->y);

    wlmtk_workspace_unmap_window(ws_ptr, w);

    wlmtk_window_destroy(w);
    wlmtk_element_destroy(&fe_ptr->element);
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Tests moving a window that unmaps during the move. */
void test_unmap_during_move(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);

    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_element_set_visible(wlmtk_workspace_window_element(ws_ptr), true);

    wlmtk_fake_element_t *fe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr);
    wlmtk_fake_element_set_dimensions(fe_ptr, 40, 20);
    wlmtk_window_t *w = wlmtk_test_window_create(&fe_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);
    wlmtk_workspace_map_window(ws_ptr, w);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_window_element(w)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_window_element(w)->y);

    wlmtk_pointer_motion_event_t mev = { .x = 0, .y = 0 };
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_element_pointer_motion(
            wlmtk_workspace_window_element(ws_ptr), &mev));

    // Starts a move for the window. Will move it...
    wlmtk_workspace_begin_window_move(ws_ptr, w);
    mev = (wlmtk_pointer_motion_event_t){ .x = 1, .y = 2 };
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_element_pointer_motion(
            wlmtk_workspace_window_element(ws_ptr), &mev));
    BS_TEST_VERIFY_EQ(test_ptr, 1, wlmtk_window_element(w)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 2, wlmtk_window_element(w)->y);

    wlmtk_workspace_unmap_window(ws_ptr, w);
    BS_TEST_VERIFY_EQ(test_ptr, NULL, ws_ptr->grabbed_window_ptr);

    // More motion, no longer updates the position.
    mev = (wlmtk_pointer_motion_event_t){ .x = 3, .y = 4 };
    BS_TEST_VERIFY_FALSE(
        test_ptr,
        wlmtk_element_pointer_motion(
            wlmtk_workspace_window_element(ws_ptr), &mev));
    BS_TEST_VERIFY_EQ(test_ptr, 1, wlmtk_window_element(w)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 2, wlmtk_window_element(w)->y);

    // More motion, no longer updates the position.
    BS_TEST_VERIFY_FALSE(
        test_ptr,
        wlmtk_element_pointer_motion(
            wlmtk_workspace_window_element(ws_ptr), &mev));
    BS_TEST_VERIFY_EQ(test_ptr, 1, wlmtk_window_element(w)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 2, wlmtk_window_element(w)->y);

    wlmtk_window_destroy(w);
    wlmtk_element_destroy(&fe_ptr->element);
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Cancelling the workspace's grab reaches the element of a window holding it. */
void test_grab_cancel(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);

    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_fake_element_t *fe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr);
    wlmtk_fake_element_set_dimensions(fe_ptr, 40, 20);
    wlmtk_window_t *w = wlmtk_test_window_create(&fe_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);
    wlmtk_workspace_map_window(ws_ptr, w);

    wlmtk_container_pointer_grab(
        fe_ptr->element.parent_container_ptr, &fe_ptr->element);
    wlmtk_element_pointer_grab_cancel(wlmtk_workspace_window_element(ws_ptr));
    BS_TEST_VERIFY_TRUE(test_ptr, fe_ptr->pointer_grab_cancel_called);
    BS_TEST_VERIFY_EQ(test_ptr, NULL, ws_ptr->window_container.pointer_grab_element_ptr);

    wlmtk_workspace_unmap_window(ws_ptr, w);
    wlmtk_window_destroy(w);
    wlmtk_element_destroy(&fe_ptr->element);
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Tests resizing a window. */
void test_resize(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);

    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_element_set_visible(wlmtk_workspace_window_element(ws_ptr), true);

    wlmtk_fake_element_t *fe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr);
    wlmtk_fake_element_set_dimensions(fe_ptr, 40, 20);
    wlmtk_window_t *w = wlmtk_test_window_create(&fe_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);
    wlmtk_workspace_map_window(ws_ptr, w);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_window_element(w)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_window_element(w)->y);
    wlmtk_util_test_listener_t l;
    wlmtk_util_connect_test_listener(
        &wlmtk_window_events(w)->request_size, &l);

    wlmtk_pointer_motion_event_t mev = { .x = 0, .y = 0 };
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_element_pointer_motion(
            wlmtk_workspace_window_element(ws_ptr),  &mev));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 0, 40, 20,
        wlmtk_element_get_dimensions_box(wlmtk_window_element(w)));

    // Starts a resize for the window. Must call the listener.
    wlmtk_workspace_begin_window_resize(ws_ptr, w, WLR_EDGE_TOP|WLR_EDGE_LEFT);
    mev = (wlmtk_pointer_motion_event_t){ .x = 1, .y = 2 };
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_element_pointer_motion(
            wlmtk_workspace_window_element(ws_ptr), &mev));
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 0, 40, 20,
        wlmtk_element_get_dimensions_box(wlmtk_window_element(w)));

    // Now, apply the dimension.
    wlmtk_fake_element_set_dimensions(fe_ptr, 39, 18);
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        ws_ptr->window_container.layout_invalidated);
    wlmtk_element_layout(wlmtk_workspace_window_element(ws_ptr));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 0, 39, 18,
        wlmtk_element_get_dimensions_box(wlmtk_window_element(w)));
    int x, y;
    wlmtk_element_get_position(wlmtk_window_element(w), &x, &y);
    BS_TEST_VERIFY_EQ(test_ptr, 1, x);
    BS_TEST_VERIFY_EQ(test_ptr, 2, y);

    // Releases the button. Should end the move.
    wlmtk_button_event_t button_event = {
        .button = BTN_LEFT,
        .type = WLMTK_BUTTON_UP,
        .time_msec = 44,
    };
    wlmtk_element_pointer_button(
        wlmtk_workspace_window_element(ws_ptr),
        &button_event);
    BS_TEST_VERIFY_EQ(test_ptr, NULL, ws_ptr->grabbed_window_ptr);

    wlmtk_workspace_unmap_window(ws_ptr, w);
    wlmtk_window_destroy(w);
    wlmtk_element_destroy(&fe_ptr->element);
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Tests enabling or disabling the workspace. */
void test_enable(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);

    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_workspace_enable(ws_ptr, false);

    // Map while disabled: Not activated.
    wlmtk_window_t *w1 = wlmtk_test_window_create(NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w1);
    wlmtk_workspace_map_window(ws_ptr, w1);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));

    // Enable: Activates the earlier-mapped window.
    wlmtk_workspace_enable(ws_ptr, true);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));

    // Disable: De-activate the window
    wlmtk_workspace_enable(ws_ptr, false);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));

    // Maps another window, while de-activated: Also don't activate.
    wlmtk_window_t *w2 = wlmtk_test_window_create(NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w2);
    wlmtk_workspace_map_window(ws_ptr, w2);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w2));

    // Enable: Activates the window just mapped before.
    wlmtk_workspace_enable(ws_ptr, true);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w2));

    // Unmaps while de-activated. Enabling after should still activate fw1.
    wlmtk_workspace_enable(ws_ptr, false);
    wlmtk_workspace_unmap_window(ws_ptr, w2);
    wlmtk_window_destroy(w2);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));
    wlmtk_workspace_enable(ws_ptr, true);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));

    wlmtk_workspace_unmap_window(ws_ptr, w1);
    wlmtk_window_destroy(w1);
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Tests window activation. */
void test_activate(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);

    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_element_set_visible(wlmtk_workspace_window_element(ws_ptr), true);
    wlmtk_workspace_enable(ws_ptr, true);

    // Window 1: from (0, 0) to (100, 100)
    wlmtk_fake_element_t *fe1_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe1_ptr);
    wlmtk_fake_element_set_dimensions(fe1_ptr, 100, 100);
    wlmtk_window_t *w1 = wlmtk_test_window_create(&fe1_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w1);
    wlmtk_workspace_set_window_position(ws_ptr, w1, 0, 0);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));

    // Window 1 is mapped => it's activated.
    wlmtk_workspace_map_window(ws_ptr, w1);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));

    // Window 2: from (200, 0) to (300, 100).
    // Window 2 is mapped: Will get activated, and 1st one de-activated.
    wlmtk_fake_element_t *fe2_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe2_ptr);
    wlmtk_fake_element_set_dimensions(fe2_ptr, 100, 100);
    wlmtk_window_t *w2 = wlmtk_test_window_create(&fe2_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w2);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w2));
    wlmtk_workspace_map_window(ws_ptr, w2);
    wlmtk_workspace_set_window_position(ws_ptr, w2, 200, 0);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w2));

    // Pointer move, over window 1. Nothing happens: We have click-to-focus.
    wlmtk_pointer_motion_event_t mev = { .x = 50, .y = 50 };
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_element_pointer_motion(wlmtk_workspace_window_element(ws_ptr), &mev));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w2));

    // Click on window 1: Gets activated.
    wlmtk_button_event_t bev = {
        .button = BTN_RIGHT,
        .type = WLMTK_BUTTON_DOWN,
    };

    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_element_pointer_button(wlmtk_workspace_window_element(ws_ptr), &bev));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w2));

    // Unmap window 1. Now window 2 gets activated.
    wlmtk_workspace_unmap_window(ws_ptr, w1);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w2));

    // Unmap the remaining window 2. Nothing is activated.
    wlmtk_workspace_unmap_window(ws_ptr, w2);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w2));

    wlmtk_window_destroy(w2);
    wlmtk_element_destroy(&fe2_ptr->element);
    wlmtk_window_destroy(w1);
    wlmtk_element_destroy(&fe1_ptr->element);
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Tests cycling through windows. */
void test_activate_cycling(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);

    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_workspace_enable(ws_ptr, true);
    bs_dllist_t *windows_ptr = wlmtk_workspace_get_windows_dllist(
        ws_ptr);

    // Window 1 gets mapped: Activated and on top.
    wlmtk_window_t *w1 = wlmtk_test_window_create(NULL);
    wlmtk_workspace_map_window(ws_ptr, w1);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(w1), windows_ptr->head_ptr);

    // Window 2 gets mapped: Activated and on top.
    wlmtk_window_t *w2 = wlmtk_test_window_create(NULL);
    wlmtk_workspace_map_window(ws_ptr, w2);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w2));
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(w2), windows_ptr->head_ptr);

    // Window 3 gets mapped: Activated and on top.
    wlmtk_window_t *w3 = wlmtk_test_window_create(NULL);
    wlmtk_workspace_map_window(ws_ptr, w3);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w3));
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(w3), windows_ptr->head_ptr);

    // From mapping sequence: We have 3 -> 2 -> 1. Cycling brings us to
    // window 2, but must not change the top window.
    wlmtk_workspace_activate_next_window(ws_ptr);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w2));
    BS_TEST_VERIFY_EQ(
        test_ptr,
        wlmtk_dlnode_from_window(w3),
        windows_ptr->head_ptr);

    // One more cycle: 1.
    wlmtk_workspace_activate_next_window(ws_ptr);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(w3), windows_ptr->head_ptr);

    // One more cycle: Back at 3.
    wlmtk_workspace_activate_next_window(ws_ptr);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w3));
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(w3), windows_ptr->head_ptr);

    // Cycle backward: Gets us to 1.
    wlmtk_workspace_activate_previous_window(ws_ptr);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(w3), windows_ptr->head_ptr);

    // Raise: Must come to top.
    wlmtk_workspace_raise_window(ws_ptr, w1);
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(w1), windows_ptr->head_ptr);

    wlmtk_workspace_unmap_window(ws_ptr, w3);
    wlmtk_workspace_unmap_window(ws_ptr, w2);
    wlmtk_workspace_unmap_window(ws_ptr, w1);
    wlmtk_window_destroy(w3);
    wlmtk_window_destroy(w2);
    wlmtk_window_destroy(w1);
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Tests extents with multiple outputs. */
void test_multi_output_extents(bs_test_t *test_ptr)
{
    struct wlr_box result;
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);

    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);

    struct wlr_output o1 = { .width = 100, .height = 200, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    struct wlr_output o2 = { .width = 300, .height = 250, .scale = 1 };
    wlmtk_test_wlr_output_init(&o2);

    // (1): Get extents without any output. Must be empty.
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, NULL);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 0, 0, 0, 0, result);
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, &o1);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 0, 0, 0, 0, result);

    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, NULL);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 0, 0, 0, 0, result);
    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, &o1);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 0, 0, 0, 0, result);

    // (2): Add one output. Return extents on NULL or for &o1.
    wlr_output_layout_add(wlr_output_layout_ptr, &o1, -10, -20);
    wlmtk_workspace_refresh_output_layout(ws_ptr);
    struct wlr_box o1e = { .x = -10, .y = -20, .width = 36, .height = 136 };
    wlmtk_workspace_set_maximize_extents(ws_ptr, &o1, &o1e);
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, NULL);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, -10, -20, 36, 136, result);
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, &o1);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, -10, -20, 36, 136, result);
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, &o2);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 0, 0, 0, 0, result);

    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, NULL);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, -10, -20, 100, 200, result);
    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, &o1);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, -10, -20, 100, 200, result);

    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, &o2);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 0, 0, 0, 0, result);

    // (3): Add second output. Must return extents on all.
    wlr_output_layout_add(wlr_output_layout_ptr, &o2, 400, 0);
    wlmtk_workspace_refresh_output_layout(ws_ptr);
    wlmtk_workspace_set_maximize_extents(ws_ptr, &o1, &o1e);
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, NULL);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, -10, -20, 36, 136, result);
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, &o1);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, -10, -20, 36, 136, result);
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, &o2);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 400, 0, 300, 250, result);

    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, NULL);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, -10, -20, 100, 200, result);
    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, &o1);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, -10, -20, 100, 200, result);
    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, &o2);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 400, 0, 300, 250, result);

    // (4): Remove first output. Must now default to 2nd output.
    wlr_output_layout_remove(wlr_output_layout_ptr, &o1);
    wlmtk_workspace_refresh_output_layout(ws_ptr);
    wlmtk_workspace_set_maximize_extents(ws_ptr, &o1, &o1e);
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, NULL);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 400, 0, 300, 250, result);
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, &o1);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 0, 0, 0, 0, result);
    result = wlmtk_workspace_get_maximize_extents(ws_ptr, &o2);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 400, 0, 300, 250, result);

    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, NULL);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 400, 0, 300, 250, result);
    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, &o1);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 0, 0, 0, 0, result);
    result = wlmtk_workspace_get_fullscreen_extents(ws_ptr, &o2);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 400, 0, 300, 250, result);

    wlmtk_workspace_destroy(ws_ptr);
    wlr_output_layout_destroy(wlr_output_layout_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Verifies that windows are re-positioned when output is removed. */
void test_multi_output_reposition(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);

    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);

    struct wlr_output o1 = { .width = 100, .height = 200, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlr_output_layout_add(wlr_output_layout_ptr, &o1, -10, -20);
    struct wlr_output o2 = { .width = 300, .height = 250, .scale = 1 };
    wlmtk_test_wlr_output_init(&o2);
    wlr_output_layout_add(wlr_output_layout_ptr, &o2, 400, 0);
    wlmtk_workspace_refresh_output_layout(ws_ptr);
    struct wlr_box box1 = { .x = -10, .y = -20, .width = 100, .height = 190 };
    struct wlr_box box2 = { .x = 400, .y = 0, .width = 236, .height = 186 };
    wlmtk_workspace_set_maximize_extents(ws_ptr, &o1, &box1);
    wlmtk_workspace_set_maximize_extents(ws_ptr, &o2, &box2);

    // A fullscreen window w1, on o1.
    wlmtk_fake_element_t *fe1_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe1_ptr);
    wlmtk_window_t *w1 = wlmtk_test_window_create(&fe1_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w1);
    wlmtk_util_test_wlr_box_listener_t l1 = {};
    wlmtk_util_connect_test_wlr_box_listener(
        &wlmtk_window_events(w1)->request_size, &l1);
    wlmtk_workspace_map_window(ws_ptr, w1);
    BS_TEST_VERIFY_EQ(
        test_ptr,
        &ws_ptr->window_container,
        wlmtk_window_element(w1)->parent_container_ptr);
    wlmtk_window_commit_fullscreen(w1, true);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, -10, -20, 100, 200, l1.box);
    wlmtk_fake_element_set_dimensions(fe1_ptr, l1.box.width, l1.box.height);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, -10, -20, 100, 200,
        wlmtk_window_get_bounding_box(w1));
    BS_TEST_VERIFY_EQ(
        test_ptr,
        &ws_ptr->fullscreen_container,
        wlmtk_window_element(w1)->parent_container_ptr);
    wlmtk_util_clear_test_wlr_box_listener(&l1);

    // A normal window w2, on o1.
    wlmtk_fake_element_t *fe2_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe2_ptr);
    wlmtk_fake_element_set_dimensions(fe2_ptr, 30, 40);
    wlmtk_window_t *w2 = wlmtk_test_window_create(&fe2_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w2);
    wlmtk_workspace_map_window(ws_ptr, w2);
    wlmtk_workspace_set_window_position(ws_ptr, w2, 10, 20);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 10, 20, 30, 40,
        wlmtk_window_get_bounding_box(w2));

    // A maximized window w3, on o1.
    wlmtk_fake_element_t *fe3_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe3_ptr);
    wlmtk_window_t *w3 = wlmtk_test_window_create(&fe3_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w3);
    wlmtk_util_test_wlr_box_listener_t l3 = {};
    wlmtk_util_connect_test_wlr_box_listener(
        &wlmtk_window_events(w3)->request_size, &l3);
    wlmtk_workspace_map_window(ws_ptr, w3);
    wlmtk_window_commit_maximized(w3, true);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l3.calls);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, -10, -20, 100, 190, l3.box);
    wlmtk_fake_element_set_dimensions(fe3_ptr, l3.box.width, l3.box.height);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, -10, -20, 100, 190,
        wlmtk_window_get_bounding_box(w3));
    wlmtk_util_clear_test_wlr_box_listener(&l3);

    // Remove o1.
    wlr_output_layout_remove(wlr_output_layout_ptr, &o1);
    wlmtk_workspace_refresh_output_layout(ws_ptr);
    wlmtk_workspace_set_maximize_extents(ws_ptr, &o2, &box2);

    // The fullscreen window must have received a `request_size` call. Verify,
    // then let element take that dimension
    BS_TEST_VERIFY_TRUE(test_ptr, 0 < l1.calls);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 400, 0, 300, 250, l1.box);
    wlmtk_fake_element_set_dimensions(fe1_ptr, l1.box.width, l1.box.height);

    // Also, the maximimzed window must have received a request_size call; now
    // suitable for o2. And be placed there.
    BS_TEST_VERIFY_TRUE(test_ptr, 0 < l3.calls);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 400, 0, 236, 186, l3.box);
    wlmtk_fake_element_set_dimensions(fe3_ptr, l3.box.width, l3.box.height);

    // Now both windows must be on o2. w1 must have a new size.
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 400, 0, 300, 250,
        wlmtk_window_get_bounding_box(w1));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 400, 0, 30, 40,
        wlmtk_window_get_bounding_box(w2));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 400, 0, 236, 186,
        wlmtk_window_get_bounding_box(w3));

    // Remove the other layout. Extents now 0x0 -- no re-sizing expected.
    wlmtk_util_clear_test_wlr_box_listener(&l1);
    wlmtk_util_clear_test_wlr_box_listener(&l3);
    wlr_output_layout_remove(wlr_output_layout_ptr, &o2);
    BS_TEST_VERIFY_EQ(test_ptr, 0, l1.calls);
    BS_TEST_VERIFY_EQ(test_ptr, 0, l3.calls);

    wlmtk_workspace_unmap_window(ws_ptr, w3);
    wlmtk_window_destroy(w3);
    wlmtk_element_destroy(&fe3_ptr->element);
    wlmtk_workspace_unmap_window(ws_ptr, w2);
    wlmtk_window_destroy(w2);
    wlmtk_element_destroy(&fe2_ptr->element);
    wlmtk_workspace_unmap_window(ws_ptr, w1);
    wlmtk_window_destroy(w1);
    wlmtk_element_destroy(&fe1_ptr->element);
    wlmtk_workspace_destroy(ws_ptr);
    wlr_output_layout_destroy(wlr_output_layout_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** A workspace bound to another output: Its windows move along, and fit. */
void test_output_windows(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output o1 = { .width = 800, .height = 600, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlr_output_layout_add(wlr_output_layout_ptr, &o1, -800, 0);
    struct wlr_output o2 = { .width = 300, .height = 250, .scale = 1 };
    wlmtk_test_wlr_output_init(&o2);
    wlr_output_layout_add(wlr_output_layout_ptr, &o2, 0, 100);

    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_workspace_refresh_output_layout(ws_ptr);
    wlmtk_workspace_set_wlr_output(ws_ptr, &o1);

    wlmtk_fake_element_t *fe_ptr[3];
    wlmtk_window_t *w[3];
    for (int i = 0; i < 3; ++i) {
        fe_ptr[i] = wlmtk_fake_element_create();
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr[i]);
        wlmtk_fake_element_set_dimensions(fe_ptr[i], 40, 30);
        w[i] = wlmtk_test_window_create(&fe_ptr[i]->element);
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w[i]);
        wlmtk_workspace_map_window(ws_ptr, w[i]);
    }
    wlmtk_workspace_set_window_position(ws_ptr, w[0], -790, 20);
    wlmtk_workspace_set_window_position(ws_ptr, w[1], -100, 500);
    wlmtk_workspace_set_window_position(ws_ptr, w[2], 50, 110);

    wlmtk_workspace_set_wlr_output(ws_ptr, &o2);
    // The same place there, the nearest one that fits, and there already.
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 10, 120, 40, 30, wlmtk_window_get_bounding_box(w[0]));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 260, 320, 40, 30, wlmtk_window_get_bounding_box(w[1]));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 50, 110, 40, 30, wlmtk_window_get_bounding_box(w[2]));

    for (int i = 0; i < 3; ++i) {
        wlmtk_workspace_unmap_window(ws_ptr, w[i]);
        wlmtk_window_destroy(w[i]);
        wlmtk_element_destroy(&fe_ptr[i]->element);
    }
    wlmtk_workspace_destroy(ws_ptr);
    wlr_output_layout_remove(wlr_output_layout_ptr, &o2);
    wlr_output_layout_remove(wlr_output_layout_ptr, &o1);
    wlr_output_layout_destroy(wlr_output_layout_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Sent to a workspace of another output, the window goes along. */
void test_send(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output o1 = { .width = 800, .height = 600, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlr_output_layout_add(wlr_output_layout_ptr, &o1, -800, 0);
    struct wlr_output o2 = { .width = 300, .height = 250, .scale = 1 };
    wlmtk_test_wlr_output_init(&o2);
    wlr_output_layout_add(wlr_output_layout_ptr, &o2, 0, 100);

    // Bound to o1, o1 again, o2, and one spanning both.
    wlmtk_workspace_t *ws[4];
    for (int i = 0; i < 4; ++i) {
        ws[i] = wlmtk_workspace_create(
            wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws[i]);
        wlmtk_workspace_refresh_output_layout(ws[i]);
    }
    wlmtk_workspace_set_wlr_output(ws[0], &o1);
    wlmtk_workspace_set_wlr_output(ws[1], &o1);
    wlmtk_workspace_set_wlr_output(ws[2], &o2);

    wlmtk_fake_element_t *fe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr);
    wlmtk_fake_element_set_dimensions(fe_ptr, 40, 30);
    wlmtk_window_t *w = wlmtk_test_window_create(&fe_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);
    wlmtk_workspace_map_window(ws[0], w);
    wlmtk_workspace_set_window_position(ws[0], w, -790, 20);

    // Same output, and a spanning workspace: It stays where it is.
    wlmtk_workspace_send_window(w, ws[1]);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, -790, 20, 40, 30, wlmtk_window_get_bounding_box(w));
    wlmtk_workspace_send_window(w, ws[3]);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, -790, 20, 40, 30, wlmtk_window_get_bounding_box(w));

    // Another output: The same place there.
    wlmtk_workspace_send_window(w, ws[2]);
    BS_TEST_VERIFY_EQ(test_ptr, ws[2], wlmtk_window_get_workspace(w));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 10, 120, 40, 30, wlmtk_window_get_bounding_box(w));

    wlmtk_workspace_unmap_window(ws[2], w);
    wlmtk_window_destroy(w);
    wlmtk_element_destroy(&fe_ptr->element);
    for (int i = 0; i < 4; ++i) wlmtk_workspace_destroy(ws[i]);
    wlr_output_layout_remove(wlr_output_layout_ptr, &o2);
    wlr_output_layout_remove(wlr_output_layout_ptr, &o1);
    wlr_output_layout_destroy(wlr_output_layout_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Tests window placement. */
void test_window_position(bs_test_t *test_ptr)
{
    struct _wlmtk_workspace_test_context *c_ptr = bs_test_context(test_ptr);

    struct wlr_output o1 = { .width = 800, .height = 600, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    BS_TEST_VERIFY_NEQ_OR_RETURN(
        test_ptr,
        NULL,
        wlr_output_layout_add(c_ptr->wlr_output_layout_ptr, &o1, 0, 0));
    wlmtk_workspace_refresh_output_layout(c_ptr->workspace_ptr);

    wlmtk_fake_element_t *fe[5] = {};
    wlmtk_window_t *w[5] = {};
    for (int i = 0; i < 5; ++i) {
        fe[i] = wlmtk_fake_element_create();
        BS_TEST_VERIFY_NEQ(test_ptr, NULL, fe[i]);
        if (bs_test_failed(test_ptr)) break;
        wlmtk_fake_element_set_dimensions(fe[i], 360, 240);

        w[i] = wlmtk_test_window_create(&fe[i]->element);
        BS_TEST_VERIFY_NEQ(test_ptr, NULL, w[i]);
        if (bs_test_failed(test_ptr)) break;
        wlmtk_workspace_map_window(c_ptr->workspace_ptr, w[i]);
    }

    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 0, 360, 240, wlmtk_window_get_bounding_box(w[0]));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 360, 0, 360, 240, wlmtk_window_get_bounding_box(w[1]));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 240, 360, 240, wlmtk_window_get_bounding_box(w[2]));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 360, 240, 360, 240, wlmtk_window_get_bounding_box(w[3]));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 24, 24, 360, 240, wlmtk_window_get_bounding_box(w[4]));

    for (int i = 0; i < 5; ++i) {
        if (NULL != w[i]) {
            wlmtk_workspace_unmap_window(c_ptr->workspace_ptr, w[i]);
            wlmtk_window_destroy(w[i]);
        }
        if (NULL != fe[i]) wlmtk_element_destroy(&fe[i]->element);
    }

    wlr_output_layout_remove(c_ptr->wlr_output_layout_ptr, &o1);
}

/* ------------------------------------------------------------------------- */
/** Tests size adjustment when maximized area changes. */
void test_reposition(bs_test_t *test_ptr)
{
    struct _wlmtk_workspace_test_context *c_ptr = bs_test_context(test_ptr);
    struct wlr_output o = { .width = 800, .height = 600, .scale = 1 };
    wlmtk_test_wlr_output_init(&o);
    wlr_output_layout_add_auto(c_ptr->wlr_output_layout_ptr, &o);
    wlmtk_workspace_refresh_output_layout(c_ptr->workspace_ptr);

    // Initial setup: Window at the given maximization size.
    wlmtk_fake_element_t *fe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr);
    wlmtk_fake_element_set_dimensions(fe_ptr, 10, 2);
    wlmtk_window_t *w = wlmtk_test_window_create(&fe_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);
    wlmtk_util_test_wlr_box_listener_t l = {};
    wlmtk_util_connect_test_wlr_box_listener(
        &wlmtk_window_events(w)->request_size, &l);
    wlmtk_workspace_map_window(c_ptr->workspace_ptr, w);
    wlmtk_window_commit_maximized(w, true);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 0, 0, 800, 600, l.box);
    wlmtk_util_clear_test_wlr_box_listener(&l);

    // Update maximize extents. The maximized size must adjust.
    struct wlr_box box = { .x = 10, .y = 20, .width = 700, .height = 500 };
    wlmtk_workspace_set_maximize_extents(c_ptr->workspace_ptr, &o, &box);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 10, 20, 700, 500, l.box);
    wlmtk_util_clear_test_wlr_box_listener(&l);

    // Update once more, size unchanged. Must not trigger a resize.
    wlmtk_workspace_set_maximize_extents(c_ptr->workspace_ptr, &o, &box);
    BS_TEST_VERIFY_EQ(test_ptr, 0, l.calls);

    wlmtk_workspace_unmap_window(c_ptr->workspace_ptr, w);
    wlmtk_window_destroy(w);
    wlmtk_element_destroy(&fe_ptr->element);
    wlr_output_layout_remove(c_ptr->wlr_output_layout_ptr, &o);
}

/* ------------------------------------------------------------------------- */
/** Tests minimizing and restoring windows. */
void test_minimize(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_element_set_visible(wlmtk_workspace_window_element(ws_ptr), true);
    wlmtk_workspace_enable(ws_ptr, true);

    wlmtk_fake_element_t *fe1_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe1_ptr);
    wlmtk_fake_element_set_dimensions(fe1_ptr, 100, 100);
    wlmtk_window_t *w1 = wlmtk_test_window_create(&fe1_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w1);
    wlmtk_fake_element_t *fe2_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe2_ptr);
    wlmtk_fake_element_set_dimensions(fe2_ptr, 100, 100);
    wlmtk_window_t *w2 = wlmtk_test_window_create(&fe2_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w2);

    wlmtk_workspace_map_window(ws_ptr, w1);
    wlmtk_workspace_map_window(ws_ptr, w2);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w2));

    // Minimize w2: Hidden, w1 gets activated. Stays on the workspace.
    wlmtk_window_request_minimize(w2);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_minimized(w2));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_element(w2)->visible);
    BS_TEST_VERIFY_EQ(test_ptr, ws_ptr, wlmtk_window_get_workspace(w2));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w2));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));

    // Minimize w1 too: Nothing is activated.
    wlmtk_window_request_minimize(w1);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_EQ(test_ptr, NULL, wlmtk_workspace_get_activated_window(ws_ptr));

    // Raising (eg. from the task list, or xdg-activation) restores.
    wlmtk_workspace_activate_window(ws_ptr, w2);
    wlmtk_workspace_raise_window(ws_ptr, w2);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_minimized(w2));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_element(w2)->visible);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w2));

    // Unmapping a minimized window clears the state.
    wlmtk_workspace_unmap_window(ws_ptr, w1);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_minimized(w1));

    wlmtk_workspace_unmap_window(ws_ptr, w2);
    wlmtk_window_destroy(w2);
    wlmtk_element_destroy(&fe2_ptr->element);
    wlmtk_window_destroy(w1);
    wlmtk_element_destroy(&fe1_ptr->element);
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}


/* ------------------------------------------------------------------------- */
/**
 * Tests center placement within the usable area of a desktop (excluding a
 * panel's exclusive zone), cascading, hints and maximize extents.
 */
void test_placement_center(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1000, .height = 600, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);

    struct wlmtk_desktop_style ds = {};
    wlmtk_desktop_t *desktop_ptr = wlmtk_desktop_create(
        NULL, &ds, wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, desktop_ptr);
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_desktop_add_workspace(desktop_ptr, ws_ptr);
    wlmtk_desktop_set_window_placement(
        desktop_ptr, WLMTK_WINDOW_PLACEMENT_CENTER);

    // A panel on the left, reserving 100 pixels.
    wlmtk_panel_positioning_t pp = {
        .desired_width = 100,
        .anchor = WLR_EDGE_LEFT | WLR_EDGE_TOP | WLR_EDGE_BOTTOM,
        .exclusive_zone = 100 };
    wlmtk_fake_panel_t *fp_ptr = wlmtk_fake_panel_create(&pp);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fp_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&fp_ptr->panel), true);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_layer_add_panel(
                            wlmtk_desktop_get_layer(
                                desktop_ptr, WLMTK_DESKTOP_LAYER_TOP),
                            &fp_ptr->panel, &output));
    // The desktop's layout (each frame) computes the usable area.
    wlmtk_element_layout(wlmtk_desktop_element(desktop_ptr));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 100, 0, 900, 600,
        wlmtk_desktop_get_usable_area(desktop_ptr, &output));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 100, 0, 900, 600,
        wlmtk_workspace_get_maximize_extents(ws_ptr, &output));

    wlmtk_fake_element_t *fe[4] = {};
    wlmtk_window_t *w[4] = {};
    int sizes[4][2] = { { 300, 200 }, { 300, 200 }, { 2000, 900 }, { 100, 50 } };
    for (int i = 0; i < 4; ++i) {
        fe[i] = wlmtk_fake_element_create();
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe[i]);
        wlmtk_fake_element_set_dimensions(fe[i], sizes[i][0], sizes[i][1]);
        w[i] = wlmtk_test_window_create(&fe[i]->element);
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w[i]);
    }

    // Centered in the usable area: x = 100 + (900 - 300) / 2.
    wlmtk_workspace_map_window(ws_ptr, w[0]);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 400, 200, 300, 200, wlmtk_window_get_bounding_box(w[0]));
    // Same size again: Cascaded.
    wlmtk_workspace_map_window(ws_ptr, w[1]);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 424, 224, 300, 200, wlmtk_window_get_bounding_box(w[1]));
    // Larger than the usable area: Top-left of it, not under the panel.
    wlmtk_workspace_map_window(ws_ptr, w[2]);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 100, 0, 2000, 900, wlmtk_window_get_bounding_box(w[2]));

    // Requested position, but partly under the panel: Moved into the area.
    wlmtk_window_placement_hint_t hint = { .has_position = true, .x = 20, .y = 10 };
    wlmtk_workspace_map_window_with_hint(ws_ptr, w[3], &hint);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 100, 10, 100, 50, wlmtk_window_get_bounding_box(w[3]));

    // Re-mapping keeps the position.
    wlmtk_workspace_unmap_window(ws_ptr, w[0]);
    wlmtk_workspace_map_window(ws_ptr, w[0]);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 400, 200, 300, 200, wlmtk_window_get_bounding_box(w[0]));

    // A transient: Centered on its parent.
    wlmtk_workspace_unmap_window(ws_ptr, w[3]);
    wlmtk_fake_element_t *fe4 = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe4);
    wlmtk_fake_element_set_dimensions(fe4, 100, 50);
    wlmtk_window_t *w4 = wlmtk_test_window_create(&fe4->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w4);
    hint = (wlmtk_window_placement_hint_t){ .parent_ptr = w[0] };
    wlmtk_workspace_map_window_with_hint(ws_ptr, w4, &hint);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 500, 275, 100, 50, wlmtk_window_get_bounding_box(w4));
    wlmtk_workspace_unmap_window(ws_ptr, w4);

    wlmtk_window_destroy(w4);
    wlmtk_element_destroy(&fe4->element);

    // Exactly at the requested position, also under the panel: A window
    // covering the output (a game in borderless fullscreen).
    wlmtk_fake_element_t *fe5 = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe5);
    wlmtk_fake_element_set_dimensions(fe5, 100, 50);
    wlmtk_window_t *w5 = wlmtk_test_window_create(&fe5->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w5);
    hint = (wlmtk_window_placement_hint_t){
        .has_position = true, .exact = true, .x = 0, .y = 0 };
    wlmtk_workspace_map_window_with_hint(ws_ptr, w5, &hint);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 0, 100, 50, wlmtk_window_get_bounding_box(w5));
    wlmtk_workspace_unmap_window(ws_ptr, w5);
    wlmtk_window_destroy(w5);
    wlmtk_element_destroy(&fe5->element);

    for (int i = 0; i < 3; ++i) wlmtk_workspace_unmap_window(ws_ptr, w[i]);
    for (int i = 0; i < 4; ++i) {
        wlmtk_window_destroy(w[i]);
        wlmtk_element_destroy(&fe[i]->element);
    }
    wlmtk_layer_remove_panel(
        wlmtk_desktop_get_layer(desktop_ptr, WLMTK_DESKTOP_LAYER_TOP),
        &fp_ptr->panel);
    wlmtk_fake_panel_destroy(fp_ptr);
    wlmtk_desktop_remove_workspace(desktop_ptr, ws_ptr);
    wlmtk_workspace_destroy(ws_ptr);
    wlmtk_desktop_destroy(desktop_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Tests that a new window goes to the output under the pointer, also when
 * the pointer is over an element above the windows (a panel, the Dock):
 * Then the window container's last motion is stale, the desktop's is not.
 * Three outputs, one of them below the first.
 */
void test_placement_pointer_output(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output o1 = { .width = 1000, .height = 600, .scale = 1 };
    struct wlr_output o2 = { .width = 1200, .height = 900, .scale = 1.5 };
    struct wlr_output o3 = { .width = 1000, .height = 600, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlmtk_test_wlr_output_init(&o2);
    wlmtk_test_wlr_output_init(&o3);
    wlr_output_layout_add(wlr_output_layout_ptr, &o1, 0, 0);
    wlr_output_layout_add(wlr_output_layout_ptr, &o2, 1000, 0);  // 800x600
    wlr_output_layout_add(wlr_output_layout_ptr, &o3, 0, 600);   // below o1

    struct wlmtk_desktop_style ds = {};
    wlmtk_desktop_t *desktop_ptr = wlmtk_desktop_create(
        NULL, &ds, wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, desktop_ptr);
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_desktop_add_workspace(desktop_ptr, ws_ptr);
    wlmtk_desktop_set_window_placement(
        desktop_ptr, WLMTK_WINDOW_PLACEMENT_CENTER);

    // A panel (like the Dock) on the right of o2, reserving 100 pixels, that
    // takes the pointer.
    wlmtk_panel_positioning_t pp = {
        .desired_width = 100,
        .anchor = WLR_EDGE_RIGHT | WLR_EDGE_TOP | WLR_EDGE_BOTTOM,
        .exclusive_zone = 100 };
    wlmtk_fake_panel_t *fp_ptr = wlmtk_fake_panel_create(&pp);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fp_ptr);
    wlmtk_fake_element_t *pfe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, pfe_ptr);
    wlmtk_fake_element_set_dimensions(pfe_ptr, 100, 600);
    wlmtk_element_set_visible(&pfe_ptr->element, true);
    wlmtk_container_add_element(&fp_ptr->panel.super_container,
                                &pfe_ptr->element);
    wlmtk_element_set_visible(wlmtk_panel_element(&fp_ptr->panel), true);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_layer_add_panel(
                            wlmtk_desktop_get_layer(
                                desktop_ptr, WLMTK_DESKTOP_LAYER_TOP),
                            &fp_ptr->panel, &o2));
    // The desktop's layout (each frame) computes the usable area.
    wlmtk_element_layout(wlmtk_desktop_element(desktop_ptr));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 1000, 0, 700, 600,
        wlmtk_desktop_get_usable_area(desktop_ptr, &o2));

    wlmtk_fake_element_t *fe[3] = {};
    wlmtk_window_t *w[3] = {};
    for (int i = 0; i < 3; ++i) {
        fe[i] = wlmtk_fake_element_create();
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe[i]);
        wlmtk_fake_element_set_dimensions(fe[i], 300, 200);
        w[i] = wlmtk_test_window_create(&fe[i]->element);
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w[i]);
    }
    wlmtk_element_t *de_ptr = wlmtk_desktop_element(desktop_ptr);

    // Pointer on o1, over the (empty) workspace; then over the panel on o2.
    wlmtk_pointer_motion_event_t mev = { .x = 500, .y = 300 };
    wlmtk_element_pointer_motion(de_ptr, &mev);
    mev = (wlmtk_pointer_motion_event_t){ .x = 1750, .y = 300 };
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_element_pointer_motion(de_ptr, &mev));
    BS_TEST_VERIFY_TRUE(test_ptr, pfe_ptr->element.pointer_inside);
    // Centered in o2's usable area (1000..1700), not on o1.
    wlmtk_workspace_map_window(ws_ptr, w[0]);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 1200, 200, 300, 200, wlmtk_window_get_bounding_box(w[0]));

    // Pointer on o3, below o1.
    mev = (wlmtk_pointer_motion_event_t){ .x = 300, .y = 1000 };
    wlmtk_element_pointer_motion(de_ptr, &mev);
    wlmtk_workspace_map_window(ws_ptr, w[1]);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 350, 800, 300, 200, wlmtk_window_get_bounding_box(w[1]));

    // Pointer on o1 again.
    mev = (wlmtk_pointer_motion_event_t){ .x = 10, .y = 10 };
    wlmtk_element_pointer_motion(de_ptr, &mev);
    wlmtk_workspace_map_window(ws_ptr, w[2]);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 350, 200, 300, 200, wlmtk_window_get_bounding_box(w[2]));

    for (int i = 0; i < 3; ++i) {
        wlmtk_workspace_unmap_window(ws_ptr, w[i]);
        wlmtk_window_destroy(w[i]);
        wlmtk_element_destroy(&fe[i]->element);
    }
    wlmtk_layer_remove_panel(
        wlmtk_desktop_get_layer(desktop_ptr, WLMTK_DESKTOP_LAYER_TOP),
        &fp_ptr->panel);
    wlmtk_container_remove_element(&fp_ptr->panel.super_container,
                                   &pfe_ptr->element);
    wlmtk_element_destroy(&pfe_ptr->element);
    wlmtk_fake_panel_destroy(fp_ptr);
    wlmtk_desktop_remove_workspace(desktop_ptr, ws_ptr);
    wlmtk_workspace_destroy(ws_ptr);
    wlmtk_desktop_destroy(desktop_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Tests that entering and leaving fullscreen keep the window activated, and
 * re-establish the keyboard focus chain: A client seeing a de-activation
 * there (a fullscreen SDL or Wine game) minimizes itself.
 */
void test_fullscreen_keeps_activation(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_workspace_enable(ws_ptr, true);
    // Both containers in a parent, like on the desktop.
    wlmtk_container_t parent;
    BS_TEST_VERIFY_TRUE_OR_RETURN(test_ptr, wlmtk_container_init(&parent));
    wlmtk_container_add_element(&parent, wlmtk_workspace_window_element(ws_ptr));
    wlmtk_container_add_element(
        &parent, wlmtk_workspace_fullscreen_element(ws_ptr));

    wlmtk_fake_element_t *fe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr);
    wlmtk_fake_element_set_dimensions(fe_ptr, 100, 100);
    wlmtk_window_t *w = wlmtk_test_window_create(&fe_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);
    wlmtk_workspace_map_window(ws_ptr, w);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w));

    wlmtk_util_test_listener_t activated_listener;
    wlmtk_util_connect_test_listener(
        &wlmtk_window_events(w)->set_activated, &activated_listener);

    // To fullscreen: Never de-activated. Keyboard focus via the fullscreen
    // container.
    wlmtk_window_commit_fullscreen(w, true);
    BS_TEST_VERIFY_EQ(test_ptr, 0, activated_listener.calls);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w));
    BS_TEST_VERIFY_EQ(
        test_ptr,
        &ws_ptr->fullscreen_container,
        wlmtk_window_element(w)->parent_container_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr,
        wlmtk_window_element(w),
        ws_ptr->fullscreen_container.keyboard_focus_element_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr,
        wlmtk_workspace_fullscreen_element(ws_ptr),
        parent.keyboard_focus_element_ptr);

    // Back from fullscreen: Same, via the window container.
    wlmtk_window_commit_fullscreen(w, false);
    BS_TEST_VERIFY_EQ(test_ptr, 0, activated_listener.calls);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w));
    BS_TEST_VERIFY_EQ(
        test_ptr,
        wlmtk_window_element(w),
        ws_ptr->window_container.keyboard_focus_element_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr, NULL,
        ws_ptr->fullscreen_container.keyboard_focus_element_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr,
        wlmtk_workspace_window_element(ws_ptr),
        parent.keyboard_focus_element_ptr);
    wlmtk_util_disconnect_test_listener(&activated_listener);

    wlmtk_workspace_unmap_window(ws_ptr, w);
    wlmtk_window_destroy(w);
    wlmtk_element_destroy(&fe_ptr->element);
    wlmtk_container_remove_element(
        &parent, wlmtk_workspace_fullscreen_element(ws_ptr));
    wlmtk_container_remove_element(
        &parent, wlmtk_workspace_window_element(ws_ptr));
    wlmtk_container_fini(&parent);
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Tests that a fullscreen window is above the others only while activated:
 * A window activated over it (a game started from Steam's Big Picture) is
 * shown above, and the fullscreen window returns on top when activated.
 */
void test_fullscreen_stacking(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output o1 = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlr_output_layout_add(wlr_output_layout_ptr, &o1, 0, 0);
    struct wlr_output o2 = { .width = 800, .height = 600, .scale = 1 };
    wlmtk_test_wlr_output_init(&o2);
    wlr_output_layout_add(wlr_output_layout_ptr, &o2, 1024, 0);
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_workspace_enable(ws_ptr, true);
    wlmtk_container_t *fs_ptr = &ws_ptr->fullscreen_container;
    wlmtk_container_t *wc_ptr = &ws_ptr->window_container;

    // w1: Fullscreen on o1 (the Big Picture).
    wlmtk_fake_element_t *fe1_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe1_ptr);
    wlmtk_fake_element_set_dimensions(fe1_ptr, 100, 100);
    wlmtk_window_t *w1 = wlmtk_test_window_create(&fe1_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w1);
    wlmtk_workspace_map_window(ws_ptr, w1);
    wlmtk_window_commit_fullscreen(w1, true);
    wlmtk_fake_element_set_dimensions(fe1_ptr, 1024, 768);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 0, 1024, 768, wlmtk_window_get_bounding_box(w1));
    BS_TEST_VERIFY_EQ(
        test_ptr, fs_ptr, wlmtk_window_element(w1)->parent_container_ptr);

    // w3: Mapped on o2. Does not overlap: w1 stays above all.
    wlmtk_fake_element_t *fe3_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe3_ptr);
    wlmtk_fake_element_set_dimensions(fe3_ptr, 100, 100);
    wlmtk_window_t *w3 = wlmtk_test_window_create(&fe3_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w3);
    wlmtk_window_placement_hint_t hint = {
        .has_position = true, .x = 1100, .y = 10 };
    wlmtk_workspace_map_window_with_hint(ws_ptr, w3, &hint);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w3));
    BS_TEST_VERIFY_EQ(
        test_ptr, fs_ptr, wlmtk_window_element(w1)->parent_container_ptr);

    // Unmap w3: The fullscreen w1 is the topmost window, gets activated.
    wlmtk_workspace_unmap_window(ws_ptr, w3);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));

    // w2: Mapped on o1 (the game). Above w1, which is right below it.
    wlmtk_fake_element_t *fe2_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe2_ptr);
    wlmtk_fake_element_set_dimensions(fe2_ptr, 100, 100);
    wlmtk_window_t *w2 = wlmtk_test_window_create(&fe2_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w2);
    wlmtk_workspace_map_window(ws_ptr, w2);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w2));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_fullscreen(w1));
    BS_TEST_VERIFY_EQ(
        test_ptr, wc_ptr, wlmtk_window_element(w1)->parent_container_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr,
        wlmtk_dlnode_from_element(wlmtk_window_element(w2)),
        wc_ptr->elements.head_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr,
        wlmtk_dlnode_from_element(wlmtk_window_element(w1)),
        wc_ptr->elements.head_ptr->next_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(w2), ws_ptr->windows.head_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(w1),
        ws_ptr->windows.head_ptr->next_ptr);

    // Activating w1 brings it back above all.
    wlmtk_workspace_activate_window(ws_ptr, w1);
    BS_TEST_VERIFY_EQ(
        test_ptr, fs_ptr, wlmtk_window_element(w1)->parent_container_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(w1), ws_ptr->windows.head_ptr);

    // Activate w2 again, then unmap it: w1 gets activated, back on top.
    wlmtk_workspace_activate_window(ws_ptr, w2);
    BS_TEST_VERIFY_EQ(
        test_ptr, wc_ptr, wlmtk_window_element(w1)->parent_container_ptr);
    wlmtk_workspace_unmap_window(ws_ptr, w2);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_EQ(
        test_ptr, fs_ptr, wlmtk_window_element(w1)->parent_container_ptr);

    // Leaving fullscreen while stacked with the others: Activated, on top.
    wlmtk_workspace_map_window(ws_ptr, w2);
    BS_TEST_VERIFY_EQ(
        test_ptr, wc_ptr, wlmtk_window_element(w1)->parent_container_ptr);
    wlmtk_window_commit_fullscreen(w1, false);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_EQ(
        test_ptr, wc_ptr, wlmtk_window_element(w1)->parent_container_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr,
        wlmtk_dlnode_from_element(wlmtk_window_element(w1)),
        wc_ptr->elements.head_ptr);

    // Unmapping a fullscreen window that is stacked with the others.
    wlmtk_window_commit_fullscreen(w1, true);
    wlmtk_workspace_activate_window(ws_ptr, w2);
    BS_TEST_VERIFY_EQ(
        test_ptr, wc_ptr, wlmtk_window_element(w1)->parent_container_ptr);
    wlmtk_workspace_unmap_window(ws_ptr, w1);
    BS_TEST_VERIFY_EQ(test_ptr, NULL, wlmtk_window_element(w1)->parent_container_ptr);
    BS_TEST_VERIFY_TRUE(test_ptr, bs_dllist_empty(&fs_ptr->elements));

    wlmtk_workspace_unmap_window(ws_ptr, w2);
    wlmtk_window_destroy(w3);
    wlmtk_element_destroy(&fe3_ptr->element);
    wlmtk_window_destroy(w2);
    wlmtk_element_destroy(&fe2_ptr->element);
    wlmtk_window_destroy(w1);
    wlmtk_element_destroy(&fe1_ptr->element);
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Tests that two overlapping fullscreen windows, moved below a window that
 * gets activated over them, keep their order (the topmost one stays right
 * below the activated window).
 */
void test_fullscreen_stacking_order(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output o1 = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlr_output_layout_add(wlr_output_layout_ptr, &o1, 0, 0);
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "t", &_wlmtk_workspace_test_tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_workspace_enable(ws_ptr, true);
    wlmtk_container_t *fs_ptr = &ws_ptr->fullscreen_container;
    wlmtk_container_t *wc_ptr = &ws_ptr->window_container;

    // Two fullscreen windows on o1.
    wlmtk_fake_element_t *fe_ptr[3];
    wlmtk_window_t *w[3];
    for (int i = 0; i < 3; ++i) {
        fe_ptr[i] = wlmtk_fake_element_create();
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr[i]);
        wlmtk_fake_element_set_dimensions(fe_ptr[i], 100, 100);
        w[i] = wlmtk_test_window_create(&fe_ptr[i]->element);
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w[i]);
    }
    for (int i = 0; i < 2; ++i) {
        wlmtk_workspace_map_window(ws_ptr, w[i]);
        wlmtk_window_commit_fullscreen(w[i], true);
        wlmtk_fake_element_set_dimensions(fe_ptr[i], 1024, 768);
    }
    // w[0] went below w[1] when w[1] was mapped: Activated, it is back.
    wlmtk_workspace_activate_window(ws_ptr, w[0]);
    for (int i = 0; i < 2; ++i) {
        BS_TEST_VERIFY_EQ_OR_RETURN(
            test_ptr, fs_ptr, wlmtk_window_element(w[i])->parent_container_ptr);
    }
    // Their order, top first.
    wlmtk_window_t *top_ptr = wlmtk_window_from_element(
        wlmtk_element_from_dlnode(fs_ptr->elements.head_ptr));
    wlmtk_window_t *bottom_ptr = top_ptr == w[0] ? w[1] : w[0];

    // A window over them (a dialog): Both right below it, in their order.
    wlmtk_workspace_map_window(ws_ptr, w[2]);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w[2]));
    BS_TEST_VERIFY_TRUE(test_ptr, bs_dllist_empty(&fs_ptr->elements));
    bs_dllist_node_t *n_ptr = wc_ptr->elements.head_ptr;
    BS_TEST_VERIFY_EQ_OR_RETURN(
        test_ptr, wlmtk_dlnode_from_element(wlmtk_window_element(w[2])), n_ptr);
    BS_TEST_VERIFY_EQ_OR_RETURN(
        test_ptr, wlmtk_dlnode_from_element(wlmtk_window_element(top_ptr)),
        n_ptr->next_ptr);
    BS_TEST_VERIFY_EQ_OR_RETURN(
        test_ptr, wlmtk_dlnode_from_element(wlmtk_window_element(bottom_ptr)),
        n_ptr->next_ptr->next_ptr);
    BS_TEST_VERIFY_EQ_OR_RETURN(
        test_ptr, wlmtk_dlnode_from_window(w[2]), ws_ptr->windows.head_ptr);
    BS_TEST_VERIFY_EQ_OR_RETURN(
        test_ptr, wlmtk_dlnode_from_window(top_ptr),
        ws_ptr->windows.head_ptr->next_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr, wlmtk_dlnode_from_window(bottom_ptr),
        ws_ptr->windows.head_ptr->next_ptr->next_ptr);

    for (int i = 2; i >= 0; --i) {
        wlmtk_workspace_unmap_window(ws_ptr, w[i]);
        wlmtk_window_destroy(w[i]);
        wlmtk_element_destroy(&fe_ptr[i]->element);
    }
    wlmtk_workspace_destroy(ws_ptr);
    wl_display_destroy(display_ptr);
}

/* == End of workspace.c =================================================== */
