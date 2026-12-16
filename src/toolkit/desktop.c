/* ========================================================================= */
/**
 * @file desktop.c
 *
 * @copyright
 * Copyright (c) 2026 Philipp Kaeser (kaeser@gubbe.ch)
 * Copyright 2024 Google LLC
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

#include "desktop.h"

#include <libbase/libbase.h>
#include <stdlib.h>
#include <wayland-util.h>
#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/edges.h>
#undef WLR_USE_UNSTABLE

#include "container.h"
#include "input.h"
#include "panel.h"
#include "rectangle.h"
#include "test.h"  // IWYU pragma: keep
#include "tile.h"
#include "util.h"
#include "window.h"
#include "workspace.h"

struct wlr_keyboard_key_event;

/* == Declarations ========================================================= */

/** State of the desktop element. */
struct _wlmtk_desktop_t {
    /** The desktop's container: Holds workspaces, layers and the curtain. */
    wlmtk_container_t         container;
    /** Overwritten virtual method table before extending ig. */
    wlmtk_element_vmt_t       orig_super_element_vmt;
    /** Extents to be used by desktop. */
    struct wlr_box            extents;

    /** Events availabe of the desktop. */
    wlmtk_desktop_events_t    events;
    /** Desktop's style. */
    struct wlmtk_desktop_style style;

    /** Whether the desktop is currently locked. */
    bool                      locked;
    /**
     * The lock's element. Shown on top of
     * @ref wlmtk_desktop_t::curtain_rectangle_ptr.
     */
    wlmtk_element_t           *lock_element_ptr;

    /** Curtain element: Permit dimming or hiding everything. */
    wlmtk_rectangle_t         *curtain_rectangle_ptr;
    /** Background element: Behind @ref WLMTK_DESKTOP_LAYER_BACKGROUND. */
    wlmtk_rectangle_t         *background_rectangle_ptr;

    /** List of workspaces attached to desktop. @see wlmtk_workspace_t::dlnode. */
    bs_dllist_t               workspaces;
    /** Currently-active workspace. */
    wlmtk_workspace_t         *current_workspace_ptr;
    /** The window containers of all workspaces. */
    wlmtk_container_t         workspace_window_container;
    /** Holds the fullscreen elements of each workspace. */
    wlmtk_container_t         workspace_fullscreen_container;
    /** See @ref wlmtk_desktop_set_overview. NULL if none. */
    wlmtk_element_t           *overview_element_ptr;

    /** Listener for wlr_output_layout::events.change. */
    struct wl_listener        output_layout_change_listener;

    /** The wlr layers available in this desktop. */
    wlmtk_layer_t            *layer_ptrs[WLMTK_DESKTOP_LAYER_OVERLAY + 1];

    // Elements below not owned by wlmtk_desktop_t.
    /** wlroots output layout. */
    struct wlr_output_layout  *wlr_output_layout_ptr;
    /** Policy for placing new windows. */
    wlmtk_window_placement_t  window_placement;
    /** Whether windows get activated when the pointer enters them. */
    bool                      focus_follows_pointer;
};

static void _wlmtk_desktop_element_layout(wlmtk_element_t *element_ptr);

static void _wlmtk_desktop_refresh_shown(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *preferred_ptr);
static void _wlmtk_desktop_enumerate_workspaces(wlmtk_desktop_t *desktop_ptr);
static void _wlmtk_desktop_switch_to_neighbor_workspace(
    wlmtk_desktop_t *desktop_ptr,
    bool next);
static void _wlmtk_desktop_destroy_workspace(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr);

static bool _wlmtk_desktop_element_pointer_accepts_motion(
    wlmtk_element_t *element_ptr,
    wlmtk_pointer_motion_event_t *motion_event_ptr);
static bool _wlmtk_desktop_element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr);
static bool _wlmtk_desktop_element_pointer_axis(
    wlmtk_element_t *element_ptr,
    struct wlr_pointer_axis_event *wlr_pointer_axis_event_ptr);
static bool _wlmtk_desktop_element_keyboard_event(
    wlmtk_element_t *element_ptr,
    struct wlr_keyboard_key_event *wlr_keyboard_key_event_ptr);

static void _wlmtk_desktop_handle_output_layout_change(
    struct wl_listener *listener_ptr,
    void *data_ptr);

static bool _wlmtk_desktop_window_set_style(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr);
static bool _wlmtk_desktop_workspace_set_style(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr);

/** Virtual method table for the container's super class: Element. */
static const wlmtk_element_vmt_t _wlmtk_desktop_element_vmt = {
    .layout = _wlmtk_desktop_element_layout,
    .pointer_accepts_motion = _wlmtk_desktop_element_pointer_accepts_motion,
    .pointer_button = _wlmtk_desktop_element_pointer_button,
    .pointer_axis = _wlmtk_desktop_element_pointer_axis,
    .keyboard_event = _wlmtk_desktop_element_keyboard_event,
};

/** Arg for iterators that are setting the style. */
struct _wlmtk_desktop_set_style_arg {
    /** Reference to the window's style. */
    wlmtk_window_style_ref_t  *window_style_ref_ptr;
    /** Reference to the menu's style. */
    wlmtk_menu_style_ref_t    *menu_style_ref_ptr;
};

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmtk_desktop_t *wlmtk_desktop_create(
    struct wlr_scene *wlr_scene_ptr,
    const struct wlmtk_desktop_style *style_ptr,
    struct wlr_output_layout *wlr_output_layout_ptr)
{
    wlmtk_desktop_t *desktop_ptr = logged_calloc(1, sizeof(wlmtk_desktop_t));
    if (NULL == desktop_ptr) return NULL;
    desktop_ptr->style = *style_ptr;
    desktop_ptr->wlr_output_layout_ptr = wlr_output_layout_ptr;

    if (NULL != wlr_scene_ptr) {
        if (!wlmtk_container_init_attached(
                &desktop_ptr->container,
                &wlr_scene_ptr->tree)) {
            wlmtk_desktop_destroy(desktop_ptr);
            return NULL;
        }
    } else {
        if (!wlmtk_container_init(&desktop_ptr->container)) {
            wlmtk_desktop_destroy(desktop_ptr);
            return NULL;
        }
    }
    wlmtk_element_set_visible(&desktop_ptr->container.super_element, true);
    desktop_ptr->orig_super_element_vmt = wlmtk_element_extend(
        &desktop_ptr->container.super_element,
        &_wlmtk_desktop_element_vmt);

    // Before the layers: they hold a pointer to it.
    wl_signal_init(&desktop_ptr->events.usable_area_changed);
    for (int i = 0; i <= WLMTK_DESKTOP_LAYER_OVERLAY; ++i) {
        wlmtk_layer_t *layer_ptr = wlmtk_layer_create(wlr_output_layout_ptr);
        if (NULL == layer_ptr) {
            wlmtk_desktop_destroy(desktop_ptr);
            return NULL;
        }
        wlmtk_element_set_visible(wlmtk_layer_element(layer_ptr), true);
        wlmtk_container_add_element(
            &desktop_ptr->container, wlmtk_layer_element(layer_ptr));
        desktop_ptr->layer_ptrs[i] = layer_ptr;
    }

    if (!wlmtk_container_init(&desktop_ptr->workspace_window_container)) {
        wlmtk_desktop_destroy(desktop_ptr);
        return NULL;
    }
    wlmtk_element_set_visible(
        &desktop_ptr->workspace_window_container.super_element,
        true);
    // Windows are above the bottom layer, as layer-shell has it: Its
    // surfaces are "below shell surfaces" (and above the background).
    wlmtk_layer_t *bottom_layer_ptr = wlmtk_desktop_get_layer(
        desktop_ptr, WLMTK_DESKTOP_LAYER_BOTTOM);
    wlmtk_container_add_element_atop(
        &desktop_ptr->container,
        wlmtk_layer_element(bottom_layer_ptr),
        &desktop_ptr->workspace_window_container.super_element);

    if (!wlmtk_container_init(&desktop_ptr->workspace_fullscreen_container)) {
        wlmtk_desktop_destroy(desktop_ptr);
        return NULL;
    }
    wlmtk_element_set_visible(
        &desktop_ptr->workspace_fullscreen_container.super_element,
        true);
    // Fullscreen windows are above the top layer and below the overlay
    // layer, as layer-shell has it: "top" is "below fullscreen", so an
    // on-screen keyboard, a touch gamepad or the task list (overlay) stays
    // visible over a fullscreen game.
    wlmtk_layer_t *top_layer_ptr = wlmtk_desktop_get_layer(
        desktop_ptr, WLMTK_DESKTOP_LAYER_TOP);
    wlmtk_container_add_element_atop(
        &desktop_ptr->container,
        wlmtk_layer_element(top_layer_ptr),
        &desktop_ptr->workspace_fullscreen_container.super_element);

    desktop_ptr->curtain_rectangle_ptr = wlmtk_rectangle_create(
        desktop_ptr->extents.width, desktop_ptr->extents.height, 0xff000020);
    if (NULL == desktop_ptr->curtain_rectangle_ptr) {
        wlmtk_desktop_destroy(desktop_ptr);
        return NULL;
    }
    wlmtk_container_add_element(
        &desktop_ptr->container,
        wlmtk_rectangle_element(desktop_ptr->curtain_rectangle_ptr));

    desktop_ptr->background_rectangle_ptr = wlmtk_rectangle_create(
        desktop_ptr->extents.width,
        desktop_ptr->extents.height,
        desktop_ptr->style.background_color);
    if (NULL == desktop_ptr->background_rectangle_ptr) {
        wlmtk_desktop_destroy(desktop_ptr);
        return NULL;
    }
    wlmtk_element_set_visible(
        wlmtk_rectangle_element(desktop_ptr->background_rectangle_ptr),
        true);
    wlmtk_container_add_element_atop(
        &desktop_ptr->container,
        NULL,
        wlmtk_rectangle_element(desktop_ptr->background_rectangle_ptr));

    wlmtk_util_connect_listener_signal(
        &wlr_output_layout_ptr->events.change,
        &desktop_ptr->output_layout_change_listener,
        _wlmtk_desktop_handle_output_layout_change);
    _wlmtk_desktop_handle_output_layout_change(
        &desktop_ptr->output_layout_change_listener,
        wlr_output_layout_ptr);

