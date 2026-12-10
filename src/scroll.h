/* ========================================================================= */
/**
 * @file scroll.h
 *
 * Scrolling mode of the zones ("Rolagem"): The windows of a workspace and
 * output are columns of a horizontal strip, and the output shows a part of
 * it. The strip's geometry comes from wmake-zones' engine (wz-scroll.h and
 * wz-view.h); this has the windows follow it, with clipping at the usable
 * area, animations and the memory of each window's place.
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
#ifndef __WLMAKER_SCROLL_H__
#define __WLMAKER_SCROLL_H__

#include <stdbool.h>
#include <stddef.h>

#include "server.h"
#include "toolkit/toolkit.h"
#include "wz-config.h"
#include "wz-layout.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

/** Forward declaration: The scrolling. */
typedef struct _wlmaker_scroll_t wlmaker_scroll_t;

/** What the scrolling needs from its owner, the zones. */
typedef struct {
    /** Argument for the calls below. */
    void                      *ud_ptr;
    /** Called before the windows are looked through (per-window rules). */
    void (*prepare)(void *ud_ptr);
    /** Whether the window belongs into a strip (no dialog, rule, ...). */
    bool (*accepts)(void *ud_ptr, wlmtk_window_t *window_ptr);
    /** The window enters the strips: Remember how it was. */
    void (*entered)(void *ud_ptr, wlmtk_window_t *window_ptr);
    /** The window left the strips. `restore`: Put it back as it was. */
    void (*left)(void *ud_ptr, wlmtk_window_t *window_ptr, bool restore);
    /** Called once the strips were laid out. */
    void (*arranged)(void *ud_ptr);
} wlmaker_scroll_owner_t;

/** Outcome of @ref wlmaker_scroll_command. */
typedef enum {
    /** Done. */
    WLMAKER_SCROLL_OK,
    /** Valid, but there was nothing to change. */
    WLMAKER_SCROLL_UNCHANGED,
    /** The active window is in no strip. */
    WLMAKER_SCROLL_NO_STRIP,
    /** No such operation, or a bad argument. */
    WLMAKER_SCROLL_INVALID,
} wlmaker_scroll_result_t;

/** State of a strip, for status reports. */
typedef struct {
    /** Its columns. @ref wlmaker_scroll_window has the windows of their IDs. */
    const wz_scroll           *scroll_ptr;
    /** The view's position in the strip, in pixels. */
    double                    view;
    /** Columns entirely out of view on the left. */
    int                       nleft;
    /** Columns entirely out of view on the right. */
    int                       nright;
} wlmaker_scroll_strip_t;

/**
 * Creates the scrolling, inactive.
 *
 * @param server_ptr
 * @param cfg_ptr             Configuration. Must outlive the scrolling.
 * @param owner_ptr           Is copied.
 *
 * @return The scrolling, or NULL on error.
 */
wlmaker_scroll_t *wlmaker_scroll_create(
    wlmaker_server_t *server_ptr,
    const wz_config *cfg_ptr,
    const wlmaker_scroll_owner_t *owner_ptr);

/** Destroys the scrolling. */
void wlmaker_scroll_destroy(wlmaker_scroll_t *scroll_ptr);

/** Enters the mode: The strips get their windows, those remembered first. */
void wlmaker_scroll_enter(wlmaker_scroll_t *scroll_ptr);

/**
 * Leaves the mode. The strips stay in memory: Entering again has the columns,
 * widths, groups and the view as they were.
 *
 * @param scroll_ptr
 * @param keep                Whether the windows on that output stay where
 *                            they are (for the tiling), instead of going back
 *                            to how they were. Gets the owner's `ud_ptr`.
 */
void wlmaker_scroll_leave(
    wlmaker_scroll_t *scroll_ptr,
    bool (*keep)(void *ud_ptr, struct wlr_output *wlr_output_ptr));

/** @return Whether the mode is active. */
bool wlmaker_scroll_active(const wlmaker_scroll_t *scroll_ptr);

/**
 * Has windows and strips match each other again: Windows that opened, closed
 * or changed state, a changed usable area or configuration. Runs once the
 * event loop is idle, before the next frame.
 */
void wlmaker_scroll_mark(wlmaker_scroll_t *scroll_ptr);

/** The output layout changed: No window refers to an output that is gone. */
void wlmaker_scroll_outputs_changed(wlmaker_scroll_t *scroll_ptr);

/**
 * @param scroll_ptr
 * @param window_ptr
 * @param box_ptr             Where the strip has the window, even if out of
 *                            view. May be NULL.
 * @param visible_ptr         Whether some of it is in view. May be NULL.
 *
 * @return Whether the window is in a strip.
 */
