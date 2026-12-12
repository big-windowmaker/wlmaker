/* ========================================================================= */
/**
 * @file workspace.h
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
#ifndef __WLMTK_WORKSPACE_H__
#define __WLMTK_WORKSPACE_H__


#include <stdbool.h>
#include <stdint.h>
#include <libbase/libbase.h>

/** State of the workspace. */
typedef struct _wlmtk_workspace_t wlmtk_workspace_t;

struct wlmtk_tile_style;

#include "desktop.h"  // IWYU pragma: keep
#include "element.h"
#include "window.h"  // IWYU pragma: keep

/** Forward declaration: wlr output layout. */
struct wlr_output;
struct wlr_output_layout;

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

/**
 * Creates a workspace.
 *
 * @param wlr_output_layout_ptr Output layout. Must outlive the workspace.
 * @param name_ptr
 * @param tile_style_ptr
 *
 * @return Pointer to the workspace state, or NULL on error. Must be free'd
 *     via @ref wlmtk_workspace_destroy.
 */
wlmtk_workspace_t *wlmtk_workspace_create(
    struct wlr_output_layout *wlr_output_layout_ptr,
    const char *name_ptr,
    const struct wlmtk_tile_style *tile_style_ptr);

/**
 * Destroys the workspace. Will destroy any stil-contained element.
 *
 * @param workspace_ptr
 */
void wlmtk_workspace_destroy(wlmtk_workspace_t *workspace_ptr);

/**
 * Sets or updates workspace details.
 *
 * @param workspace_ptr
 * @param index
 */
void wlmtk_workspace_set_details(
    wlmtk_workspace_t *workspace_ptr,
    int index);

/**
 * Retrieves the naming details of this workspace.
 *
 * @param workspace_ptr
 * @param name_ptr_ptr
 * @param index_ptr
 */
void wlmtk_workspace_get_details(
    wlmtk_workspace_t *workspace_ptr,
    const char **name_ptr_ptr,
    int *index_ptr);

/**
 * Renames the workspace.
 *
 * @param workspace_ptr
 * @param name_ptr
 *
 * @return false if out of memory. The name stays as it was, then.
 */
bool wlmtk_workspace_set_name(
    wlmtk_workspace_t *workspace_ptr,
    const char *name_ptr);

/**
 * Sets the output the workspace is bound to, and has the windows move there.
 * To be called through @ref wlmtk_desktop_set_workspace_output.
 *
 * @param workspace_ptr
 * @param wlr_output_ptr      NULL to span all outputs.
 */
void wlmtk_workspace_set_wlr_output(
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr);

/**
 * Moves the window from one area to another, eg. of outputs: To the same place
 * there, as far as it fits. A window that is there already stays.
 *
 * @param window_ptr          Must be mapped.
 * @param from_ptr
 * @param to_ptr
 */
void wlmtk_workspace_shift_window(
    wlmtk_window_t *window_ptr,
    const struct wlr_box *from_ptr,
    const struct wlr_box *to_ptr);

/**
 * @param workspace_ptr
 *
 * @return The output the workspace is bound to, or NULL if it spans them all.
 */
struct wlr_output *wlmtk_workspace_get_wlr_output(
    wlmtk_workspace_t *workspace_ptr);

/**
 * Shows or hides the workspace's windows. To be called by the desktop, which
 * has the workspaces of an output take turns.
 *
 * @param workspace_ptr
 * @param shown
 */
void wlmtk_workspace_set_shown(wlmtk_workspace_t *workspace_ptr, bool shown);

/**
 * @param workspace_ptr
 *
 * @return Whether the workspace is on an output. Of these, only the desktop's
 *     current one is also enabled.
 */
bool wlmtk_workspace_shown(wlmtk_workspace_t *workspace_ptr);

/**
 * Refresh the output layout.
 *
 * Should be called whenever @ref wlmtk_workspace_t::wlr_output_layout_ptr is
 * upated. @ref wlmtk_workspace_t does not bind to the layout's `changed`
 * listener, in order for callers to enforce desired sequencing. *
 * Afterwards, callers should also update the maximization area by calling
 * @ref wlmtk_workspace_set_maximize_extents for each output.
 *
 * @param workspace_ptr
 */
void wlmtk_workspace_refresh_output_layout(wlmtk_workspace_t *workspace_ptr);

/**
 * Sets the area available for maximized windows on the given output.
 *
 * @param workspace_ptr
 * @param wlr_output_ptr
 * @param extents_ptr
 */
void wlmtk_workspace_set_maximize_extents(
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    const struct wlr_box *extents_ptr);