    wl_signal_init(&desktop_ptr->events.workspace_changed);
    wl_signal_init(&desktop_ptr->events.unlock_event);
    wl_signal_init(&desktop_ptr->events.window_mapped);
    wl_signal_init(&desktop_ptr->events.window_unmapped);
    wl_signal_init(&desktop_ptr->events.window_transferred);
    wl_signal_init(&desktop_ptr->events.window_move_begin);
    wl_signal_init(&desktop_ptr->events.window_move_motion);
    wl_signal_init(&desktop_ptr->events.window_move_end);
    wl_signal_init(&desktop_ptr->events.window_resize_end);
    return desktop_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_destroy(wlmtk_desktop_t *desktop_ptr)
{
    wlmtk_util_disconnect_listener(
        &desktop_ptr->output_layout_change_listener);

    bs_dllist_for_each(
        &desktop_ptr->workspaces,
        _wlmtk_desktop_destroy_workspace,
        desktop_ptr);
    if (desktop_ptr->workspace_window_container.super_element.parent_container_ptr) {
        wlmtk_container_remove_element(
            &desktop_ptr->container,
            &desktop_ptr->workspace_window_container.super_element);
    }
    wlmtk_container_fini(&desktop_ptr->workspace_window_container);
    if (desktop_ptr->workspace_fullscreen_container.super_element.parent_container_ptr) {
        wlmtk_container_remove_element(
            &desktop_ptr->container,
            &desktop_ptr->workspace_fullscreen_container.super_element);
    }
    wlmtk_container_fini(&desktop_ptr->workspace_fullscreen_container);

    for (int i = 0; i <= WLMTK_DESKTOP_LAYER_OVERLAY; ++i) {
        if (NULL == desktop_ptr->layer_ptrs[i]) continue;
        wlmtk_container_remove_element(
            &desktop_ptr->container,
            wlmtk_layer_element(desktop_ptr->layer_ptrs[i]));
        wlmtk_layer_destroy(desktop_ptr->layer_ptrs[i]);
        desktop_ptr->layer_ptrs[i] = NULL;
    }

    if (NULL != desktop_ptr->background_rectangle_ptr) {
        wlmtk_container_remove_element(
            &desktop_ptr->container,
            wlmtk_rectangle_element(desktop_ptr->background_rectangle_ptr));

        wlmtk_rectangle_destroy(desktop_ptr->background_rectangle_ptr);
        desktop_ptr->background_rectangle_ptr = NULL;
    }

    if (NULL != desktop_ptr->curtain_rectangle_ptr) {
        wlmtk_container_remove_element(
            &desktop_ptr->container,
            wlmtk_rectangle_element(desktop_ptr->curtain_rectangle_ptr));

        wlmtk_rectangle_destroy(desktop_ptr->curtain_rectangle_ptr);
        desktop_ptr->curtain_rectangle_ptr = NULL;
    }

    wlmtk_container_fini(&desktop_ptr->container);

    free(desktop_ptr);
}

/* ------------------------------------------------------------------------- */
wlmtk_desktop_events_t *wlmtk_desktop_events(wlmtk_desktop_t *desktop_ptr)
{
    return &desktop_ptr->events;
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_add_workspace(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr)
{
    BS_ASSERT(NULL == wlmtk_workspace_get_desktop(workspace_ptr));

    bs_dllist_push_back(
        &desktop_ptr->workspaces,
        wlmtk_dlnode_from_workspace(workspace_ptr));
    wlmtk_container_add_element(
        &desktop_ptr->workspace_window_container,
        wlmtk_workspace_window_element(workspace_ptr));
    wlmtk_container_add_element(
        &desktop_ptr->workspace_fullscreen_container,
        wlmtk_workspace_fullscreen_element(workspace_ptr));

    wlmtk_workspace_set_shown(workspace_ptr, false);
    wlmtk_workspace_set_desktop(workspace_ptr, desktop_ptr);
    _wlmtk_desktop_enumerate_workspaces(desktop_ptr);

    if (NULL == desktop_ptr->current_workspace_ptr) {
        wlmtk_desktop_switch_to_workspace(desktop_ptr, workspace_ptr);
    } else {
        _wlmtk_desktop_refresh_shown(desktop_ptr, NULL);
        wl_signal_emit(&desktop_ptr->events.workspace_changed, workspace_ptr);
    }
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_remove_workspace(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr)
{
    BS_ASSERT(desktop_ptr == wlmtk_workspace_get_desktop(workspace_ptr));
    wlmtk_workspace_t *next_ptr = NULL;
    if (desktop_ptr->current_workspace_ptr == workspace_ptr) {
        next_ptr = wlmtk_desktop_neighbor_workspace(workspace_ptr, true);
        if (NULL == next_ptr) {
            next_ptr = wlmtk_desktop_neighbor_workspace(workspace_ptr, false);
        }
    }

    wlmtk_workspace_set_desktop(workspace_ptr, NULL);
    bs_dllist_remove(
        &desktop_ptr->workspaces,
        wlmtk_dlnode_from_workspace(workspace_ptr));
    wlmtk_container_remove_element(
        &desktop_ptr->workspace_fullscreen_container,
        wlmtk_workspace_fullscreen_element(workspace_ptr));
    wlmtk_container_remove_element(
        &desktop_ptr->workspace_window_container,
        wlmtk_workspace_window_element(workspace_ptr));
    wlmtk_workspace_set_shown(workspace_ptr, false);
    _wlmtk_desktop_enumerate_workspaces(desktop_ptr);

    if (desktop_ptr->current_workspace_ptr == workspace_ptr) {
        if (NULL == next_ptr) {
            next_ptr = wlmtk_workspace_from_dlnode(
                desktop_ptr->workspaces.head_ptr);
        }
        wlmtk_desktop_switch_to_workspace(desktop_ptr, next_ptr);
    } else {
        _wlmtk_desktop_refresh_shown(desktop_ptr, NULL);
        wl_signal_emit(&desktop_ptr->events.workspace_changed, NULL);
    }
}

/* ------------------------------------------------------------------------- */
wlmtk_workspace_t *wlmtk_desktop_get_current_workspace(wlmtk_desktop_t *desktop_ptr)
{
    return desktop_ptr->current_workspace_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_switch_to_workspace(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr)
{
    wlmtk_workspace_t *former_ptr = desktop_ptr->current_workspace_ptr;
    if (former_ptr == workspace_ptr) return;

    desktop_ptr->current_workspace_ptr = workspace_ptr;
    _wlmtk_desktop_refresh_shown(desktop_ptr, workspace_ptr);
    if (NULL != workspace_ptr) {
        BS_ASSERT(desktop_ptr == wlmtk_workspace_get_desktop(workspace_ptr));
        if (NULL != former_ptr) wlmtk_workspace_enable(former_ptr, false);
        // Locked: The unlock enables the current workspace.
        if (!desktop_ptr->locked) wlmtk_workspace_enable(workspace_ptr, true);
    }

    wl_signal_emit(
        &desktop_ptr->events.workspace_changed,
        desktop_ptr->current_workspace_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_show_workspace(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr)
{
    if (wlmtk_workspace_shown(workspace_ptr)) return;
    if (wlmtk_workspace_get_wlr_output(desktop_ptr->current_workspace_ptr) ==
        wlmtk_workspace_get_wlr_output(workspace_ptr)) {
        wlmtk_desktop_switch_to_workspace(desktop_ptr, workspace_ptr);
        return;
    }
    _wlmtk_desktop_refresh_shown(desktop_ptr, workspace_ptr);
    wl_signal_emit(&desktop_ptr->events.workspace_changed, workspace_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_set_workspace_output(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr)
{
    if (wlmtk_workspace_get_wlr_output(workspace_ptr) == wlr_output_ptr) return;
    wlmtk_workspace_set_wlr_output(workspace_ptr, wlr_output_ptr);
    _wlmtk_desktop_enumerate_workspaces(desktop_ptr);
    _wlmtk_desktop_refresh_shown(desktop_ptr, NULL);
    wl_signal_emit(&desktop_ptr->events.workspace_changed, NULL);
}

/* ------------------------------------------------------------------------- */
bool wlmtk_desktop_set_workspace_name(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr,
    const char *name_ptr)
{
    if (!wlmtk_workspace_set_name(workspace_ptr, name_ptr)) return false;
    wl_signal_emit(&desktop_ptr->events.workspace_changed, workspace_ptr);
    return true;
}

/* ------------------------------------------------------------------------- */
wlmtk_workspace_t *wlmtk_desktop_get_shown_workspace(
    wlmtk_desktop_t *desktop_ptr,
    struct wlr_output *wlr_output_ptr)
{
    for (bs_dllist_node_t *dlnode_ptr = desktop_ptr->workspaces.head_ptr;
         NULL != dlnode_ptr;
         dlnode_ptr = dlnode_ptr->next_ptr) {
        wlmtk_workspace_t *ws_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
        struct wlr_output *o_ptr = wlmtk_workspace_get_wlr_output(ws_ptr);
        if (wlmtk_workspace_shown(ws_ptr) &&
            (NULL == o_ptr || o_ptr == wlr_output_ptr)) return ws_ptr;
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
wlmtk_workspace_t *wlmtk_desktop_neighbor_workspace(
    wlmtk_workspace_t *workspace_ptr,
    bool next)
{
    bs_dllist_node_t *dlnode_ptr = wlmtk_dlnode_from_workspace(workspace_ptr);
    do {
        dlnode_ptr = next ? dlnode_ptr->next_ptr : dlnode_ptr->prev_ptr;
    } while (NULL != dlnode_ptr &&
             wlmtk_workspace_get_wlr_output(
                 wlmtk_workspace_from_dlnode(dlnode_ptr)) !=
             wlmtk_workspace_get_wlr_output(workspace_ptr));
    return wlmtk_workspace_from_dlnode(dlnode_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_move_workspace(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_workspace_t *before_ptr)
{
    if (workspace_ptr == before_ptr) return;
    bs_dllist_node_t *dlnode_ptr = wlmtk_dlnode_from_workspace(workspace_ptr);
    bs_dllist_remove(&desktop_ptr->workspaces, dlnode_ptr);
    if (NULL != before_ptr) {
        bs_dllist_insert_node_before(
            &desktop_ptr->workspaces,
            wlmtk_dlnode_from_workspace(before_ptr),
            dlnode_ptr);
    } else {
        bs_dllist_push_back(&desktop_ptr->workspaces, dlnode_ptr);
    }
    _wlmtk_desktop_enumerate_workspaces(desktop_ptr);
    wl_signal_emit(&desktop_ptr->events.workspace_changed, NULL);
}

/* ------------------------------------------------------------------------- */
wlmtk_workspace_t *wlmtk_desktop_vacate_last_workspace(
    wlmtk_desktop_t *desktop_ptr)
{
    wlmtk_workspace_t *ws_ptr = desktop_ptr->current_workspace_ptr;
    if (NULL == ws_ptr) return NULL;
    wlmtk_workspace_t *next_ws_ptr;
    while (NULL != (next_ws_ptr = wlmtk_desktop_neighbor_workspace(
                        ws_ptr, true))) {
        ws_ptr = next_ws_ptr;
    }
    // Guard clause: Must have further workspaces.
    wlmtk_workspace_t *prev_ws_ptr = wlmtk_desktop_neighbor_workspace(
        ws_ptr, false);
    if (NULL == prev_ws_ptr) return NULL;

    // Like Window Maker: On the last workspace, switch to the one before.
    if (ws_ptr == desktop_ptr->current_workspace_ptr) {
        wlmtk_desktop_switch_to_workspace(desktop_ptr, prev_ws_ptr);
    }

    // Windows still on it go to the workspace before. Rather than refusing
    // to destroy the workspace, without a way to tell why.
    bs_dllist_t *windows_ptr = wlmtk_workspace_get_windows_dllist(ws_ptr);
    while (!bs_dllist_empty(windows_ptr)) {
        wlmtk_window_t *window_ptr = wlmtk_window_from_dlnode(
            windows_ptr->head_ptr);
        wlmtk_workspace_transfer_window(window_ptr, prev_ws_ptr);
    }
    return ws_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_switch_to_next_workspace(wlmtk_desktop_t *desktop_ptr)
{
    _wlmtk_desktop_switch_to_neighbor_workspace(desktop_ptr, true);
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_switch_to_previous_workspace(wlmtk_desktop_t *desktop_ptr)
{
    _wlmtk_desktop_switch_to_neighbor_workspace(desktop_ptr, false);
}

/* ------------------------------------------------------------------------- */
wlmtk_workspace_t *wlmtk_desktop_get_workspace_at(
    wlmtk_desktop_t *desktop_ptr,
    size_t index)
{
    wlmtk_workspace_t *ws_ptr = desktop_ptr->current_workspace_ptr;
    if (NULL == ws_ptr) return NULL;
    wlmtk_workspace_t *prev_ws_ptr;
    while (NULL != (prev_ws_ptr = wlmtk_desktop_neighbor_workspace(
                        ws_ptr, false))) {
        ws_ptr = prev_ws_ptr;
    }
    for (; NULL != ws_ptr && 0 < index; --index) {
        ws_ptr = wlmtk_desktop_neighbor_workspace(ws_ptr, true);
    }
    return ws_ptr;
}

/* ------------------------------------------------------------------------- */
bool wlmtk_desktop_switch_to_workspace_at(
    wlmtk_desktop_t *desktop_ptr,
    size_t index)
{
    wlmtk_workspace_t *workspace_ptr = wlmtk_desktop_get_workspace_at(
        desktop_ptr, index);
    if (NULL == workspace_ptr) return false;
    wlmtk_desktop_switch_to_workspace(desktop_ptr, workspace_ptr);
    return true;
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_for_each_workspace(
    wlmtk_desktop_t *desktop_ptr,
    void (*func)(bs_dllist_node_t *dlnode_ptr, void *ud_ptr),
    void *ud_ptr)
{
    bs_dllist_for_each(&desktop_ptr->workspaces, func, ud_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmtk_desktop_lock(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_element_t *element_ptr)
{
    if (desktop_ptr->locked) {
        if (NULL != desktop_ptr->lock_element_ptr) {
            bs_log(BS_WARNING, "Desktop already locked by element %p",
                   desktop_ptr->lock_element_ptr);
            return false;
        }

        // Locked, but the earlier lock was abandoned (eg. its client died).
        // The session remains locked; the new lock element takes over.
        desktop_ptr->lock_element_ptr = element_ptr;
        wlmtk_container_add_element(
            &desktop_ptr->container,
            desktop_ptr->lock_element_ptr);
        return true;
    }
    desktop_ptr->lock_element_ptr = element_ptr;

    // A grab held through the desktop (an open menu, a move) would keep
    // routing the pointer to its element, below the lock.
    wlmtk_element_pointer_grab_cancel(&desktop_ptr->container.super_element);
    wlmtk_workspace_enable(desktop_ptr->current_workspace_ptr, false);

    wlmtk_rectangle_set_size(
        desktop_ptr->curtain_rectangle_ptr,
        desktop_ptr->extents.width, desktop_ptr->extents.height);
    wlmtk_element_set_visible(
        wlmtk_rectangle_element(desktop_ptr->curtain_rectangle_ptr),
        true);

    wlmtk_container_add_element(
        &desktop_ptr->container,
        desktop_ptr->lock_element_ptr);

    desktop_ptr->locked = true;
    return true;
}

/* ------------------------------------------------------------------------- */
bool wlmtk_desktop_unlock(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_element_t *element_ptr)
{
    // Guard clause: Not locked => nothing to do.
    if (!desktop_ptr->locked) return false;
    if (element_ptr != desktop_ptr->lock_element_ptr) {
        bs_log(BS_ERROR, "Lock held by element %p, attempted to unlock by %p",
               desktop_ptr->lock_element_ptr, element_ptr);
        return false;
    }

    wlmtk_desktop_lock_unreference(desktop_ptr, element_ptr);
    desktop_ptr->locked = false;

    wlmtk_element_set_visible(
        wlmtk_rectangle_element(desktop_ptr->curtain_rectangle_ptr),
        false);

    wl_signal_emit(&desktop_ptr->events.unlock_event, NULL);

    wlmtk_workspace_enable(desktop_ptr->current_workspace_ptr, true);
    return true;
}

/* ------------------------------------------------------------------------- */
bool wlmtk_desktop_locked(wlmtk_desktop_t *desktop_ptr)
{
    return desktop_ptr->locked;
}

/* ------------------------------------------------------------------------- */
bool wlmtk_desktop_lock_held(wlmtk_desktop_t *desktop_ptr)
{
    return desktop_ptr->locked && NULL != desktop_ptr->lock_element_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_lock_unreference(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_element_t *element_ptr)
{
    if (element_ptr != desktop_ptr->lock_element_ptr) return;

    wlmtk_container_remove_element(
        &desktop_ptr->container,
        desktop_ptr->lock_element_ptr);
    desktop_ptr->lock_element_ptr = NULL;
}

/* ------------------------------------------------------------------------- */
struct wlr_box wlmtk_desktop_get_usable_area(
    wlmtk_desktop_t *desktop_ptr,
    struct wlr_output *wlr_output_ptr)
{
    // The desktop's layout computes it, across all layers, and stores it as
    // the workspaces' maximization extents.
    if (NULL == desktop_ptr->current_workspace_ptr) return (struct wlr_box){};
    return wlmtk_workspace_get_maximize_extents(
        desktop_ptr->current_workspace_ptr, wlr_output_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_set_window_placement(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_window_placement_t placement)
{
    desktop_ptr->window_placement = placement;
}

/* ------------------------------------------------------------------------- */
wlmtk_window_placement_t wlmtk_desktop_get_window_placement(
    wlmtk_desktop_t *desktop_ptr)
{
    return desktop_ptr->window_placement;
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_set_focus_follows_pointer(
    wlmtk_desktop_t *desktop_ptr,
    bool follows)
{
    desktop_ptr->focus_follows_pointer = follows;
}

/* ------------------------------------------------------------------------- */
bool wlmtk_desktop_get_focus_follows_pointer(wlmtk_desktop_t *desktop_ptr)
{
    return desktop_ptr->focus_follows_pointer;
}

/* ------------------------------------------------------------------------- */
void wlmtk_desktop_set_overview(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_element_t *element_ptr)
{
    if (desktop_ptr->overview_element_ptr == element_ptr) return;
    if (NULL != desktop_ptr->overview_element_ptr) {
        wlmtk_container_remove_element(
            &desktop_ptr->container, desktop_ptr->overview_element_ptr);
    }
    desktop_ptr->overview_element_ptr = element_ptr;
    if (NULL != element_ptr) {
        wlmtk_container_add_element_atop(
            &desktop_ptr->container,
            &desktop_ptr->workspace_window_container.super_element,
            element_ptr);
    }
    wlmtk_element_set_visible(
        &desktop_ptr->workspace_window_container.super_element,
        NULL == element_ptr);
    wlmtk_element_set_visible(
        &desktop_ptr->workspace_fullscreen_container.super_element,
        NULL == element_ptr);
}

/* ------------------------------------------------------------------------- */
wlmtk_element_t *wlmtk_desktop_element(wlmtk_desktop_t *desktop_ptr)
{
    return &desktop_ptr->container.super_element;
}

/* ------------------------------------------------------------------------- */
bool wlmtk_desktop_set_style(
    wlmtk_desktop_t *desktop_ptr,
    const struct wlmtk_desktop_style *style_ptr,
    wlmtk_window_style_ref_t *window_style_ref_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr)
{
    desktop_ptr->style = *style_ptr;
    wlmtk_rectangle_set_color(
        desktop_ptr->background_rectangle_ptr,
        desktop_ptr->style.background_color);

    struct _wlmtk_desktop_set_style_arg arg = {
        .window_style_ref_ptr = window_style_ref_ptr,
        .menu_style_ref_ptr = menu_style_ref_ptr
    };

    return bs_dllist_all(
        &desktop_ptr->workspaces,
        _wlmtk_desktop_workspace_set_style,
        &arg);
}

/* ------------------------------------------------------------------------- */
wlmtk_layer_t *wlmtk_desktop_get_layer(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_desktop_layer_t layer)
{
    BS_ASSERT(0 <= layer && layer <= WLMTK_DESKTOP_LAYER_OVERLAY);
    return desktop_ptr->layer_ptrs[layer];
}

/* ------------------------------------------------------------------------- */
struct wlr_box wlmtk_desktop_get_dock_area(
    wlmtk_desktop_t *desktop_ptr,
    struct wlr_output *wlr_output_ptr)
{
    struct wlr_box area;
    wlr_output_layout_get_box(
        desktop_ptr->wlr_output_layout_ptr, wlr_output_ptr, &area);
    for (int i = 0; i < WLMTK_DESKTOP_LAYER_OVERLAY + 1; ++i) {
        wlmtk_layer_subtract_full_edge(
            desktop_ptr->layer_ptrs[i], wlr_output_ptr, &area);
    }
    return area;
}

/* ------------------------------------------------------------------------- */
bool wlmtk_desktop_pointer_is_grabbed(wlmtk_desktop_t *desktop_ptr)
{
    return NULL != desktop_ptr->container.pointer_grab_element_ptr;
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/**
 * Lays out the desktop elements: (re)configures layers, and update extents.
 *
 * @param element_ptr
 */
void _wlmtk_desktop_element_layout(wlmtk_element_t *element_ptr)
{
    wlmtk_desktop_t *desktop_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_desktop_t, container.super_element);

    // Process each output.
    bool changed = false;
    struct wlr_output_layout_output *wlr_output_layout_output_ptr;
    wl_list_for_each(
        wlr_output_layout_output_ptr,
        &desktop_ptr->wlr_output_layout_ptr->outputs,
        link) {

        // Process each layer: An updated panel may affect positioning within
        // other layers, and the workspace maximization area.
        struct wlr_box usable_area;
        wlr_output_layout_get_box(
            desktop_ptr->wlr_output_layout_ptr,
            wlr_output_layout_output_ptr->output, &usable_area);
        // As within a layer, first the panels that span a full edge, in all
        // layers: Their exclusive zones count for the other panels of every
        // layer (eg. the appicons, in the bottom layer, stay above a shelf
        // across the bottom in the top layer).
        struct wlr_box dock_area;
        for (int pass = 0; pass < 2; ++pass) {
            dock_area = usable_area;
            for (int i = 0; i < WLMTK_DESKTOP_LAYER_OVERLAY + 1; ++i) {
                wlmtk_layer_reconfigure_output_pass(
                    desktop_ptr->layer_ptrs[i],
                    wlr_output_layout_output_ptr->output,
                    &usable_area,
                    0 == pass ? NULL : &dock_area);
            }
        }

        // Signals usable_area_changed only when the area changed (a panel
        // without exclusive zone does not change it).
        if (NULL != desktop_ptr->current_workspace_ptr) {
            struct wlr_box old_area = wlmtk_workspace_get_maximize_extents(
                desktop_ptr->current_workspace_ptr,
                wlr_output_layout_output_ptr->output);
            if (!wlr_box_equal(&old_area, &usable_area)) changed = true;
        }

        for (bs_dllist_node_t *node_ptr = desktop_ptr->workspaces.head_ptr;
             node_ptr != NULL;
             node_ptr = bs_dllist_node_iterator_forward(node_ptr)) {
            wlmtk_workspace_t *ws_ptr = wlmtk_workspace_from_dlnode(node_ptr);
            wlmtk_workspace_set_maximize_extents(
                ws_ptr,
                wlr_output_layout_output_ptr->output,
                &usable_area);
        }
    }
    desktop_ptr->orig_super_element_vmt.layout(element_ptr);
    if (changed) {
        wl_signal_emit(&desktop_ptr->events.usable_area_changed, NULL);
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Has one workspace shown per output: `preferred_ptr`, then the current one,
 * then the ones shown already. Outputs left without get their first one.
 *
 * @param desktop_ptr
 * @param preferred_ptr       May be NULL.
 */
void _wlmtk_desktop_refresh_shown(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *preferred_ptr)
{
    for (bs_dllist_node_t *dlnode_ptr = desktop_ptr->workspaces.head_ptr;
         NULL != dlnode_ptr;
         dlnode_ptr = dlnode_ptr->next_ptr) {
        wlmtk_workspace_t *ws_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
        struct wlr_output *o_ptr = wlmtk_workspace_get_wlr_output(ws_ptr);

        wlmtk_workspace_t *winner_ptr = NULL;
        int winner_rank = 0;
        for (bs_dllist_node_t *n_ptr = desktop_ptr->workspaces.head_ptr;
             NULL != n_ptr;
             n_ptr = n_ptr->next_ptr) {
            wlmtk_workspace_t *w_ptr = wlmtk_workspace_from_dlnode(n_ptr);
            struct wlr_output *wo_ptr = wlmtk_workspace_get_wlr_output(w_ptr);
            if (NULL != o_ptr && NULL != wo_ptr && o_ptr != wo_ptr) continue;
            int rank = w_ptr == preferred_ptr ? 4 :
                w_ptr == desktop_ptr->current_workspace_ptr ? 3 :
                wlmtk_workspace_shown(w_ptr) ? 2 : 1;
            if (rank > winner_rank) {
                winner_rank = rank;
                winner_ptr = w_ptr;
            }
        }
        if (wlmtk_workspace_shown(ws_ptr) != (winner_ptr == ws_ptr)) {
            wlmtk_workspace_set_shown(ws_ptr, winner_ptr == ws_ptr);
        }
    }
}

/* ------------------------------------------------------------------------- */
/** Numbers the workspaces, from 1 on each output. */
void _wlmtk_desktop_enumerate_workspaces(wlmtk_desktop_t *desktop_ptr)
{
    for (bs_dllist_node_t *dlnode_ptr = desktop_ptr->workspaces.head_ptr;
         NULL != dlnode_ptr;
         dlnode_ptr = dlnode_ptr->next_ptr) {
        wlmtk_workspace_t *ws_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
        wlmtk_workspace_t *prev_ptr = wlmtk_desktop_neighbor_workspace(
            ws_ptr, false);
        int index = 0;
        if (NULL != prev_ptr) {
            const char *name_ptr;
            wlmtk_workspace_get_details(prev_ptr, &name_ptr, &index);
        }
        wlmtk_workspace_set_details(ws_ptr, index + 1);
    }
}

/* ------------------------------------------------------------------------- */
/** See @ref wlmtk_desktop_switch_to_next_workspace. */
void _wlmtk_desktop_switch_to_neighbor_workspace(
    wlmtk_desktop_t *desktop_ptr,
    bool next)
{
    wlmtk_workspace_t *from_ptr = desktop_ptr->current_workspace_ptr;
    if (NULL == from_ptr) return;

    wlmtk_workspace_t *ws_ptr = wlmtk_desktop_neighbor_workspace(
        from_ptr, next);
    if (NULL == ws_ptr) {
        if (NULL != wlmtk_workspace_get_wlr_output(from_ptr)) return;
        ws_ptr = from_ptr;
        wlmtk_workspace_t *w_ptr;
        while (NULL != (w_ptr = wlmtk_desktop_neighbor_workspace(
                            ws_ptr, !next))) {
            ws_ptr = w_ptr;
        }
    }
    wlmtk_desktop_switch_to_workspace(desktop_ptr, ws_ptr);
}

/* ------------------------------------------------------------------------- */
/** Callback for bs_dllist_for_each: Destroys the workspace. */
void _wlmtk_desktop_destroy_workspace(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
    wlmtk_desktop_remove_workspace(ud_ptr, workspace_ptr);
    wlmtk_workspace_destroy(workspace_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::pointer_accepts_motion.
 *
 * When locked, a grab taken through the desktop since the lock (eg. an X11
 * menu that waited for the buttons to be released) is cancelled: The pointer
 * stays with the lock. The lock's own grab (a press on a lock surface) stays.
 *
 * @param element_ptr
 * @param motion_event_ptr
 *
 * @return Whether an element accepts the motion.
 */
bool _wlmtk_desktop_element_pointer_accepts_motion(
    wlmtk_element_t *element_ptr,
    wlmtk_pointer_motion_event_t *motion_event_ptr)
{
    wlmtk_desktop_t *desktop_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_desktop_t, container.super_element);

    wlmtk_element_t *grab_ptr = desktop_ptr->container.pointer_grab_element_ptr;
    if (desktop_ptr->locked &&
        NULL != grab_ptr &&
        desktop_ptr->lock_element_ptr != grab_ptr) {
        wlmtk_element_pointer_grab_cancel(element_ptr);
    }
    return desktop_ptr->orig_super_element_vmt.pointer_accepts_motion(
        element_ptr, motion_event_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::pointer_button. Handle button events.
 *
 * When locked, the desktop container will forward the events strictly only to
 * the lock container.
 *
 * @param element_ptr
 * @param button_event_ptr
 *
 * @return true if the button was handled.
 */
bool _wlmtk_desktop_element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    wlmtk_desktop_t *desktop_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_desktop_t, container.super_element);

    if (!desktop_ptr->locked) {
        // A click on another output makes its workspace the current one.
        if (WLMTK_BUTTON_DOWN == button_event_ptr->type) {
            wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_shown_workspace(
                desktop_ptr,
                wlr_output_layout_output_at(
                    desktop_ptr->wlr_output_layout_ptr,
                    element_ptr->last_pointer_motion_event.x,
                    element_ptr->last_pointer_motion_event.y));
            if (NULL != ws_ptr) {
                wlmtk_desktop_switch_to_workspace(desktop_ptr, ws_ptr);
            }
        }

        // TODO(kaeser@gubbe.ch): We'll want to pass this on to the non-curtain
        // elements only.
        return desktop_ptr->orig_super_element_vmt.pointer_button(
            element_ptr, button_event_ptr);
    } else if (NULL != desktop_ptr->lock_element_ptr) {
        return wlmtk_element_pointer_button(
            desktop_ptr->lock_element_ptr,
            button_event_ptr);
    }

    // Fall-through.
    return false;
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::pointer_axis. Handle axis events.
 *
 * When locked, the desktop container will forward the events strictly only to
 * the lock container.
 *
 * @param element_ptr
 * @param wlr_pointer_axis_event_ptr
 *
 * @return true if the axis event was handled.
 */
bool _wlmtk_desktop_element_pointer_axis(
    wlmtk_element_t *element_ptr,
    struct wlr_pointer_axis_event *wlr_pointer_axis_event_ptr)
{
    wlmtk_desktop_t *desktop_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_desktop_t, container.super_element);

    if (!desktop_ptr->locked) {
        // TODO(kaeser@gubbe.ch): We'll want to pass this on to the non-curtain
        // elements only.
        return desktop_ptr->orig_super_element_vmt.pointer_axis(
            element_ptr, wlr_pointer_axis_event_ptr);
    } else if (NULL != desktop_ptr->lock_element_ptr) {
        return wlmtk_element_pointer_axis(
            desktop_ptr->lock_element_ptr,
            wlr_pointer_axis_event_ptr);
    }

    // Fall-through.
    return false;
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::keyboard_event. Handle keyboard events.
 *
 * When locked, the desktop container will forward the events strictly only to
 * the lock container.
 *
 * @param element_ptr
 * @param wlr_keyboard_key_event_ptr
 *
 * @return true if the axis event was handled.
 */
bool _wlmtk_desktop_element_keyboard_event(
    wlmtk_element_t *element_ptr,
    struct wlr_keyboard_key_event *wlr_keyboard_key_event_ptr)
{
    wlmtk_desktop_t *desktop_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_desktop_t, container.super_element);

    if (!desktop_ptr->locked) {
        // TODO(kaeser@gubbe.ch): We'll want to pass this on to the non-curtain
        // elements only.
        return desktop_ptr->orig_super_element_vmt.keyboard_event(
            element_ptr,
            wlr_keyboard_key_event_ptr);
    } else if (NULL != desktop_ptr->lock_element_ptr) {
        return wlmtk_element_keyboard_event(
            desktop_ptr->lock_element_ptr,
            wlr_keyboard_key_event_ptr);
    }

    // Fall-through: Too bad -- the screen is locked, but the lock element
    // disappeared (crashed?). No more handling of keys here...
    return false;
}

/* ------------------------------------------------------------------------- */
/**
 * Handles wlr_output_layout::events::change. Triggers when the output layout
 * changes, and we use this for updating the curtain and the layout in each
 * workspace.
 *
 * @param listener_ptr
 * @param data_ptr
 */
void _wlmtk_desktop_handle_output_layout_change(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmtk_desktop_t *desktop_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_desktop_t, output_layout_change_listener);

    wlr_output_layout_get_box(
        desktop_ptr->wlr_output_layout_ptr,
        NULL,
        &desktop_ptr->extents);

    wlmtk_rectangle_t *rs[] = {
        desktop_ptr->curtain_rectangle_ptr,
        desktop_ptr->background_rectangle_ptr };
    for (size_t i = 0; i < sizeof(rs) / sizeof(wlmtk_rectangle_t*); ++i) {
        wlmtk_rectangle_set_size(
            rs[i], desktop_ptr->extents.width, desktop_ptr->extents.height);
        wlmtk_element_set_position(
            wlmtk_rectangle_element(rs[i]),
            desktop_ptr->extents.x,
            desktop_ptr->extents.y);
    }

    for (bs_dllist_node_t *dlnode_ptr = desktop_ptr->workspaces.head_ptr;
         dlnode_ptr != NULL;
         dlnode_ptr = bs_dllist_node_iterator_forward(dlnode_ptr)) {
        wlmtk_workspace_t *ws_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
        wlmtk_workspace_refresh_output_layout(ws_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** Calls @ref wlmtk_window_set_style for the window at `dlnode_ptr`. */
bool _wlmtk_desktop_window_set_style(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr)
{
    wlmtk_window_t *window_ptr = wlmtk_window_from_dlnode(dlnode_ptr);
    struct _wlmtk_desktop_set_style_arg *arg_ptr = ud_ptr;

    return wlmtk_window_set_style(
        window_ptr,
        arg_ptr->window_style_ref_ptr,
        arg_ptr->menu_style_ref_ptr);
}

/* ------------------------------------------------------------------------- */
/** Sets the style for each window of the workspace. */
bool _wlmtk_desktop_workspace_set_style(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
    struct _wlmtk_desktop_set_style_arg *arg_ptr = ud_ptr;

    return bs_dllist_all(
        wlmtk_workspace_get_windows_dllist(workspace_ptr),
        _wlmtk_desktop_window_set_style,
        arg_ptr);
}

/* == Unit tests =========================================================== */

static void test_create_destroy(bs_test_t *test_ptr);
static void test_stacking(bs_test_t *test_ptr);
static void test_overview(bs_test_t *test_ptr);
static void test_workspaces(bs_test_t *test_ptr);
static void test_output_workspaces(bs_test_t *test_ptr);
static void test_output_focus(bs_test_t *test_ptr);
static void test_layout(bs_test_t *test_ptr);
static void test_layout_across_layers(bs_test_t *test_ptr);
static void test_focus_follows_pointer(bs_test_t *test_ptr);
static void test_lock_cancels_pointer_grab(bs_test_t *test_ptr);

/** Test cases */
static const bs_test_case_t _wlmtk_desktop_test_cases[] = {
    { 1, "create_destroy", test_create_destroy },
    { 1, "stacking", test_stacking },
    { 1, "overview", test_overview },
    { 1, "workspaces", test_workspaces },
    { 1, "output_workspaces", test_output_workspaces },
    { 1, "output_focus", test_output_focus },
    { 1, "layout", test_layout },
    { 1, "layout_across_layers", test_layout_across_layers },
    { 1, "focus_follows_pointer", test_focus_follows_pointer },
    { 1, "lock_cancels_pointer_grab", test_lock_cancels_pointer_grab },
    BS_TEST_CASE_SENTINEL()
};

/** Destroys the last workspace, as the workspace manager does. */
static void _destroy_last(wlmtk_desktop_t *desktop_ptr)
{
    wlmtk_workspace_t *ws_ptr = wlmtk_desktop_vacate_last_workspace(
        desktop_ptr);
    if (NULL == ws_ptr) return;
    wlmtk_desktop_remove_workspace(desktop_ptr, ws_ptr);
    wlmtk_workspace_destroy(ws_ptr);
}

/** Context for desktop unit tests. */
struct _wlmtk_desktop_test_context {
    /** The wlr scene. */
    struct wlr_scene *wlr_scene_ptr;
    /** The display. */
    struct wl_display *wl_display_ptr;
    /** The output layout. */
    struct wlr_output_layout *wlr_output_layout_ptr;
    /** Desktop style. */
    struct wlmtk_desktop_style style;
};

static void *_wlmtk_desktop_test_setup(void);
static void _wlmtk_desktop_test_teardown(void *context_ptr);

const bs_test_set_t wlmtk_desktop_test_set = BS_TEST_SET_CONTEXT(
    true, "desktop", _wlmtk_desktop_test_cases,
    _wlmtk_desktop_test_setup, _wlmtk_desktop_test_teardown);

/* ------------------------------------------------------------------------- */
/** Sets up test context for the unit tests. */
void *_wlmtk_desktop_test_setup(void)
{
    struct _wlmtk_desktop_test_context *c = calloc(1, sizeof(*c));
    c->wlr_scene_ptr = wlr_scene_create();
    c->wl_display_ptr = wl_display_create();
    if (NULL == c->wlr_scene_ptr || NULL == c->wl_display_ptr) goto error;
    c->wlr_output_layout_ptr = wlr_output_layout_create(c->wl_display_ptr);
    if (NULL == c->wlr_output_layout_ptr) goto error;
    return c;

error:
    _wlmtk_desktop_test_teardown(c);
    return NULL;
}

/* ------------------------------------------------------------------------- */
/** Tears down the test context. */
void _wlmtk_desktop_test_teardown(void *context_ptr)
{
    struct _wlmtk_desktop_test_context *c = context_ptr;
    if (NULL != c->wlr_output_layout_ptr) {
        wlr_output_layout_destroy(c->wlr_output_layout_ptr);
    }
    if (NULL != c->wl_display_ptr) wl_display_destroy(c->wl_display_ptr);
    if (NULL != c->wlr_scene_ptr) {
        wlr_scene_node_destroy(&c->wlr_scene_ptr->tree.node);
    }
    free(c);
}

/* ------------------------------------------------------------------------- */
/** Exercises ctor and dtor. */
void test_create_destroy(bs_test_t *test_ptr)
{
    struct _wlmtk_desktop_test_context *c = bs_test_context(test_ptr);
    wlmtk_desktop_t *d = wlmtk_desktop_create(
        c->wlr_scene_ptr, &c->style, c->wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, d);

    BS_TEST_VERIFY_EQ(test_ptr, &d->events, wlmtk_desktop_events(d));
    wlmtk_desktop_destroy(d);
}

/* ------------------------------------------------------------------------- */
/** Returns the position of `element_ptr` in `container_ptr`, 0 is topmost. */
static int _stack_pos(wlmtk_container_t *container_ptr,
                      wlmtk_element_t *element_ptr)
{
    int pos = 0;
    for (bs_dllist_node_t *dlnode_ptr = container_ptr->elements.head_ptr;
         NULL != dlnode_ptr;
         dlnode_ptr = dlnode_ptr->next_ptr, ++pos) {
        if (wlmtk_element_from_dlnode(dlnode_ptr) == element_ptr) return pos;
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/**
 * Verifies the stacking of layers and windows, as layer-shell has it:
 * background, bottom, windows, top, fullscreen windows, overlay.
 */
void test_stacking(bs_test_t *test_ptr)
{
    struct wl_display *wl_display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wl_display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr = wlr_output_layout_create(
        wl_display_ptr);
    struct wlmtk_desktop_style ds = {};
    wlmtk_desktop_t *d = wlmtk_desktop_create(
        NULL, &ds, wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, d);

    wlmtk_container_t *c = &d->container;
    int bg = _stack_pos(c, wlmtk_layer_element(
                            d->layer_ptrs[WLMTK_DESKTOP_LAYER_BACKGROUND]));
    int bottom = _stack_pos(c, wlmtk_layer_element(
                                d->layer_ptrs[WLMTK_DESKTOP_LAYER_BOTTOM]));
    int windows = _stack_pos(
        c, &d->workspace_window_container.super_element);
    int top = _stack_pos(c, wlmtk_layer_element(
                             d->layer_ptrs[WLMTK_DESKTOP_LAYER_TOP]));
    int fullscreen = _stack_pos(
        c, &d->workspace_fullscreen_container.super_element);
    int overlay = _stack_pos(c, wlmtk_layer_element(
                                 d->layer_ptrs[WLMTK_DESKTOP_LAYER_OVERLAY]));
    BS_TEST_VERIFY_TRUE(test_ptr, 0 <= overlay);
    BS_TEST_VERIFY_TRUE(test_ptr, overlay < fullscreen);
    BS_TEST_VERIFY_TRUE(test_ptr, fullscreen < top);
    BS_TEST_VERIFY_TRUE(test_ptr, top < windows);
    BS_TEST_VERIFY_TRUE(test_ptr, windows < bottom);
    BS_TEST_VERIFY_TRUE(test_ptr, bottom < bg);

    wlmtk_desktop_destroy(d);
    wl_display_destroy(wl_display_ptr);
}

/* ------------------------------------------------------------------------- */
/** The overview takes the place of the windows, below the top layer. */
void test_overview(bs_test_t *test_ptr)
{
    struct _wlmtk_desktop_test_context *c = bs_test_context(test_ptr);
    wlmtk_desktop_t *d = wlmtk_desktop_create(
        c->wlr_scene_ptr, &c->style, c->wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, d);
    wlmtk_fake_element_t *fe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr);
    wlmtk_element_t *windows_ptr = &d->workspace_window_container.super_element;
    wlmtk_element_t *fullscreen_ptr =
        &d->workspace_fullscreen_container.super_element;

    wlmtk_desktop_set_overview(d, &fe_ptr->element);
    wlmtk_container_t *dc = &d->container;
    int overview = _stack_pos(dc, &fe_ptr->element);
    BS_TEST_VERIFY_TRUE(test_ptr, overview < _stack_pos(dc, windows_ptr));
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        _stack_pos(dc, wlmtk_layer_element(
                       d->layer_ptrs[WLMTK_DESKTOP_LAYER_TOP])) < overview);
    BS_TEST_VERIFY_FALSE(test_ptr, windows_ptr->visible);
    BS_TEST_VERIFY_FALSE(test_ptr, fullscreen_ptr->visible);

    wlmtk_desktop_set_overview(d, NULL);
    BS_TEST_VERIFY_EQ(test_ptr, NULL, fe_ptr->element.parent_container_ptr);
    BS_TEST_VERIFY_TRUE(test_ptr, windows_ptr->visible);
    BS_TEST_VERIFY_TRUE(test_ptr, fullscreen_ptr->visible);

    wlmtk_element_destroy(&fe_ptr->element);
    wlmtk_desktop_destroy(d);
}

/* ------------------------------------------------------------------------- */
/**
 * Destroying the last workspace while it is the current one, with a window:
 * Switches to the workspace before, and moves the window there.
 */
static void test_destroy_current_last(
    bs_test_t *test_ptr,
    wlmtk_desktop_t *desktop_ptr,
    struct wlr_output_layout *wlr_output_layout_ptr)
{
    static const struct wlmtk_tile_style tstyle = {};
    wlmtk_workspace_t *ws1_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "1", &tstyle);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws1_ptr);
    wlmtk_desktop_add_workspace(desktop_ptr, ws1_ptr);
    wlmtk_workspace_t *ws2_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "2", &tstyle);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws2_ptr);
    wlmtk_desktop_add_workspace(desktop_ptr, ws2_ptr);
    wlmtk_desktop_switch_to_next_workspace(desktop_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr, ws2_ptr, wlmtk_desktop_get_current_workspace(desktop_ptr));

    wlmtk_window_t *w_ptr = wlmtk_test_window_create(NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w_ptr);
    wlmtk_workspace_map_window(ws2_ptr, w_ptr);

    _destroy_last(desktop_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 1, bs_dllist_size(&desktop_ptr->workspaces));
    BS_TEST_VERIFY_EQ(
        test_ptr, ws1_ptr, wlmtk_desktop_get_current_workspace(desktop_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, ws1_ptr, wlmtk_window_get_workspace(w_ptr));

    wlmtk_workspace_unmap_window(ws1_ptr, w_ptr);
    wlmtk_window_destroy(w_ptr);
    wlmtk_desktop_remove_workspace(desktop_ptr, ws1_ptr);
    wlmtk_workspace_destroy(ws1_ptr);
}

/* ------------------------------------------------------------------------- */
/** Activates windows on pointer entry, only with focus-follows-pointer. */
void test_focus_follows_pointer(bs_test_t *test_ptr)
{
    struct wlr_scene *wlr_scene_ptr = wlr_scene_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_scene_ptr);
    struct wl_display *wl_display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wl_display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(wl_display_ptr);
    struct wlmtk_desktop_style ds = {};
    wlmtk_desktop_t *desktop_ptr = wlmtk_desktop_create(
        wlr_scene_ptr, &ds, wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, desktop_ptr);
    static const struct wlmtk_tile_style tstyle = {};
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        wlr_output_layout_ptr, "1", &tstyle);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_desktop_add_workspace(desktop_ptr, ws_ptr);

    wlmtk_window_t *w1_ptr = wlmtk_test_window_create(NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w1_ptr);
    wlmtk_workspace_map_window(ws_ptr, w1_ptr);
    wlmtk_window_t *w2_ptr = wlmtk_test_window_create(NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w2_ptr);
    wlmtk_workspace_map_window(ws_ptr, w2_ptr);
    wlmtk_workspace_activate_window(ws_ptr, w1_ptr);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1_ptr));

    // Default: Click to focus. Entering w2 doesn't activate it.
    BS_TEST_VERIFY_FALSE(
        test_ptr, wlmtk_desktop_get_focus_follows_pointer(desktop_ptr));
    wl_signal_emit(&wlmtk_window_element(w2_ptr)->events.pointer_enter, NULL);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1_ptr));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w2_ptr));

    // Focus follows pointer: Entering w2 activates it.
    wlmtk_desktop_set_focus_follows_pointer(desktop_ptr, true);
    wl_signal_emit(&wlmtk_window_element(w2_ptr)->events.pointer_enter, NULL);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1_ptr));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w2_ptr));

    wlmtk_workspace_unmap_window(ws_ptr, w2_ptr);
    wlmtk_window_destroy(w2_ptr);
    wlmtk_workspace_unmap_window(ws_ptr, w1_ptr);
    wlmtk_window_destroy(w1_ptr);
    wlmtk_desktop_remove_workspace(desktop_ptr, ws_ptr);
    wlmtk_workspace_destroy(ws_ptr);
    wlmtk_desktop_destroy(desktop_ptr);
    wl_display_destroy(wl_display_ptr);
    wlr_scene_node_destroy(&wlr_scene_ptr->tree.node);
}

/* ------------------------------------------------------------------------- */
/** Exercises workspace adding and removal. */
void test_workspaces(bs_test_t *test_ptr)
{
    wlmtk_util_test_listener_t l;
    struct _wlmtk_desktop_test_context *c = bs_test_context(test_ptr);
    wlmtk_desktop_t *desktop_ptr = wlmtk_desktop_create(
        c->wlr_scene_ptr, &c->style, c->wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, desktop_ptr);

    BS_TEST_VERIFY_EQ(
        test_ptr, NULL, wlmtk_desktop_get_current_workspace(desktop_ptr));

    wlmtk_util_connect_test_listener(
        &wlmtk_desktop_events(desktop_ptr)->workspace_changed, &l);
    // Empty? A no-op.
    _destroy_last(desktop_ptr);

    static const struct wlmtk_tile_style tstyle = {};
    wlmtk_workspace_t *ws1_ptr = wlmtk_workspace_create(
        c->wlr_output_layout_ptr, "1", &tstyle);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws1_ptr);
    wlmtk_desktop_add_workspace(desktop_ptr, ws1_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr, ws1_ptr, wlmtk_desktop_get_current_workspace(desktop_ptr));
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_workspace_window_element(ws1_ptr)->visible);
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_workspace_fullscreen_element(ws1_ptr)->visible);
    BS_TEST_VERIFY_EQ(test_ptr, ws1_ptr, l.last_data_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    wlmtk_util_clear_test_listener(&l);
    // Will not destroy the last workspace.
    _destroy_last(desktop_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 1, bs_dllist_size(&desktop_ptr->workspaces));
    BS_TEST_VERIFY_EQ(test_ptr, 0, l.calls);

    wlmtk_workspace_t *ws2_ptr = wlmtk_workspace_create(
        c->wlr_output_layout_ptr, "2", &tstyle);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws2_ptr);
    wlmtk_desktop_add_workspace(desktop_ptr, ws2_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr, ws1_ptr, wlmtk_desktop_get_current_workspace(desktop_ptr));
    BS_TEST_VERIFY_FALSE(
        test_ptr,
        wlmtk_workspace_window_element(ws2_ptr)->visible);
    BS_TEST_VERIFY_FALSE(
        test_ptr,
        wlmtk_workspace_fullscreen_element(ws2_ptr)->visible);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    BS_TEST_VERIFY_EQ(test_ptr, ws2_ptr, l.last_data_ptr);
    wlmtk_util_clear_test_listener(&l);

    // Switching by position: to the 2nd, then back to the 1st.
    BS_TEST_VERIFY_EQ(
        test_ptr, ws2_ptr, wlmtk_desktop_get_workspace_at(desktop_ptr, 1));
    BS_TEST_VERIFY_EQ(
        test_ptr, NULL, wlmtk_desktop_get_workspace_at(desktop_ptr, 2));
    BS_TEST_VERIFY_FALSE(
        test_ptr, wlmtk_desktop_switch_to_workspace_at(desktop_ptr, 2));
    BS_TEST_VERIFY_EQ(
        test_ptr, ws1_ptr, wlmtk_desktop_get_current_workspace(desktop_ptr));
    BS_TEST_VERIFY_TRUE(
        test_ptr, wlmtk_desktop_switch_to_workspace_at(desktop_ptr, 1));
    BS_TEST_VERIFY_EQ(
        test_ptr, ws2_ptr, wlmtk_desktop_get_current_workspace(desktop_ptr));
    BS_TEST_VERIFY_TRUE(
        test_ptr, wlmtk_desktop_switch_to_workspace_at(desktop_ptr, 0));
    BS_TEST_VERIFY_EQ(
        test_ptr, ws1_ptr, wlmtk_desktop_get_current_workspace(desktop_ptr));
    wlmtk_util_clear_test_listener(&l);

    wlmtk_desktop_remove_workspace(desktop_ptr, ws1_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    wlmtk_util_clear_test_listener(&l);
    BS_TEST_VERIFY_FALSE(
        test_ptr,
        wlmtk_workspace_window_element(ws1_ptr)->visible);
    BS_TEST_VERIFY_FALSE(
        test_ptr,
        wlmtk_workspace_fullscreen_element(ws1_ptr)->visible);
    BS_TEST_VERIFY_EQ(
        test_ptr, ws2_ptr, wlmtk_desktop_get_current_workspace(desktop_ptr));
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_workspace_window_element(ws2_ptr)->visible);
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_workspace_fullscreen_element(ws2_ptr)->visible);
    // Again: not destroying the workspace.
    _destroy_last(desktop_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 1, bs_dllist_size(&desktop_ptr->workspaces));
    BS_TEST_VERIFY_EQ(test_ptr, 0, l.calls);

    // Now add ws1 again. Deleting last workspace
    wlmtk_desktop_add_workspace(desktop_ptr, ws1_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    wlmtk_util_clear_test_listener(&l);
    BS_TEST_VERIFY_EQ(test_ptr, 2, bs_dllist_size(&desktop_ptr->workspaces));
    _destroy_last(desktop_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 1, bs_dllist_size(&desktop_ptr->workspaces));
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    wlmtk_util_clear_test_listener(&l);

    wlmtk_desktop_remove_workspace(desktop_ptr, ws2_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    wlmtk_util_clear_test_listener(&l);
    wlmtk_workspace_destroy(ws2_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr, NULL, wlmtk_desktop_get_current_workspace(desktop_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, NULL, l.last_data_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 0, l.calls);

    test_destroy_current_last(test_ptr, desktop_ptr, c->wlr_output_layout_ptr);

    wlmtk_util_disconnect_test_listener(&l);
    wlmtk_desktop_destroy(desktop_ptr);
}

/* ------------------------------------------------------------------------- */
/** Workspaces bound to outputs: One is shown on each, and they take turns. */
void test_output_workspaces(bs_test_t *test_ptr)
{
    struct _wlmtk_desktop_test_context *c = bs_test_context(test_ptr);
    wlmtk_desktop_t *d = wlmtk_desktop_create(
        c->wlr_scene_ptr, &c->style, c->wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, d);

    struct wlr_output o1 = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlr_output_layout_add_auto(c->wlr_output_layout_ptr, &o1);
    struct wlr_output o2 = { .width = 640, .height = 480, .scale = 1 };
    wlmtk_test_wlr_output_init(&o2);
    wlr_output_layout_add_auto(c->wlr_output_layout_ptr, &o2);
    static const struct wlmtk_tile_style tstyle = {};
    wlmtk_workspace_t *ws[4];
    for (int i = 0; i < 4; ++i) {
        ws[i] = wlmtk_workspace_create(c->wlr_output_layout_ptr, "w", &tstyle);
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws[i]);
        wlmtk_desktop_add_workspace(d, ws[i]);
    }
    // Interleaved: Outputs are numbered on their own.
    for (int i = 0; i < 4; ++i) {
        wlmtk_desktop_set_workspace_output(d, ws[i], 0 == i % 2 ? &o1 : &o2);
    }
    const char *name_ptr;
    int index;
    wlmtk_workspace_get_details(ws[3], &name_ptr, &index);
    BS_TEST_VERIFY_EQ(test_ptr, 2, index);
    BS_TEST_VERIFY_EQ(test_ptr, ws[0], wlmtk_desktop_get_current_workspace(d));
    BS_TEST_VERIFY_EQ(test_ptr, ws[0], wlmtk_desktop_get_shown_workspace(d, &o1));
    BS_TEST_VERIFY_EQ(test_ptr, ws[1], wlmtk_desktop_get_shown_workspace(d, &o2));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_workspace_enabled(ws[1]));

    // Next is within the output, and does not wrap.
    wlmtk_desktop_switch_to_next_workspace(d);
    wlmtk_desktop_switch_to_next_workspace(d);
    BS_TEST_VERIFY_EQ(test_ptr, ws[2], wlmtk_desktop_get_current_workspace(d));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_workspace_shown(ws[0]));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_workspace_shown(ws[1]));

    // Showing one of the other output leaves the focus; switching does not.
    wlmtk_desktop_show_workspace(d, ws[3]);
    BS_TEST_VERIFY_EQ(test_ptr, ws[2], wlmtk_desktop_get_current_workspace(d));
    BS_TEST_VERIFY_EQ(test_ptr, ws[3], wlmtk_desktop_get_shown_workspace(d, &o2));
    wlmtk_desktop_switch_to_workspace(d, ws[1]);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_workspace_enabled(ws[1]));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_workspace_enabled(ws[2]));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_workspace_shown(ws[2]));

    // Reordering: ws[3] comes first on its output.
    wlmtk_desktop_move_workspace(d, ws[3], ws[1]);
    BS_TEST_VERIFY_EQ(test_ptr, ws[3], wlmtk_desktop_get_workspace_at(d, 0));
    BS_TEST_VERIFY_EQ(test_ptr, ws[1], wlmtk_desktop_get_workspace_at(d, 1));

    // Removing the current one switches to its neighbor on the output.
    wlmtk_desktop_remove_workspace(d, ws[1]);
    wlmtk_workspace_destroy(ws[1]);
    BS_TEST_VERIFY_EQ(test_ptr, ws[3], wlmtk_desktop_get_current_workspace(d));

    // A new name is signalled.
    wlmtk_util_test_listener_t l = {};
    wlmtk_util_connect_test_listener(
        &wlmtk_desktop_events(d)->workspace_changed, &l);
    BS_TEST_VERIFY_TRUE(
        test_ptr, wlmtk_desktop_set_workspace_name(d, ws[3], "new"));
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    wlmtk_workspace_get_details(ws[3], &name_ptr, &index);
    BS_TEST_VERIFY_STREQ(test_ptr, "new", name_ptr);
    wlmtk_util_disconnect_test_listener(&l);

    // Back to spanning all outputs: Only the current one is shown.
    wlmtk_desktop_set_workspace_output(d, ws[0], NULL);
    wlmtk_desktop_set_workspace_output(d, ws[2], NULL);
    wlmtk_desktop_set_workspace_output(d, ws[3], NULL);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_workspace_shown(ws[3]));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_workspace_shown(ws[0]));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_workspace_shown(ws[2]));

