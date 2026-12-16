/* ========================================================================= */
/**
 * @file desktop.h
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
#ifndef __WLMTK_DESKTOP_H__
#define __WLMTK_DESKTOP_H__

/** Forward declaration: Desktop element (technically: container). */
typedef struct _wlmtk_desktop_t wlmtk_desktop_t;
/** Forward declaration: wlr output layout. */

#include <libbase/libbase.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>

#include "element.h"
#include "layer.h"  // IWYU pragma: keep
#include "menu.h"
#include "surface.h"  // IWYU pragma: keep
#include "window.h"  // IWYU pragma: keep
#include "workspace.h"  // IWYU pragma: keep

struct wlr_output_layout;
/** Forward declaration: Wlroots scene. */
struct wlr_scene;

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

/** The desktop's style. */
struct wlmtk_desktop_style {
    /** Background color, as ARGB32 value. */
    uint32_t                  background_color;
};

/** Signals available for the @ref wlmtk_desktop_t class. */
typedef struct {
    /**
     * Signal: Raised when the current workspace is changed.
     * Data: Pointer to the new `wlmaker_workspace_t`, or NULL.
     */
    struct wl_signal          workspace_changed;

    /** Triggers whenever @ref wlmtk_desktop_unlock succeeds. */
    struct wl_signal          unlock_event;
    /** Triggers when a window is mapped to a workspace. */
    struct wl_signal          window_mapped;
    /** Triggers when a window is unmapped from a workspace. */
    struct wl_signal          window_unmapped;
    /**
     * Triggers when a mapped window moved to another workspace, after the
     * move. Data: The `wlmtk_window_t`.
     */
    struct wl_signal          window_transferred;
    /**
     * Interactive move of a window: begins, moves and ends. For window
     * organizers (zones, snapping). Data: @ref wlmtk_window_move_event_t.
     */
    struct wl_signal          window_move_begin;
    /** See @ref wlmtk_desktop_events_t::window_move_begin. */
    struct wl_signal          window_move_motion;
    /** See @ref wlmtk_desktop_events_t::window_move_begin. */
    struct wl_signal          window_move_end;
    /**
     * An interactive resize ended (the client may still be adopting the
     * size). Data: @ref wlmtk_window_move_event_t.
     */
    struct wl_signal          window_resize_end;
    /**
     * The usable area of an output changed (a Dock, Clip or panel with an
     * exclusive zone moved, appeared or went away). Data: NULL.
     */
    struct wl_signal          usable_area_changed;
} wlmtk_desktop_events_t;

/** Data of the window move signals. Coordinates in layout space. */
typedef struct {
    /** The window being moved. */
    struct _wlmtk_window_t    *window_ptr;
    /** Pointer position. */
    double                    x;
    /** Pointer position. */
    double                    y;
} wlmtk_window_move_event_t;

/**
 * Indicates which layer the view shall be rendered in.
 *
 * See `enum layer` at:
 * https://wayland.app/protocols/wlr-layer-shell-unstable-v1.
 */
typedef enum {
    /** Background. */
    WLMTK_DESKTOP_LAYER_BACKGROUND = 0,
    /** Bottom layer. Typically below shell surfaces. */
    WLMTK_DESKTOP_LAYER_BOTTOM = 1,
    /** Top layer. Right below fullscreen surfaces. */
    WLMTK_DESKTOP_LAYER_TOP = 2,
    /** Overlay. */
    WLMTK_DESKTOP_LAYER_OVERLAY = 3,
} wlmtk_desktop_layer_t;

/**
 * Creates the desktop element.
 *
 * @param wlr_scene_ptr
 * @param style_ptr
 * @param wlr_output_layout_ptr
 *
 * @return Handle of the desktop element or NULL on error.
 */
wlmtk_desktop_t *wlmtk_desktop_create(
    struct wlr_scene *wlr_scene_ptr,
    const struct wlmtk_desktop_style *style_ptr,
    struct wlr_output_layout *wlr_output_layout_ptr);

/**
 * Destroys the desktop element.
 *
 * @param desktop_ptr
 */
void wlmtk_desktop_destroy(wlmtk_desktop_t *desktop_ptr);

/**
 * Gets the set of events available in desktop. To bind listeners to.
 *
 * @param desktop_ptr
 *
 * @return Pointer to @ref wlmtk_desktop_t::events.
 */
wlmtk_desktop_events_t *wlmtk_desktop_events(wlmtk_desktop_t *desktop_ptr);

/**
 * Adds a workspace.
 *
 * @param desktop_ptr
 * @param workspace_ptr
 */
void wlmtk_desktop_add_workspace(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr);

/**
 * Removes the workspace.
 *
 * @param desktop_ptr
 * @param workspace_ptr
 */
void wlmtk_desktop_remove_workspace(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr);

/**
 * Returns a pointer to the currently-active workspace.
 *
 * @param desktop_ptr
 */
