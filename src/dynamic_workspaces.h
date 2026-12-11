/* ========================================================================= */
/**
 * @file dynamic_workspaces.h
 *
 * Workspaces that come and go with their use, for the Scrolling mode: Every
 * output has its own, with one empty workspace at the end. Those left without
 * windows are removed, unless they have a name. Switching slides them.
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
#ifndef __WLMAKER_DYNAMIC_WORKSPACES_H__
#define __WLMAKER_DYNAMIC_WORKSPACES_H__

#include <stdbool.h>

#include "scroll.h"
#include "server.h"
#include "toolkit/toolkit.h"
#include "wz-config.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

/** Forward declaration: State of the dynamic workspaces. */
typedef struct _wlmaker_dynamic_workspaces_t wlmaker_dynamic_workspaces_t;

/**
 * Creates the dynamic workspaces, inactive.
 *
 * @param server_ptr
 * @param cfg_ptr             Configuration. Must outlive them.
 * @param scroll_ptr          The scrolling: Asked for a new layout, and so for
 *                            a refresh, once an animation ended.
 *
 * @return NULL on error.
 */
wlmaker_dynamic_workspaces_t *wlmaker_dynamic_workspaces_create(
    wlmaker_server_t *server_ptr,
    const wz_config *cfg_ptr,
    wlmaker_scroll_t *scroll_ptr);

/** Destroys the state. The workspaces stay as they are. */
void wlmaker_dynamic_workspaces_destroy(wlmaker_dynamic_workspaces_t *dw_ptr);

/**
 * Gives every output its own workspaces: The existing ones go to the primary
 * output. The windows on another output move to its workspace of the same
 * number. With the monitors joined in the configuration, the workspaces stay
 * as they are, spanning all outputs.
 *
 * Empty ones stay until @ref wlmaker_dynamic_workspaces_refresh.
 */
void wlmaker_dynamic_workspaces_enter(wlmaker_dynamic_workspaces_t *dw_ptr);

/**
 * Back to workspaces spanning all outputs, as many as there were: The
 * reverse of @ref wlmaker_dynamic_workspaces_enter.
 */
void wlmaker_dynamic_workspaces_leave(wlmaker_dynamic_workspaces_t *dw_ptr);

/** @return Whether the workspaces are dynamic. */
bool wlmaker_dynamic_workspaces_active(
    const wlmaker_dynamic_workspaces_t *dw_ptr);

/**
 * @return Whether they are as the configuration has it: Otherwise, they have
 *     to be left and entered again.
 */
bool wlmaker_dynamic_workspaces_as_configured(
    const wlmaker_dynamic_workspaces_t *dw_ptr);

/**
 * Adds and removes workspaces as needed, and has those of an output that is
 * gone on another one until it is back. To be called from the event loop, not
 * from within a signal of the desktop.
 */
void wlmaker_dynamic_workspaces_refresh(wlmaker_dynamic_workspaces_t *dw_ptr);

/** The output layout changed: No workspace refers to an output that is gone. */
void wlmaker_dynamic_workspaces_outputs_changed(
    wlmaker_dynamic_workspaces_t *dw_ptr);

/**
 * Adds an empty workspace beside the current one.
 *
 * @param dw_ptr
 * @param below               Whether after the current one, or before.
 *
 * @return The workspace, or NULL on error or if not active.
 */
wlmtk_workspace_t *wlmaker_dynamic_workspaces_insert(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    bool below);

/**
 * Adds an empty workspace to the output.
 *
 * @param dw_ptr
 * @param wlr_output_ptr
 * @param before_ptr          The workspace it goes before. NULL: At the end.
 *
 * @return The workspace, or NULL on error or if not active.
 */
wlmtk_workspace_t *wlmaker_dynamic_workspaces_insert_before(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr,
    wlmtk_workspace_t *before_ptr);

/**
 * Moves the current workspace among those of its output.
 *
 * @return Whether it moved.
 */
bool wlmaker_dynamic_workspaces_reorder(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    bool down);

/**
 * Moves the current workspace to another output, and shows it there.
 *
 * @return Whether it moved. Those spanning all outputs never do.
 */
bool wlmaker_dynamic_workspaces_to_output(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr);

/**
 * Names the current workspace: With a name, it stays when empty.
 *
 * @param dw_ptr
 * @param name_ptr            NULL or empty: No name, only the number.
 *
 * @return false on error or if not active.
 */
bool wlmaker_dynamic_workspaces_set_name(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    const char *name_ptr);

/** @return Whether the workspace has a name, other than its number. */
bool wlmaker_dynamic_workspaces_is_named(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    wlmtk_workspace_t *workspace_ptr);

/**
 * @return What is shown at the top of the output, in workspaces from its
 *     first one: Fractions while they move. -1 if they are not dynamic.
 */
double wlmaker_dynamic_workspaces_position(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr);

/** While the overview shows the windows, they are not clipped as they move. */
void wlmaker_dynamic_workspaces_set_overview(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    bool overview);

/**
 * The workspaces of the output follow a gesture.
 *
 * @param dw_ptr
 * @param wlr_output_ptr
 * @param offset              In workspaces, from the one shown when the
 *                            gesture began. Positive: Towards the next one.
 */
void wlmaker_dynamic_workspaces_drag(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr,
    double offset);

/**
 * The gesture ended: Switches to the workspace nearest to the offset.
 *
 * @param dw_ptr
 * @param wlr_output_ptr
 * @param offset              As above, where it would come to rest.
 */
void wlmaker_dynamic_workspaces_drop(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr,
    double offset);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // __WLMAKER_DYNAMIC_WORKSPACES_H__
/* == End of dynamic_workspaces.h ========================================== */