    wlmtk_desktop_destroy(d);
    wlr_output_layout_remove(c->wlr_output_layout_ptr, &o2);
    wlr_output_layout_remove(c->wlr_output_layout_ptr, &o1);
}

/* ------------------------------------------------------------------------- */
/** Window changes on the other output, and a lock, leave the focus alone. */
void test_output_focus(bs_test_t *test_ptr)
{
    struct _wlmtk_desktop_test_context *c = bs_test_context(test_ptr);
    wlmtk_desktop_t *d = wlmtk_desktop_create(
        c->wlr_scene_ptr, &c->style, c->wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, d);

    struct wlr_output o1 = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlr_output_layout_add_auto(c->wlr_output_layout_ptr, &o1);
    struct wlr_output o2 = { .width = 640, .height = 480, .scale = 1 };
    wlmtk_test_wlr_output_init(&o2);
    wlr_output_layout_add_auto(c->wlr_output_layout_ptr, &o2);
    static const struct wlmtk_tile_style tstyle = {};
    wlmtk_workspace_t *ws[2];
    for (int i = 0; i < 2; ++i) {
        ws[i] = wlmtk_workspace_create(c->wlr_output_layout_ptr, "w", &tstyle);
        BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws[i]);
        wlmtk_desktop_add_workspace(d, ws[i]);
        wlmtk_desktop_set_workspace_output(d, ws[i], 0 == i ? &o1 : &o2);
    }
    wlmtk_window_t *w1 = wlmtk_test_window_create(NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w1);
    wlmtk_window_t *w2 = wlmtk_test_window_create(NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w2);
    wlmtk_workspace_map_window(ws[1], w1);
    wlmtk_workspace_map_window(ws[1], w2);
    BS_TEST_VERIFY_EQ(test_ptr, ws[0], wlmtk_desktop_get_current_workspace(d));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w2));

    // Closing the window last used there: The focus stays on ws[0].
    wlmtk_workspace_unmap_window(ws[1], w2);
    BS_TEST_VERIFY_EQ(test_ptr, ws[0], wlmtk_desktop_get_current_workspace(d));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));

    // Activating a window there, as a click does, takes the focus there.
    wlmtk_workspace_activate_window(ws[1], w1);
    BS_TEST_VERIFY_EQ(test_ptr, ws[1], wlmtk_desktop_get_current_workspace(d));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));
    wlmtk_desktop_switch_to_workspace(d, ws[0]);

    // Switching while locked enables (and activates) nothing; the unlock does.
    wlmtk_container_t lock;
    BS_TEST_VERIFY_TRUE_OR_RETURN(test_ptr, wlmtk_container_init(&lock));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_desktop_lock(d, &lock.super_element));
    wlmtk_desktop_switch_to_workspace(d, ws[1]);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_workspace_enabled(ws[1]));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_window_is_activated(w1));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_desktop_unlock(d, &lock.super_element));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_workspace_enabled(ws[1]));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_is_activated(w1));
    wlmtk_container_fini(&lock);

    // On the other output, a fullscreen window stacked below another one.
    wlmtk_fake_element_t *fe3 = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe3);
    wlmtk_fake_element_set_dimensions(fe3, 100, 100);
    wlmtk_window_t *w3 = wlmtk_test_window_create(&fe3->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w3);
    wlmtk_fake_element_t *fe4 = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe4);
    wlmtk_fake_element_set_dimensions(fe4, 100, 100);
    wlmtk_window_t *w4 = wlmtk_test_window_create(&fe4->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w4);
    wlmtk_workspace_map_window(ws[0], w3);
    wlmtk_window_commit_fullscreen(w3, true);
    wlmtk_fake_element_set_dimensions(fe3, 1024, 768);
    wlmtk_workspace_map_window(ws[0], w4);
    wlmtk_desktop_switch_to_workspace(d, ws[1]);

    // It leaves fullscreen there: The focus stays.
    wlmtk_window_commit_fullscreen(w3, false);
    BS_TEST_VERIFY_EQ(test_ptr, ws[1], wlmtk_desktop_get_current_workspace(d));

    // The window last used there moves here: Signalled, the focus stays.
    wlmtk_util_test_listener_t l = {};
    wlmtk_util_connect_test_listener(
        &wlmtk_desktop_events(d)->window_transferred, &l);
    wlmtk_workspace_transfer_window(w4, ws[1]);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    BS_TEST_VERIFY_EQ(test_ptr, w4, l.last_data_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, ws[1], wlmtk_desktop_get_current_workspace(d));
    wlmtk_util_disconnect_test_listener(&l);

    wlmtk_workspace_unmap_window(ws[1], w4);
    wlmtk_workspace_unmap_window(ws[0], w3);
    wlmtk_workspace_unmap_window(ws[1], w1);
    wlmtk_window_destroy(w4);
    wlmtk_element_destroy(&fe4->element);
    wlmtk_window_destroy(w3);
    wlmtk_element_destroy(&fe3->element);
    wlmtk_window_destroy(w2);
    wlmtk_window_destroy(w1);
    wlmtk_desktop_destroy(d);
    wlr_output_layout_remove(c->wlr_output_layout_ptr, &o2);
    wlr_output_layout_remove(c->wlr_output_layout_ptr, &o1);
}