bool wlmaker_scroll_has(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr,
    struct wlr_box *box_ptr,
    bool *visible_ptr);

/** The window (of a strip) is being dragged. */
void wlmaker_scroll_drag_begin(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr);

/**
 * The dragged window moved: Scrolls when the pointer is at a side of the
 * output.
 *
 * @param scroll_ptr
 * @param x                   Pointer position, layout coordinates.
 * @param y
 * @param target_ptr          Set to the place it would take if dropped there.
 *
 * @return The output of that place, or NULL.
 */
struct wlr_output *wlmaker_scroll_drag_motion(
    wlmaker_scroll_t *scroll_ptr,
    double x,
    double y,
    wz_rect *target_ptr);

/** The dragged window was dropped (or the drag was cancelled). */
void wlmaker_scroll_drag_end(
    wlmaker_scroll_t *scroll_ptr,
    double x,
    double y,
    bool cancelled);

/**
 * The strip follows a swipe.
 *
 * @param scroll_ptr
 * @param workspace_ptr
 * @param wlr_output_ptr
 * @param by                  How far to scroll, in pixels. Positive: Towards
 *                            the last column.
 */
void wlmaker_scroll_swipe(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    double by);

/**
 * The swipe ended: The strip stops at a column, which gets the focus.
 *
 * @param scroll_ptr
 * @param speed               Speed of the swipe, in pixels per second, with
 *                            the sign of `by` above. 0 for no inertia.
 */
void wlmaker_scroll_swipe_end(wlmaker_scroll_t *scroll_ptr, double speed);

/**
 * While the overview shows the windows, they are not clipped, and their
 * elements stay where they are. See @ref wlmaker_scroll_get_place.
 */
void wlmaker_scroll_set_overview(wlmaker_scroll_t *scroll_ptr, bool overview);

/**
 * @param scroll_ptr
 * @param window_ptr
 * @param box_ptr             Where the strip has it at this time, also during
 *                            animations, and out of view.
 * @param covered_ptr         Whether it is behind another tab.
 * @param wlr_output_ptr_ptr  The output of the strip. NULL if it is gone.
 *
 * @return Whether the window is in a strip.
 */
bool wlmaker_scroll_get_place(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr,
    struct wlr_box *box_ptr,
    bool *covered_ptr,
    struct wlr_output **wlr_output_ptr_ptr);

/**
 * @param scroll_ptr
 * @param window_ptr          A window of any strip.
 * @param workspace_ptr
 * @param wlr_output_ptr
 * @param x                   Layout coordinates.
 * @param y
 * @param column              Whether its whole column is dropped.
 * @param box_ptr             Set to the place @ref wlmaker_scroll_drop gives
 *                            the window.
 *
 * @return false if the window is in no strip, or on error.
 */
bool wlmaker_scroll_preview_drop(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    double x,
    double y,
    bool column,
    struct wlr_box *box_ptr);

/**
 * Moves the window to the position in the strip of a workspace. The focus
 * stays with the workspace it left.
 *
 * @return false if the window is in no strip, or on error.
 */
bool wlmaker_scroll_drop(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    double x,
    double y,
    bool column);

/** The user resized the window: Its column takes the size. */
void wlmaker_scroll_resized(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_window_t *window_ptr);

/**
 * Runs an operation on the strip of the active window.
 *
 * @param scroll_ptr
 * @param op_ptr              "focus", "move", "width", ...
 * @param arg_ptr             May be NULL.
 */
wlmaker_scroll_result_t wlmaker_scroll_command(
    wlmaker_scroll_t *scroll_ptr,
    const char *op_ptr,
    const char *arg_ptr);

/**
 * Moves the active window to another strip, beside the active column there.
 * The focus stays with the workspace.
 *
 * @param scroll_ptr
 * @param workspace_ptr
 * @param wlr_output_ptr
 * @param column              Whether the window's whole column moves.
 *
 * @return false if the active window is in no strip, or in that one already.
 */
bool wlmaker_scroll_send(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    bool column);

/**
 * @param scroll_ptr
 * @param workspace_ptr
 * @param wlr_output_ptr
 * @param strip_ptr           Filled in.
 *
 * @return false if there is no strip, or it is empty.
 */
bool wlmaker_scroll_get_strip(
    wlmaker_scroll_t *scroll_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr,
    wlmaker_scroll_strip_t *strip_ptr);

/** @return The window of an ID in @ref wlmaker_scroll_strip_t::scroll_ptr. */
wlmtk_window_t *wlmaker_scroll_window(long id);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // __WLMAKER_SCROLL_H__
/* == End of scroll.h ====================================================== */