wlmtk_workspace_t *wlmtk_desktop_get_current_workspace(wlmtk_desktop_t *desktop_ptr);

/**
 * Switches to `workspace_ptr`: It is shown, instead of the workspace that was
 * on the same output(s), and becomes the current one.
 *
 * @param desktop_ptr
 * @param workspace_ptr
 */
void wlmtk_desktop_switch_to_workspace(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr);

/**
 * Shows `workspace_ptr` on its output, without giving it the focus if the
 * current workspace is on another output.
 *
 * @param desktop_ptr
 * @param workspace_ptr
 */
void wlmtk_desktop_show_workspace(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr);

/**
 * Binds the workspace to an output. Workspaces bound to distinct outputs are
 * shown at the same time; the ones of an output take turns, and are numbered
 * on their own.
 *
 * @param desktop_ptr
 * @param workspace_ptr
 * @param wlr_output_ptr      NULL to span all outputs.
 */
void wlmtk_desktop_set_workspace_output(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr);

/**
 * Names the workspace, and signals workspace_changed.
 *
 * @param desktop_ptr
 * @param workspace_ptr
 * @param name_ptr            UTF-8. Is copied.
 *
 * @return true on success.
 */
bool wlmtk_desktop_set_workspace_name(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr,
    const char *name_ptr);

/**
 * @param desktop_ptr
 * @param wlr_output_ptr
 *
 * @return The workspace shown on that output, or NULL.
 */
wlmtk_workspace_t *wlmtk_desktop_get_shown_workspace(
    wlmtk_desktop_t *desktop_ptr,
    struct wlr_output *wlr_output_ptr);

/**
 * @param workspace_ptr
 * @param next                false for the previous one.
 *
 * @return The workspace next to it, among those on the same output, or NULL.
 */
wlmtk_workspace_t *wlmtk_desktop_neighbor_workspace(
    wlmtk_workspace_t *workspace_ptr,
    bool next);

/**
 * Moves the workspace before another one in the order of workspaces.
 *
 * @param desktop_ptr
 * @param workspace_ptr
 * @param before_ptr          NULL to move it to the end.
 */
void wlmtk_desktop_move_workspace(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_workspace_t *before_ptr);

/**
 * Empties the last workspace, for destroying it. Like Window Maker: If it is
 * the current workspace, switches to the one before first. Windows on it are
 * moved to the workspace before.
 *
 * @param desktop_ptr
 *
 * @return The workspace, or NULL if it is the only one.
 */
wlmtk_workspace_t *wlmtk_desktop_vacate_last_workspace(wlmtk_desktop_t *desktop_ptr);

/**
 * Switches to the next workspace. The ones spanning all outputs wrap around,
 * the ones bound to an output do not.
 *
 * @param desktop_ptr
 */
void wlmtk_desktop_switch_to_next_workspace(wlmtk_desktop_t *desktop_ptr);

/**
 * Switches to the previous workspace.
 *
 * @param desktop_ptr
 */
void wlmtk_desktop_switch_to_previous_workspace(wlmtk_desktop_t *desktop_ptr);

/**
 * Returns the workspace at position `index` (counting from 0), among those on
 * the same output as the current one.
 *
 * @param desktop_ptr
 * @param index
 *
 * @return The workspace, or NULL if there are not that many workspaces.
 */
wlmtk_workspace_t *wlmtk_desktop_get_workspace_at(
    wlmtk_desktop_t *desktop_ptr,
    size_t index);

/**
 * Switches to the workspace at position `index` (counting from 0).
 *
 * @param desktop_ptr
 * @param index
 *
 * @return false if there is no workspace at `index`.
 */
bool wlmtk_desktop_switch_to_workspace_at(
    wlmtk_desktop_t *desktop_ptr,
    size_t index);

/**
 * Runs |func()| for each workspace.
 *
 * @param desktop_ptr
 * @param func
 * @param ud_ptr
 */
void wlmtk_desktop_for_each_workspace(
    wlmtk_desktop_t *desktop_ptr,
    void (*func)(bs_dllist_node_t *dlnode_ptr, void *ud_ptr),
    void *ud_ptr);

/**
 * Locks the desktop, using the provided element.
 *
 * The desktop must not be locked already, unless the earlier lock was
 * abandoned (see @ref wlmtk_desktop_lock_unreference): Then `element_ptr`
 * takes over the lock. If locked successfully, the desktop will
 * keep a reference to `element_ptr`. The lock must call @ref wlmtk_desktop_unlock
 * to unlock desktop, and for releasing the reference.
 *
 * @param desktop_ptr
 * @param element_ptr
 *
 * @return Whether the lock was established.
 */
bool wlmtk_desktop_lock(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_element_t *element_ptr);

/**
 * Unlocks the desktop, and releases the reference from @ref wlmtk_desktop_lock.
 *
 * Unlocking can only be done with `element_ptr` matching the `element_ptr`
 * argument from @ref wlmtk_desktop_lock.
 *
 * @param desktop_ptr
 * @param element_ptr
 *
 * @return Whether the lock was lifted.
 */