/* ------------------------------------------------------------------------- */
/** Tests that panel positions in different layers define workspace extents. */
void test_layout(bs_test_t *test_ptr)
{
    wlmtk_layer_t *l;
    struct _wlmtk_desktop_test_context *c = bs_test_context(test_ptr);
    wlmtk_desktop_t *desktop_ptr = wlmtk_desktop_create(
        c->wlr_scene_ptr, &c->style, c->wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, desktop_ptr);

    // Test setup: Two outputs.
    struct wlr_output o1 = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlr_output_layout_add_auto(c->wlr_output_layout_ptr, &o1);
    struct wlr_output o2 = { .width = 640, .height = 480, .scale = 1 };
    wlmtk_test_wlr_output_init(&o2);
    wlr_output_layout_add_auto(c->wlr_output_layout_ptr, &o2);

    struct wlmtk_tile_style ts = {};
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        c->wlr_output_layout_ptr, "name", &ts);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_desktop_add_workspace(desktop_ptr, ws_ptr);

    // Adds a panel to the bottom layer, output 2.
    wlmtk_panel_positioning_t p1 = {
        .anchor = WLR_EDGE_LEFT,
        .exclusive_zone = 64
    };
    wlmtk_fake_panel_t *fp1_ptr = wlmtk_fake_panel_create(&p1);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fp1_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&fp1_ptr->panel), true);
    l  = wlmtk_desktop_get_layer(desktop_ptr, WLMTK_DESKTOP_LAYER_BOTTOM);
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_layer_add_panel(l, &fp1_ptr->panel, &o2));

    // Adds a panel to the top layer, output 2.
    wlmtk_panel_positioning_t p2 = {
        .anchor = WLR_EDGE_LEFT,
        .exclusive_zone = 80
    };
    wlmtk_fake_panel_t *fp2_ptr = wlmtk_fake_panel_create(&p2);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fp2_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&fp2_ptr->panel), true);
    l = wlmtk_desktop_get_layer(desktop_ptr, WLMTK_DESKTOP_LAYER_TOP);
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_layer_add_panel(l, &fp2_ptr->panel, &o2));

    // When computing the full layout, p1's position shifts p2.
    wlmtk_element_layout(wlmtk_desktop_element(desktop_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, 1024, wlmtk_panel_element(&fp1_ptr->panel)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 1088, wlmtk_panel_element(&fp2_ptr->panel)->x);
    // Maximize extents on o2 are without p1 and p2.
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 0, 1024, 768,
        wlmtk_workspace_get_maximize_extents(ws_ptr, &o1));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 1168, 0, 496, 480,
        wlmtk_workspace_get_maximize_extents(ws_ptr, &o2));

    wlr_output_layout_remove(c->wlr_output_layout_ptr, &o2);
    wlr_output_layout_remove(c->wlr_output_layout_ptr, &o1);
    wlmtk_desktop_destroy(desktop_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * A panel spanning a full edge with an exclusive zone (a shelf) counts for the
 * panels of every layer; usable_area_changed is signalled only on change.
 */
void test_layout_across_layers(bs_test_t *test_ptr)
{
    struct _wlmtk_desktop_test_context *c = bs_test_context(test_ptr);
    wlmtk_desktop_t *desktop_ptr = wlmtk_desktop_create(
        c->wlr_scene_ptr, &c->style, c->wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, desktop_ptr);
    struct wlr_output o = { .width = 1280, .height = 800, .scale = 1 };
    wlmtk_test_wlr_output_init(&o);
    wlr_output_layout_add_auto(c->wlr_output_layout_ptr, &o);
    struct wlmtk_tile_style ts = {};
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        c->wlr_output_layout_ptr, "name", &ts);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_desktop_add_workspace(desktop_ptr, ws_ptr);
    wlmtk_util_test_listener_t l;
    wlmtk_util_connect_test_listener(
        &desktop_ptr->events.usable_area_changed, &l);
    wlmtk_element_layout(wlmtk_desktop_element(desktop_ptr));
    wlmtk_util_clear_test_listener(&l);

    // A row of appicons in the bottom layer, without exclusive zone; added
    // first. And a shelf across the bottom, in the top layer.
    wlmtk_panel_positioning_t row_pos = {
        .desired_width = 128, .desired_height = 64,
        .anchor = WLR_EDGE_BOTTOM | WLR_EDGE_LEFT };
    wlmtk_fake_panel_t *row_ptr = wlmtk_fake_panel_create(&row_pos);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, row_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&row_ptr->panel), true);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_layer_add_panel(
        wlmtk_desktop_get_layer(desktop_ptr, WLMTK_DESKTOP_LAYER_BOTTOM),
        &row_ptr->panel, &o));
    wlmtk_panel_positioning_t shelf_pos = {
        .desired_width = 0, .desired_height = 48, .exclusive_zone = 48,
        .anchor = WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT };
    wlmtk_fake_panel_t *shelf_ptr = wlmtk_fake_panel_create(&shelf_pos);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, shelf_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&shelf_ptr->panel), true);
    wlmtk_layer_t *top_ptr = wlmtk_desktop_get_layer(
        desktop_ptr, WLMTK_DESKTOP_LAYER_TOP);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_layer_add_panel(
        top_ptr, &shelf_ptr->panel, &o));

    // The row stays above the shelf. The area changed: one signal.
    wlmtk_element_layout(wlmtk_desktop_element(desktop_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_panel_element(&row_ptr->panel)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 800 - 48 - 64,
                      wlmtk_panel_element(&row_ptr->panel)->y);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 0, 1280, 800 - 48,
        wlmtk_desktop_get_usable_area(desktop_ptr, &o));
    wlmtk_util_clear_test_listener(&l);

    // A panel without exclusive zone: same area, no signal.
    wlmtk_panel_positioning_t p_pos = {
        .desired_width = 32, .desired_height = 32,
        .anchor = WLR_EDGE_TOP | WLR_EDGE_RIGHT };
    wlmtk_fake_panel_t *p_ptr = wlmtk_fake_panel_create(&p_pos);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, p_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&p_ptr->panel), true);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_layer_add_panel(
        top_ptr, &p_ptr->panel, &o));
    wlmtk_element_layout(wlmtk_desktop_element(desktop_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, 0, l.calls);

    // The shelf goes: The row goes down, the area grows back.
    wlmtk_layer_remove_panel(top_ptr, &shelf_ptr->panel);
    wlmtk_element_layout(wlmtk_desktop_element(desktop_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, 800 - 64,
                      wlmtk_panel_element(&row_ptr->panel)->y);
    BS_TEST_VERIFY_EQ(test_ptr, 1, l.calls);

    wlmtk_util_disconnect_test_listener(&l);
    wlmtk_fake_panel_destroy(shelf_ptr);
    wlmtk_layer_remove_panel(top_ptr, &p_ptr->panel);
    wlmtk_fake_panel_destroy(p_ptr);
    wlmtk_layer_remove_panel(
        wlmtk_desktop_get_layer(desktop_ptr, WLMTK_DESKTOP_LAYER_BOTTOM),
        &row_ptr->panel);
    wlmtk_fake_panel_destroy(row_ptr);
    wlr_output_layout_remove(c->wlr_output_layout_ptr, &o);
    wlmtk_desktop_destroy(desktop_ptr);
}

/* ------------------------------------------------------------------------- */
/** A grab held when the desktop locks, or taken since, yields to the lock. */
void test_lock_cancels_pointer_grab(bs_test_t *test_ptr)
{
    struct _wlmtk_desktop_test_context *c = bs_test_context(test_ptr);
    wlmtk_desktop_t *d = wlmtk_desktop_create(
        c->wlr_scene_ptr, &c->style, c->wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, d);
    static const struct wlmtk_tile_style tstyle = {};
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        c->wlr_output_layout_ptr, "w", &tstyle);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_desktop_add_workspace(d, ws_ptr);

    wlmtk_fake_element_t *menu_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, menu_ptr);
    wlmtk_container_add_element(&d->container, &menu_ptr->element);
    wlmtk_container_pointer_grab(&d->container, &menu_ptr->element);

    wlmtk_fake_element_t *lock_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, lock_ptr);
    wlmtk_fake_element_set_dimensions(lock_ptr, 100, 100);
    wlmtk_element_set_visible(&lock_ptr->element, true);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_desktop_lock(d, &lock_ptr->element));
    BS_TEST_VERIFY_TRUE(test_ptr, menu_ptr->pointer_grab_cancel_called);

    wlmtk_pointer_motion_event_t mev = { .x = 10, .y = 10 };
    wlmtk_element_pointer_motion(wlmtk_desktop_element(d), &mev);
    BS_TEST_VERIFY_TRUE(test_ptr, lock_ptr->pointer_accepts_motion_called);

    // A grab taken while locked (an X11 menu waiting for the release) yields
    // to the lock at the next motion.
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_desktop_pointer_is_grabbed(d));
    wlmtk_container_pointer_grab(&d->container, &menu_ptr->element);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_desktop_pointer_is_grabbed(d));
    menu_ptr->pointer_grab_cancel_called = false;
    lock_ptr->pointer_accepts_motion_called = false;
    mev.x = 20;
    wlmtk_element_pointer_motion(wlmtk_desktop_element(d), &mev);
    BS_TEST_VERIFY_TRUE(test_ptr, menu_ptr->pointer_grab_cancel_called);
    BS_TEST_VERIFY_TRUE(test_ptr, lock_ptr->pointer_accepts_motion_called);

    // The lock's own grab, from a press on a lock surface, survives a motion.
    wlmtk_container_pointer_grab(&d->container, &lock_ptr->element);
    lock_ptr->pointer_grab_cancel_called = false;
    mev.x = 30;
    wlmtk_element_pointer_motion(wlmtk_desktop_element(d), &mev);
    BS_TEST_VERIFY_FALSE(test_ptr, lock_ptr->pointer_grab_cancel_called);
    BS_TEST_VERIFY_EQ(test_ptr, &lock_ptr->element,
                      d->container.pointer_grab_element_ptr);

    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_desktop_unlock(d, &lock_ptr->element));
    wlmtk_element_destroy(&lock_ptr->element);
    wlmtk_container_remove_element(&d->container, &menu_ptr->element);
    wlmtk_element_destroy(&menu_ptr->element);
    wlmtk_desktop_destroy(d);
}

/* == End of desktop.c ====================================================== */
