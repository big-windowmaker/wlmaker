/* ========================================================================= */
/**
 * @file layer_panel.h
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
#ifndef __LAYER_PANEL_H__
#define __LAYER_PANEL_H__

#include <libbase/libbase.h>

/** Handler for a layer panel. */
typedef struct _wlmaker_layer_panel_t wlmaker_layer_panel_t;

#include "task_list.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

/** Forward declaration for wlroots layer surface. */
struct wlr_layer_surface_v1;
struct wlr_surface;
struct wlr_output;

/**
 * Creates a layer panel for the given layer surface.
 *
 * A layer panel is the implementation of a WLroots layer shell surface.
 *
 * @param wlr_layer_surface_v1_ptr
 * @param server_ptr
 *
 * @return The handler for the layer surface or NULL on error. The associated
 *     resources will be destroyed once `wlr_layer_surface_v1_ptr` is
 *     destroyed.
 */
wlmaker_layer_panel_t *wlmaker_layer_panel_create(
    struct wlr_layer_surface_v1 *wlr_layer_surface_v1_ptr,
    wlmaker_server_t *server_ptr);

/**
 * Gets the panel's position and size, in layout coordinates.
 *
 * @param layer_panel_ptr
 * @param box_ptr
 *
 * @return false if the panel is not mapped.
 */
bool wlmaker_layer_panel_get_box(
    wlmaker_layer_panel_t *layer_panel_ptr,
    struct wlr_box *box_ptr);

/**
 * Puts the panel in the layer it belongs in: For the Dock and the Clip's
 * launchers, as their level ("Dock position") says. Else, as requested.
 */
void wlmaker_layer_panel_update_layer(wlmaker_layer_panel_t *layer_panel_ptr);

/**
 * Moves the panel to the output, in the layer it is in. For the Dock and the
 * Clip's launchers (`wlmdock`), placed on an output when created: They go
 * where the docks are, after the outputs changed.
 */
void wlmaker_layer_panel_set_output(
    wlmaker_layer_panel_t *layer_panel_ptr,
    struct wlr_output *wlr_output_ptr);

/**
 * Positions the Dock or the Clip's launchers (`wlmdock`) where the compositor
 * has the Dock, or the Clip. `wlmdock` only knows their corner.
 */
void wlmaker_layer_panel_update_position(
    wlmaker_layer_panel_t *layer_panel_ptr);

/** @return The toolkit panel that is the superclass. */
wlmtk_panel_t *wlmaker_layer_panel_wlmtk_panel(
    wlmaker_layer_panel_t *layer_panel_ptr);

/** @return The panel's surface. */
struct wlr_surface *wlmaker_layer_panel_wlr_surface(
    wlmaker_layer_panel_t *layer_panel_ptr);

/** Unit test set of layer panel. */
extern const bs_test_set_t wlmaker_layer_panel_test_set;

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif /* __LAYER_PANEL_H__ */
/* == End of layer_panel.h ================================================= */