bool wlmtk_desktop_unlock(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_element_t *element_ptr);

/** @return Whether desktop is locked. */
bool wlmtk_desktop_locked(wlmtk_desktop_t *desktop_ptr);

/**
 * @return Whether desktop is locked, and the lock is held by an element. That
 *     is false if the desktop is unlocked, or if the lock was abandoned.
 */
bool wlmtk_desktop_lock_held(wlmtk_desktop_t *desktop_ptr);

/**
 * Releases the lock reference, but keeps the desktop locked.
 *
 * This is in accordance with the session lock protocol specification [1],
 * stating the session should remain locked if the client dies.
 * This call is a no-op if `element_ptr` is not currently the lock of
 * `desktop_ptr`.
 *
 * [1] https://wayland.app/protocols/ext-session-lock-v1
 *
 * @param desktop_ptr
 * @param element_ptr
 */
void wlmtk_desktop_lock_unreference(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_element_t *element_ptr);

/**
 * Shows the element in place of the windows of all workspaces, above the
 * bottom layer and below the top layer. The windows stay mapped, but are not
 * drawn and take no pointer.
 *
 * @param desktop_ptr
 * @param element_ptr         NULL: The windows again.
 */
void wlmtk_desktop_set_overview(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_element_t *element_ptr);

/** @returns pointer to the desktop's @ref wlmtk_element_t. (Temporary) */
wlmtk_element_t *wlmtk_desktop_element(wlmtk_desktop_t *desktop_ptr);

/** Updates the style for all windows contained in desktop. */
bool wlmtk_desktop_set_style(
    wlmtk_desktop_t *desktop_ptr,
    const struct wlmtk_desktop_style *style_ptr,
    wlmtk_window_style_ref_t *window_style_ref_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr);

/**
 * Returns the @ref wlmtk_layer_t for the specified `layer`.
 *
 * @param desktop_ptr
 * @param layer
 *
 * @return The toolkit layer.
 */
wlmtk_layer_t *wlmtk_desktop_get_layer(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_desktop_layer_t layer);

/**
 * Returns the area of `wlr_output_ptr` that docks are positioned in: The
 * output's, minus the exclusive zones of the panels that span a full edge, in
 * any layer. See @ref wlmtk_panel_set_docked.
 *
 * @param desktop_ptr
 * @param wlr_output_ptr
 *
 * @return The area, in layout coordinates.
 */
struct wlr_box wlmtk_desktop_get_dock_area(
    wlmtk_desktop_t *desktop_ptr,
    struct wlr_output *wlr_output_ptr);

/** @return Whether an element of the desktop holds a pointer grab. */
bool wlmtk_desktop_pointer_is_grabbed(wlmtk_desktop_t *desktop_ptr);

/**
 * Returns the area of `wlr_output_ptr` that is usable for windows: The output's
 * extents, minus the exclusive zones of panels (eg. docks, layer shells) in
 * all of the desktop's layers.
 *
 * @param desktop_ptr
 * @param wlr_output_ptr      The output, or NULL for the primary output.
 *
 * @return The usable area, in layout coordinates. An empty box, if there is
 *     no output.
 */
struct wlr_box wlmtk_desktop_get_usable_area(
    wlmtk_desktop_t *desktop_ptr,
    struct wlr_output *wlr_output_ptr);

/** Window placement policies. See @ref wlmtk_desktop_set_window_placement. */
typedef enum {
    /** Places windows in free spots, filling the area row by row. */
    WLMTK_WINDOW_PLACEMENT_SMART,
    /** Centers windows in the usable area of the output under the pointer. */
    WLMTK_WINDOW_PLACEMENT_CENTER,
} wlmtk_window_placement_t;

/** Sets the policy for placing new windows. Default: Smart. */
void wlmtk_desktop_set_window_placement(
    wlmtk_desktop_t *desktop_ptr,
    wlmtk_window_placement_t placement);

/** @return The policy for placing new windows. */
wlmtk_window_placement_t wlmtk_desktop_get_window_placement(
    wlmtk_desktop_t *desktop_ptr);

/**
 * Sets whether windows get activated when the pointer enters them
 * ("focus follows pointer", Window Maker's 'sloppy' focus). Default: false,
 * windows get activated by a click.
 *
 * @param desktop_ptr
 * @param follows
 */
void wlmtk_desktop_set_focus_follows_pointer(
    wlmtk_desktop_t *desktop_ptr,
    bool follows);

/** @return Whether windows get activated when the pointer enters them. */
bool wlmtk_desktop_get_focus_follows_pointer(wlmtk_desktop_t *desktop_ptr);

/** Unit test cases. */
extern const bs_test_set_t wlmtk_desktop_test_set;

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif /* __WLMTK_DESKTOP_H__ */
/* == End of desktop.h ===================================================== */