/**
 * Returns the workspace's output extents available for maximized windows.
 *
 * @param workspace_ptr
 * @param wlr_output_ptr      Output to lookup the extents for. May be NULL,
 *                            in which case the primary output is used.
 *
 * @return A `struct wlr_box` that lines out the available space and position.
 */
struct wlr_box wlmtk_workspace_get_maximize_extents(
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr);

/**
 * Returns the extents of the workspace available for fullscreen windows.
 *
 * @param workspace_ptr
 * @param wlr_output_ptr      Output to lookup the extents for. May be NULL,
 *                            in which case the primary output is used.
 *
 * @return A `struct wlr_box` that lines out the available space and position.
 */
struct wlr_box wlmtk_workspace_get_fullscreen_extents(
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr);

/**
 * Confines the window to remain entirely within workspace extents.
 *
 * A no-op if window_ptr is not mapped to workspace_ptr.
 *
 * @param workspace_ptr
 * @param window_ptr
 */
void wlmtk_workspace_confine_within(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr);

/** Returns @ref wlmtk_workspace_t::wlr_output_layout_ptr. */
struct wlr_output_layout *wlmtk_workspace_get_wlr_output_layout(
    wlmtk_workspace_t *workspace_ptr);

/**
 * Enabled or disables the workspace.
 *
 * An enabled workspace can have keyboard focus and activated windows. When
 * re-enabling a workspace, the formerly activated window will get re-activated
 * and re-gains keyboard focus.
 *
 * @param workspace_ptr
 * @param enabled
 */
void wlmtk_workspace_enable(wlmtk_workspace_t *workspace_ptr, bool enabled);

/** @return whether this workspace is enabled. */
bool wlmtk_workspace_enabled(wlmtk_workspace_t *workspace_ptr);

/**
 * Maps the window: Adds it to the workspace container and makes it visible.
 *
 * @param workspace_ptr
 * @param window_ptr
 */
void wlmtk_workspace_map_window(wlmtk_workspace_t *workspace_ptr,
                                 wlmtk_window_t *window_ptr);

/**
 * Unmaps the window: Sets it as invisible and removes it from the container.
 *
 * @param workspace_ptr
 * @param window_ptr
 */
void wlmtk_workspace_unmap_window(wlmtk_workspace_t *workspace_ptr,
                                   wlmtk_window_t *window_ptr);

/**
 * Moves a mapped window to another workspace of the desktop. It stays mapped,
 * with its position and states (minimized, fullscreen), and gets the focus
 * once that workspace is the current one.
 *
 * @param window_ptr
 * @param to_ptr
 */
void wlmtk_workspace_transfer_window(
    wlmtk_window_t *window_ptr,
    wlmtk_workspace_t *to_ptr);

/**
 * Transfers the window, as @ref wlmtk_workspace_transfer_window, for a move
 * the user asked for: To a workspace bound to another output, the window goes
 * to the same place on that output.
 *
 * @param window_ptr
 * @param to_ptr
 */
void wlmtk_workspace_send_window(
    wlmtk_window_t *window_ptr,
    wlmtk_workspace_t *to_ptr);

/**
 * Sets the window's position.
 *
 * @param workspace_ptr
 * @param window_ptr
 * @param x
 * @param y
 */
void wlmtk_workspace_set_window_position(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr,
    int x,
    int y);

/**
 * Returns the `bs_dllist_t` of currently mapped windows.
 *
 * @param workspace_ptr
 *
 * @return A pointer to the list. Note that the list should not be manipulated
 *     directly. It's contents can change on @ref wlmtk_workspace_map_window
 *     or @ref wlmtk_workspace_unmap_window calls.
 */
bs_dllist_t *wlmtk_workspace_get_windows_dllist(
    wlmtk_workspace_t *workspace_ptr);

/**
 * Promotes the window to the fullscreen layer (or back).
 *
 * To be called by @ref wlmtk_window_commit_fullscreen.
 *
 * @param workspace_ptr
 * @param window_ptr
 * @param fullscreen
 */
void wlmtk_workspace_window_to_fullscreen(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr,
    bool fullscreen);

/**
 * Initiates a 'move' for the window.
 *
 * @param workspace_ptr
 * @param window_ptr
 */
void wlmtk_workspace_begin_window_move(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr);

/**
 * Initiates a 'resize' for the window.
 *
 * @param workspace_ptr
 * @param window_ptr
 * @param edges
 */
void wlmtk_workspace_begin_window_resize(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr,
    uint32_t edges);

/**
 * Sets the button whose release ends the next move or resize (BTN_LEFT by
 * default; back to it when the move or resize ends).
 *
 * @param workspace_ptr
 * @param button              linux/input-event-codes.h
 */
void wlmtk_workspace_set_release_button(
    wlmtk_workspace_t *workspace_ptr,
    uint32_t button);

/** Acticates `window_ptr`. Will de-activate an earlier window. */
void wlmtk_workspace_activate_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr);

/** @return Pointer to the activated @ref wlmtk_window_t, if any. */
wlmtk_window_t *wlmtk_workspace_get_activated_window(
    wlmtk_workspace_t *workspace_ptr);

/**
 * Activates the @ref wlmtk_window_t *before* the currently activated one.
 *
 * Intended to permit cycling through tasks. Will activate the window, but not
 * raise it. See @ref wlmtk_workspace_activate_next_window.
 *
 * @param workspace_ptr
 */
void wlmtk_workspace_activate_previous_window(
    wlmtk_workspace_t *workspace_ptr);

/**
 * Activates the @ref wlmtk_window_t *after* the currently activated one.
 *
 * Intended to permit cycling through tasks. Will activate the window, but not
 * raise it. See @ref wlmtk_workspace_activate_previous_window.
 *
 * @param workspace_ptr
 */
void wlmtk_workspace_activate_next_window(
    wlmtk_workspace_t *workspace_ptr);

/**
 * Raises `window_ptr`: Will show it atop all other windows. A minimized
 * window is restored.
 */
void wlmtk_workspace_raise_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr);

/** Hints for placing a window, see @ref wlmtk_workspace_map_window_with_hint. */
typedef struct {
    /** Whether the client requested a position: @ref x, @ref y. */
    bool                      has_position;
    /** Requested position of the window's top-left, in layout coordinates. */
    int                       x;
    /** Requested position of the window's top-left, in layout coordinates. */
    int                       y;
    /** For transient windows (eg. dialogs): Parent to center on. Or NULL. */
    wlmtk_window_t            *parent_ptr;
    /**
     * Exactly at @ref x, @ref y, not kept within the usable area (beside
     * the docks): A window covering an output, eg. a game in borderless
     * fullscreen.
     */
    bool                      exact;
} wlmtk_window_placement_hint_t;

/**
 * Maps the window, as @ref wlmtk_workspace_map_window, with hints for its
 * initial placement.
 *
 * @param workspace_ptr
 * @param window_ptr
 * @param hint_ptr            May be NULL.
 */
void wlmtk_workspace_map_window_with_hint(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr,
    const wlmtk_window_placement_hint_t *hint_ptr);

/**
 * Minimizes `window_ptr`: Hides it, but keeps it on the workspace. If it was
 * activated, the topmost visible window gets activated instead. Restore it
 * through @ref wlmtk_workspace_raise_window.
 *
 * @param workspace_ptr
 * @param window_ptr
 */
void wlmtk_workspace_minimize_window(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_window_t *window_ptr);

/** @return Pointer to @ref wlmtk_workspace_t::window_container's element. */
wlmtk_element_t *wlmtk_workspace_window_element(
    wlmtk_workspace_t *workspace_ptr);

/** @return Pointer to @ref wlmtk_workspace_t::fullscreen_container's elem. */
wlmtk_element_t *wlmtk_workspace_fullscreen_element(
    wlmtk_workspace_t *workspace_ptr);

/** @return pointer to the anchor @ref wlmtk_desktop_t of `workspace_ptr`. */
wlmtk_desktop_t *wlmtk_workspace_get_desktop(wlmtk_workspace_t *workspace_ptr);

/**
 * Sets the anchor @ref wlmtk_desktop_t of `workspace_ptr`.
 *
 * @protected Must only be called from @ref wlmtk_desktop_t.
 *
 * @param workspace_ptr
 * @param desktop_ptr
 */
void wlmtk_workspace_set_desktop(
    wlmtk_workspace_t *workspace_ptr,
    wlmtk_desktop_t *desktop_ptr);

/** @return Pointer to @ref wlmtk_workspace_t::dlnode. */
bs_dllist_node_t *wlmtk_dlnode_from_workspace(
    wlmtk_workspace_t *workspace_ptr);

/** @return Poitner to the @ref wlmtk_workspace_t of the `dlnode_ptr`. */
wlmtk_workspace_t *wlmtk_workspace_from_dlnode(
    bs_dllist_node_t *dlnode_ptr);

/** Unit tests for the workspace. */
extern const bs_test_set_t wlmtk_workspace_test_set;

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif /* __WLMTK_WORKSPACE_H__ */
/* == End of workspace.h =================================================== */
