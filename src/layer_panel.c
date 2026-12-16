/* ========================================================================= */
/**
 * @file layer_panel.c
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

#include "layer_panel.h"

#include <inttypes.h>
#include <libbase/libbase.h>
#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/util/edges.h>
#undef WLR_USE_UNSTABLE

#include "toolkit/toolkit.h"
#include "wlr-layer-shell-unstable-v1-protocol.h"
#include "xdg_popup.h"
#include "appicons.h"
#include "clip.h"
#include "dock_fx.h"
#include "dock_launchers.h"
#include "dock_menu.h"
#include "dock_position.h"
#include "tile_drag.h"
#include "input/manager.h"
#include "server.h"

/* == Declarations ========================================================= */

/** State of a layer panel. */
struct _wlmaker_layer_panel_t {
    /** We're deriving this from a @ref wlmtk_panel_t as superclass. */
    wlmtk_panel_t             super_panel;

    /** Links to the wlroots layer surface for this panel. */
    struct wlr_layer_surface_v1 *wlr_layer_surface_v1_ptr;
    /** Back-link to @ref wlmaker_server_t. */
    wlmaker_server_t          *server_ptr;

    /** The wrapped surface, will be the principal element of the panel. */
    wlmtk_surface_t           *wlmtk_surface_ptr;
    /** Listener for the `map` signal raised by `wlmtk_surface_t`. */
    struct wl_listener        surface_map_listener;
    /** Listener for the `unmap` signal raised by `wlmtk_surface_t`. */
    struct wl_listener        surface_unmap_listener;

    /** Listener for the `commit` signal raised by `wlr_surface`. */
    struct wl_listener        surface_commit_listener;

    /** Listener for the `destroy` signal raised by `wlr_layer_surface_v1`. */
    struct wl_listener        destroy_listener;
    /** Listener for `new_popup` signal raised by `wlr_layer_surface_v1`. */
    struct wl_listener        new_popup_listener;

    /** The superclass element's original virtual method table. */
    wlmtk_element_vmt_t       orig_element_vmt;
    /** Whether this is the Dock (namespace "wlmdock"): It can be dragged. */
    bool                      is_dock;
    /** Whether these are the Clip's launchers (namespace "wlmdock-clip"). */
    bool                      is_clip_launchers;
    /**
     * Whether this is the row of application icons (namespace
     * @ref WLMAKER_APPICONS_NAMESPACE): Window Maker's appicons.
     */
    bool                      is_appicons;
    /**
     * A button is held on a plain panel (an on-screen keyboard, a dock-app):
     * It keeps the pointer until the last button is released, also outside
     * of it, as windows do on other compositors (implicit grab).
     */
    bool                      implicit_grab;
    /** Whether the left button is held on the Dock: May become a drag. */
    bool                      drag_pending;
    /** Whether the Dock is being dragged, with all its icons. */
    bool                      dragging;
    /** Pointer position where the button was pressed, in layout coords. */
    double                    drag_start_x;
    /** Pointer position where the button was pressed, in layout coords. */
    double                    drag_start_y;
    /** Tile under the pointer when the button was pressed. -1 for none. */
    int                       press_index;
    /** Where the pointer was on that tile, in tile coordinates. */
    int                       press_tile_x;
    /** Where the pointer was on that tile, in tile coordinates. */
    int                       press_tile_y;
    /** A launcher being dragged on or off the docks, or NULL. */
    wlmaker_tile_drag_t       *tile_drag_ptr;
    /** Listener for @ref wlmtk_element_events_t::pointer_leave. */
    struct wl_listener        pointer_leave_listener;
    /** Time of the last click on a launcher, for telling double-clicks. */
    uint32_t                  last_click_msec;
    /** Tile of the last click. */
    int                       last_click_index;
    /** Tile the balloon is shown (or pending) for. -1 for none. */
    int                       balloon_index;
    /** The Dock's launcher index of the drawer under the pointer, or -1. */
    int                       hover_drawer;
};

wlmaker_layer_panel_t *_wlmaker_layer_panel_create_from_surface(
    struct wlr_layer_surface_v1 *wlr_layer_surface_v1_ptr,
    wlmaker_server_t *server_ptr,
    wlmtk_surface_t *wlmtk_surface_ptr);

    static void _wlmaker_layer_panel_destroy(
    wlmaker_layer_panel_t *layer_panel_ptr);
static void _wlmaker_layer_panel_element_destroy(
    wlmtk_element_t *element_ptr);
static bool _wlmaker_layer_panel_element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr);
static int _wlmaker_layer_panel_launcher_at(
    wlmaker_layer_panel_t *layer_panel_ptr,
    int index);
static bool _wlmaker_layer_panel_element_pointer_accepts_motion(
    wlmtk_element_t *element_ptr,
    wlmtk_pointer_motion_event_t *motion_event_ptr);
static void _wlmaker_layer_panel_element_pointer_grab_cancel(
    wlmtk_element_t *element_ptr);
static void _wlmaker_layer_panel_end_drag(
    wlmaker_layer_panel_t *layer_panel_ptr);
static bool _wlmaker_layer_panel_tile_at(
    wlmaker_layer_panel_t *layer_panel_ptr,
    double x,
    double y,
    int *index_ptr,
    int *tile_x_ptr,
    int *tile_y_ptr);
static void _wlmaker_layer_panel_click(
    wlmaker_layer_panel_t *layer_panel_ptr,
    const wlmtk_button_event_t *button_event_ptr);
static void _wlmaker_layer_panel_start_tile_drag(
    wlmaker_layer_panel_t *layer_panel_ptr,
    double x,
    double y);
static bool _wlmaker_layer_panel_appicon_at(
    wlmaker_layer_panel_t *layer_panel_ptr,
    double x,
    double y,
    int *index_ptr,
    int *tile_x_ptr,
    int *tile_y_ptr);
static bool _wlmaker_layer_panel_appicons_button(
    wlmaker_layer_panel_t *layer_panel_ptr,
    const wlmtk_button_event_t *button_event_ptr);
static void _wlmaker_layer_panel_start_appicon_drag(
    wlmaker_layer_panel_t *layer_panel_ptr,
    double x,
    double y);
static uint32_t _wlmaker_layer_panel_modifiers(wlmaker_server_t *server_ptr);
static bool _wlmaker_layer_panel_double_click(
    wlmaker_layer_panel_t *layer_panel_ptr,
    int index,
    uint32_t time_msec);
static void _wlmaker_layer_panel_balloon(
    wlmaker_layer_panel_t *layer_panel_ptr,
    double x,
    double y);
static void _wlmaker_layer_panel_hover_drawer(
    wlmaker_layer_panel_t *layer_panel_ptr,
    int index);
static void _wlmaker_layer_panel_handle_pointer_leave(
    struct wl_listener *listener_ptr,
    void *data_ptr);

static bool _wlmaker_layer_panel_apply_keyboard(
    wlmaker_layer_panel_t *layer_panel_ptr,
    enum zwlr_layer_surface_v1_keyboard_interactivity interactivity,
    enum zwlr_layer_shell_v1_layer zwlr_layer);
static bool _wlmaker_layer_panel_apply_layer(
    wlmaker_layer_panel_t *layer_panel_ptr,
    enum zwlr_layer_shell_v1_layer zwlr_layer);

static wlmtk_panel_positioning_t _wlmaker_layer_panel_positioning(
    wlmaker_layer_panel_t *layer_panel_ptr,
    const struct wlr_layer_surface_v1_state *state_ptr);
static uint32_t _wlmaker_layer_panel_request_size(
    wlmtk_panel_t *panel_ptr,
    int width,
    int height);

static void _wlmaker_layer_panel_handle_surface_commit(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_layer_panel_handle_surface_map(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_layer_panel_handle_surface_unmap(
    struct wl_listener *listener_ptr,
    void *data_ptr);

static void _wlmaker_layer_panel_handle_destroy(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_layer_panel_handle_new_popup(
    struct wl_listener *listener_ptr,
    void *data_ptr);

/* == Data ================================================================= */

/** Virtual method table for the layer panel. */
static const wlmtk_panel_vmt_t _wlmaker_layer_panel_vmt = {
    .request_size = _wlmaker_layer_panel_request_size,
};
/** Virtual method table for the layer panel's superclass element. */
static const wlmtk_element_vmt_t _wlmaker_layer_panel_element_vmt = {
    .destroy = _wlmaker_layer_panel_element_destroy,
    .pointer_button = _wlmaker_layer_panel_element_pointer_button,
    .pointer_accepts_motion = _wlmaker_layer_panel_element_pointer_accepts_motion,
    .pointer_grab_cancel = _wlmaker_layer_panel_element_pointer_grab_cancel,
};

/** Distance the pointer must move with the button held, to drag the Dock. */
static const double _wlmaker_layer_panel_drag_threshold = 8;
/** Namespace of the Dock's layer surface, as used by `wlmdock`. */
static const char *_wlmaker_layer_panel_dock_namespace = "wlmdock";
/** Namespace of the Clip's launchers, as used by `wlmdock --clip`. */
static const char *_wlmaker_layer_panel_clip_namespace = "wlmdock-clip";

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmaker_layer_panel_t *wlmaker_layer_panel_create(
    struct wlr_layer_surface_v1 *wlr_layer_surface_v1_ptr,
    wlmaker_server_t *server_ptr)
{
    wlmtk_surface_t *surface_ptr = wlmtk_surface_create(
        wlr_layer_surface_v1_ptr->surface,
        server_ptr->wlr_seat_ptr);
    if (NULL == surface_ptr) return NULL;

    wlmaker_layer_panel_t *panel_ptr =
        _wlmaker_layer_panel_create_from_surface(
            wlr_layer_surface_v1_ptr,
            server_ptr,
            surface_ptr);
    if (NULL == panel_ptr) {
        wlmtk_surface_destroy(surface_ptr);
        return NULL;
    }

    return panel_ptr;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_layer_panel_get_box(
    wlmaker_layer_panel_t *layer_panel_ptr,
    struct wlr_box *box_ptr)
{
    wlmtk_element_t *e = wlmtk_panel_element(&layer_panel_ptr->super_panel);
    if (!e->visible || NULL == e->parent_container_ptr) return false;
    *box_ptr = wlmtk_element_get_dimensions_box(e);
    int x, y;
    wlmtk_element_get_absolute_position(e, &x, &y);
    box_ptr->x += x;
    box_ptr->y += y;
    return 0 < box_ptr->width && 0 < box_ptr->height;
}

/* ------------------------------------------------------------------------- */
struct wlr_surface *wlmaker_layer_panel_wlr_surface(
    wlmaker_layer_panel_t *layer_panel_ptr)
{
    return layer_panel_ptr->wlr_layer_surface_v1_ptr->surface;
}

/* ------------------------------------------------------------------------- */
void wlmaker_layer_panel_set_output(
    wlmaker_layer_panel_t *layer_panel_ptr,
    struct wlr_output *wlr_output_ptr)
{
    struct wlr_layer_surface_v1 *wlr_layer_surface_v1_ptr =
        layer_panel_ptr->wlr_layer_surface_v1_ptr;
    if (NULL == wlr_layer_surface_v1_ptr || NULL == wlr_output_ptr ||
        wlr_layer_surface_v1_ptr->output == wlr_output_ptr) return;
    wlmtk_layer_t *layer_ptr = wlmtk_panel_get_layer(
        &layer_panel_ptr->super_panel);
    if (NULL != layer_ptr &&
        !wlmtk_layer_has_output(layer_ptr, wlr_output_ptr)) return;

    wlr_layer_surface_v1_ptr->output = wlr_output_ptr;
    if (NULL == layer_ptr) return;
    wlmtk_layer_remove_panel(layer_ptr, &layer_panel_ptr->super_panel);
    wlmtk_layer_add_panel(
        layer_ptr, &layer_panel_ptr->super_panel, wlr_output_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_layer_panel_update_layer(wlmaker_layer_panel_t *layer_panel_ptr)
{
    struct wlr_layer_surface_v1 *ls_ptr =
        layer_panel_ptr->wlr_layer_surface_v1_ptr;
    // The first commit adds it to the layer: wlroots asserts if the surface is
    // configured before that.
    if (NULL == ls_ptr || !ls_ptr->initialized) return;
    _wlmaker_layer_panel_apply_layer(layer_panel_ptr, ls_ptr->current.layer);
}

/* ------------------------------------------------------------------------- */
void wlmaker_layer_panel_update_position(
    wlmaker_layer_panel_t *layer_panel_ptr)
{
    struct wlr_layer_surface_v1 *ls_ptr =
        layer_panel_ptr->wlr_layer_surface_v1_ptr;
    // Before the first commit, there is nothing to position.
    if (NULL == ls_ptr || !ls_ptr->initialized) return;
    wlmtk_panel_positioning_t pos = _wlmaker_layer_panel_positioning(
        layer_panel_ptr, &ls_ptr->current);
    wlmtk_panel_commit(
        &layer_panel_ptr->super_panel, ls_ptr->current.configure_serial, &pos);
}

/* ------------------------------------------------------------------------- */
wlmtk_panel_t *wlmaker_layer_panel_wlmtk_panel(
    wlmaker_layer_panel_t *layer_panel_ptr)
{
    return &layer_panel_ptr->super_panel;
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/**
 * Checks size and anchor, as the protocol requires: A width of 0 needs the
 * surface anchored to both the left and the right edge, a height of 0 to
 * both the top and the bottom edge.
 *
 * @param width
 * @param height
 * @param anchor
 *
 * @return true if valid.
 */
static bool _wlmaker_layer_panel_size_valid(
    int width, int height, uint32_t anchor)
{
    const uint32_t h = WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
    const uint32_t v = WLR_EDGE_TOP | WLR_EDGE_BOTTOM;
    if (0 == width && h != (anchor & h)) return false;
    if (0 == height && v != (anchor & v)) return false;
    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Constructor for the layer panel, with already-created surface.
 *
 * @param wlr_layer_surface_v1_ptr
 * @param server_ptr
 * @param wlmtk_surface_ptr
 *
 * @return The handler for the layer surface or NULL on error.
 */
wlmaker_layer_panel_t *_wlmaker_layer_panel_create_from_surface(
    struct wlr_layer_surface_v1 *wlr_layer_surface_v1_ptr,
    wlmaker_server_t *server_ptr,
    wlmtk_surface_t *wlmtk_surface_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = logged_calloc(
        1, sizeof(wlmaker_layer_panel_t));
    if (NULL == layer_panel_ptr) return NULL;
    layer_panel_ptr->wlr_layer_surface_v1_ptr = wlr_layer_surface_v1_ptr;
    layer_panel_ptr->server_ptr = server_ptr;
    layer_panel_ptr->wlmtk_surface_ptr = wlmtk_surface_ptr;

    wlmtk_panel_positioning_t pos = {};
    if (!wlmtk_panel_init(&layer_panel_ptr->super_panel, &pos)) {
        _wlmaker_layer_panel_destroy(layer_panel_ptr);
        return NULL;
    }
    wlmtk_panel_extend(
        &layer_panel_ptr->super_panel,
        &_wlmaker_layer_panel_vmt);
    layer_panel_ptr->orig_element_vmt = wlmtk_element_extend(
        wlmtk_panel_element(&layer_panel_ptr->super_panel),
        &_wlmaker_layer_panel_element_vmt);
    layer_panel_ptr->is_dock =
        NULL != wlr_layer_surface_v1_ptr->namespace &&
        0 == strcmp(wlr_layer_surface_v1_ptr->namespace,
                    _wlmaker_layer_panel_dock_namespace);
    layer_panel_ptr->is_clip_launchers =
        NULL != wlr_layer_surface_v1_ptr->namespace &&
        0 == strcmp(wlr_layer_surface_v1_ptr->namespace,
                    _wlmaker_layer_panel_clip_namespace);
    layer_panel_ptr->is_appicons =
        NULL != wlr_layer_surface_v1_ptr->namespace &&
        0 == strcmp(wlr_layer_surface_v1_ptr->namespace,
                    WLMAKER_APPICONS_NAMESPACE);
    if (layer_panel_ptr->is_dock) {
        server_ptr->dock_layer_panel_ptr = layer_panel_ptr;
    }
    if (layer_panel_ptr->is_clip_launchers) {
        server_ptr->clip_layer_panel_ptr = layer_panel_ptr;
    }
    wlmtk_panel_set_docked(
        &layer_panel_ptr->super_panel,
        layer_panel_ptr->is_dock || layer_panel_ptr->is_clip_launchers);
    layer_panel_ptr->press_index = -1;
    layer_panel_ptr->balloon_index = -1;
    layer_panel_ptr->hover_drawer = -1;
    wlmtk_util_connect_listener_signal(
        &wlmtk_panel_element(&layer_panel_ptr->super_panel)->events.pointer_leave,
        &layer_panel_ptr->pointer_leave_listener,
        _wlmaker_layer_panel_handle_pointer_leave);

    wlmtk_container_add_element_atop(
        &layer_panel_ptr->super_panel.super_container,
        NULL,
        wlmtk_surface_element(layer_panel_ptr->wlmtk_surface_ptr));
    wlmtk_element_set_visible(
        wlmtk_surface_element(layer_panel_ptr->wlmtk_surface_ptr), true);

    wlmtk_surface_connect_map_listener_signal(
        layer_panel_ptr->wlmtk_surface_ptr,
        &layer_panel_ptr->surface_map_listener,
        _wlmaker_layer_panel_handle_surface_map);
    wlmtk_surface_connect_unmap_listener_signal(
        layer_panel_ptr->wlmtk_surface_ptr,
        &layer_panel_ptr->surface_unmap_listener,
        _wlmaker_layer_panel_handle_surface_unmap);

    wlmtk_util_connect_listener_signal(
        &wlr_layer_surface_v1_ptr->surface->events.commit,
        &layer_panel_ptr->surface_commit_listener,
        _wlmaker_layer_panel_handle_surface_commit);

    wlmtk_util_connect_listener_signal(
        &wlr_layer_surface_v1_ptr->events.destroy,
        &layer_panel_ptr->destroy_listener,
        _wlmaker_layer_panel_handle_destroy);
    wlmtk_util_connect_listener_signal(
        &wlr_layer_surface_v1_ptr->events.new_popup,
        &layer_panel_ptr->new_popup_listener,
        _wlmaker_layer_panel_handle_new_popup);

    bs_log(BS_INFO, "Created layer panel %p with wlmtk surface %p",
           layer_panel_ptr, layer_panel_ptr->wlmtk_surface_ptr);
    return layer_panel_ptr;
}

/* ------------------------------------------------------------------------- */
/**
 * Destroys the layer panel and frees up all associated resources.
 *
 * @param layer_panel_ptr
 */
void _wlmaker_layer_panel_destroy(wlmaker_layer_panel_t *layer_panel_ptr)
{
    bs_log(BS_INFO, "Destroying layer panel %p with wlmtk surface %p",
           layer_panel_ptr, layer_panel_ptr->wlmtk_surface_ptr);
    if (layer_panel_ptr->server_ptr->dock_layer_panel_ptr == layer_panel_ptr) {
        layer_panel_ptr->server_ptr->dock_layer_panel_ptr = NULL;
    }
    if (layer_panel_ptr->server_ptr->clip_layer_panel_ptr == layer_panel_ptr) {
        layer_panel_ptr->server_ptr->clip_layer_panel_ptr = NULL;
    }
    if (NULL != layer_panel_ptr->tile_drag_ptr &&
        layer_panel_ptr->tile_drag_ptr ==
        layer_panel_ptr->server_ptr->tile_drag_ptr) {
        wlmaker_tile_drag_cancel(layer_panel_ptr->tile_drag_ptr);
    }
    layer_panel_ptr->tile_drag_ptr = NULL;
    if (NULL != layer_panel_ptr->server_ptr->dock_fx_ptr) {
        wlmaker_dock_fx_balloon_leave(
            layer_panel_ptr->server_ptr->dock_fx_ptr, layer_panel_ptr);
    }
    wlmtk_util_disconnect_listener(&layer_panel_ptr->pointer_leave_listener);

    wlmtk_layer_t *layer_ptr = wlmtk_panel_get_layer(
        &layer_panel_ptr->super_panel);
    if (NULL != layer_ptr) {
        wlmtk_layer_remove_panel(layer_ptr, &layer_panel_ptr->super_panel);
    }

    wlmtk_util_disconnect_listener(&layer_panel_ptr->new_popup_listener);
    wlmtk_util_disconnect_listener(&layer_panel_ptr->destroy_listener);
    wlmtk_util_disconnect_listener(&layer_panel_ptr->surface_commit_listener);

    wlmtk_util_disconnect_listener(&layer_panel_ptr->surface_unmap_listener);
    wlmtk_util_disconnect_listener(&layer_panel_ptr->surface_map_listener);
    if (NULL != layer_panel_ptr->wlmtk_surface_ptr) {
        wlmtk_container_remove_element(
            &layer_panel_ptr->super_panel.super_container,
            wlmtk_surface_element(layer_panel_ptr->wlmtk_surface_ptr));

        wlmtk_surface_destroy(layer_panel_ptr->wlmtk_surface_ptr);
        layer_panel_ptr->wlmtk_surface_ptr = NULL;
    }

    wlmtk_panel_fini(&layer_panel_ptr->super_panel);

    if (layer_panel_ptr->wlr_layer_surface_v1_ptr) {
        wlr_layer_surface_v1_destroy(layer_panel_ptr->wlr_layer_surface_v1_ptr);
        layer_panel_ptr->wlr_layer_surface_v1_ptr = NULL;
    }
    free(layer_panel_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::destroy, forwards to
 * @ref _wlmaker_layer_panel_destroy.
 *
 * @param element_ptr
 */
void _wlmaker_layer_panel_element_destroy(
    wlmtk_element_t *element_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_layer_panel_t, super_panel.super_container.super_element);
    _wlmaker_layer_panel_destroy(layer_panel_ptr);
}

/* ------------------------------------------------------------------------- */
/** @return Layer number, translated from protocol value. -1 on error. */
wlmtk_desktop_layer_t _wlmaker_layer_from_zwlr_layer(
    enum zwlr_layer_shell_v1_layer zwlr_layer)
{
    wlmtk_desktop_layer_t layer;
    switch (zwlr_layer) {
    case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND:
        layer = WLMTK_DESKTOP_LAYER_BACKGROUND;
        break;
    case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:
        layer = WLMTK_DESKTOP_LAYER_BOTTOM;
        break;
    case ZWLR_LAYER_SHELL_V1_LAYER_TOP:
        layer = WLMTK_DESKTOP_LAYER_TOP;
        break;
    case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:
        layer = WLMTK_DESKTOP_LAYER_OVERLAY;
        break;
    default:
        layer = -1;
        break;
    }
    return layer;
}

/* ------------------------------------------------------------------------- */
/**
 * Applies the requested keyboard setting.
 *
 * Supports 'NONE' and 'EXCLUSIVE' interactivity, but the latter only on
 * top and overlay layers.
 *
 * TODO(kaeser@gubbe.ch): Implement full support, once layer elements have a
 * means to organically obtain and release keyboard focus (eg. through pointer
 * button clicks).
 *
 * @param layer_panel_ptr
 * @param interactivity
 * @param zwlr_layer
 *
 * @return true on success.
 */
bool _wlmaker_layer_panel_apply_keyboard(
    wlmaker_layer_panel_t *layer_panel_ptr,
    enum zwlr_layer_surface_v1_keyboard_interactivity interactivity,
    enum zwlr_layer_shell_v1_layer zwlr_layer)
{
    switch (interactivity) {
    case ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE:
        break;

    case ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE:
        if (ZWLR_LAYER_SHELL_V1_LAYER_TOP != zwlr_layer &&
            ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY != zwlr_layer) {
            wl_resource_post_error(
                layer_panel_ptr->wlr_layer_surface_v1_ptr->resource,
                WL_DISPLAY_ERROR_IMPLEMENTATION,
                "Exclusive interactivity unsupported on layer %d", zwlr_layer);
            return false;
        }

        wlmtk_surface_set_activated(layer_panel_ptr->wlmtk_surface_ptr, true);
        break;

    case ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND:
    default:
        wl_resource_post_error(
            layer_panel_ptr->wlr_layer_surface_v1_ptr->resource,
            WL_DISPLAY_ERROR_IMPLEMENTATION,
            "Unsupported setting for keyboard interactivity: %d",
            interactivity);
        return false;
    }

    return true;
}

/* ------------------------------------------------------------------------- */
/** Updates the layer this panel is part of. Posts an error if invalid. */
bool _wlmaker_layer_panel_apply_layer(
    wlmaker_layer_panel_t *layer_panel_ptr,
    enum zwlr_layer_shell_v1_layer zwlr_layer)
{
    wlmtk_desktop_layer_t layer;
    switch (zwlr_layer) {
    case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND:
        layer = WLMTK_DESKTOP_LAYER_BACKGROUND;
        break;
    case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:
        layer = WLMTK_DESKTOP_LAYER_BOTTOM;
        break;
    case ZWLR_LAYER_SHELL_V1_LAYER_TOP:
        layer = WLMTK_DESKTOP_LAYER_TOP;
        break;
    case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:
        layer = WLMTK_DESKTOP_LAYER_OVERLAY;
        break;
    default:
        wl_resource_post_error(
            layer_panel_ptr->wlr_layer_surface_v1_ptr->resource,
            ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
            "Invalid value for for zwlr_layer value: %d",
            layer_panel_ptr->wlr_layer_surface_v1_ptr->pending.layer);
        return false;
    }

    // The Dock and the Clip's launchers: Their level, as set in their menu.
    if (layer_panel_ptr->is_dock || layer_panel_ptr->is_clip_launchers) {
        layer = wlmaker_clip_layer(layer_panel_ptr->server_ptr,
                                   layer_panel_ptr->is_dock);
    }
    wlmtk_layer_t *layer_ptr = wlmtk_desktop_get_layer(
        layer_panel_ptr->server_ptr->desktop_ptr, layer);

    wlmtk_layer_t *current_layer_ptr = wlmtk_panel_get_layer(
        &layer_panel_ptr->super_panel);
    if (layer_ptr == current_layer_ptr) return true;

    if (NULL != current_layer_ptr) {
        wlmtk_layer_remove_panel(
            current_layer_ptr, &layer_panel_ptr->super_panel);
    }

    if (NULL != layer_ptr) {
        wlmtk_layer_add_panel(
            layer_ptr,
            &layer_panel_ptr->super_panel,
            layer_panel_ptr->wlr_layer_surface_v1_ptr->output);
    }

    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::pointer_button. For the Dock and the
 * Clip's launchers (`wlmdock`), like on Window Maker:
 *
 * * Moving the pointer with the left button held on the Dock's main tile
 *   drags the Dock with all its icons. On a launcher, it drags the launcher
 *   on or off the docks.
 * * The right button opens the menu of the tile.
 * * A click (without moving) goes to the Dock, eg. to launch.
 */
bool _wlmaker_layer_panel_element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_layer_panel_t,
        super_panel.super_container.super_element);
    wlmaker_server_t *server_ptr = layer_panel_ptr->server_ptr;
    bool docklike = layer_panel_ptr->is_dock ||
        layer_panel_ptr->is_clip_launchers;

    if ((docklike || layer_panel_ptr->is_appicons) &&
        NULL != server_ptr->dock_fx_ptr) {
        wlmaker_dock_fx_balloon_leave(server_ptr->dock_fx_ptr, NULL);
        layer_panel_ptr->balloon_index = -1;
    }

    // A launcher being dragged: Dropped, when the button is released.
    if (NULL != layer_panel_ptr->tile_drag_ptr) {
        if (BTN_LEFT != button_event_ptr->button ||
            WLMTK_BUTTON_UP != button_event_ptr->type) return true;
        wlr_seat_pointer_notify_button(
            server_ptr->wlr_seat_ptr, button_event_ptr->time_msec,
            BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        wlmaker_tile_drag_t *tile_drag_ptr = layer_panel_ptr->tile_drag_ptr;
        layer_panel_ptr->tile_drag_ptr = NULL;
        _wlmaker_layer_panel_end_drag(layer_panel_ptr);
        if (tile_drag_ptr == server_ptr->tile_drag_ptr) {
            struct wlr_cursor *c = wlmim_wlr_cursor(
                server_ptr->input_manager_ptr);
            wlmaker_tile_drag_drop(tile_drag_ptr, c->x, c->y);
        }
        return true;
    }

    if (layer_panel_ptr->dragging) {
        if (BTN_LEFT != button_event_ptr->button ||
            WLMTK_BUTTON_UP != button_event_ptr->type) return true;
        // The seat tracks the button; there is no focused surface now.
        wlr_seat_pointer_notify_button(
            server_ptr->wlr_seat_ptr, button_event_ptr->time_msec,
            BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        _wlmaker_layer_panel_end_drag(layer_panel_ptr);

        struct wlr_cursor *c = wlmim_wlr_cursor(server_ptr->input_manager_ptr);
        wlmaker_clip_drag_drop(server_ptr, c->x, c->y);
        return true;
    }

    // The application icons: Handled here, as Window Maker's. The client
    // only draws them.
    if (layer_panel_ptr->is_appicons) {
        return _wlmaker_layer_panel_appicons_button(
            layer_panel_ptr, button_event_ptr);
    }

    // Window Maker: The middle button runs the launcher's PasteCommand.
    if (docklike && BTN_MIDDLE == button_event_ptr->button) {
        int index;
        if (_wlmaker_layer_panel_tile_at(
                layer_panel_ptr,
                element_ptr->last_pointer_motion_event.x,
                element_ptr->last_pointer_motion_event.y,
                &index, NULL, NULL)) {
            int launcher = _wlmaker_layer_panel_launcher_at(
                layer_panel_ptr, index);
            bspl_array_t *a = 0 <= launcher ? wlmaker_dock_launchers_load(
                server_ptr, layer_panel_ptr->is_dock ? "Dock" : "Clip") : NULL;
            bspl_dict_t *d = NULL;
            if (NULL != a && (size_t)launcher < bspl_array_size(a)) {
                d = bspl_dict_from_object(bspl_array_at(a, launcher));
            }
            const char *c = wlmaker_dock_launcher_value(d, "PasteCommand");
            bool has_paste = NULL != c && '\0' != *c;
            if (has_paste && WLMTK_BUTTON_DOWN == button_event_ptr->type) {
                wlmaker_dock_launchers_paste_command(server_ptr, d);
            }
            if (NULL != a) bspl_array_unref(a);
            if (has_paste) return true;
        }
    }

    // The right button opens the tile's menu. Not passed to the client.
    if (docklike && BTN_RIGHT == button_event_ptr->button) {
        if (WLMTK_BUTTON_DOWN == button_event_ptr->type) {
            int index;
            if (_wlmaker_layer_panel_tile_at(
                    layer_panel_ptr,
                    element_ptr->last_pointer_motion_event.x,
                    element_ptr->last_pointer_motion_event.y,
                    &index, NULL, NULL)) {
                // On the Dock, 0 is the main tile; launchers follow, with
                // the dock-apps among them.
                int launcher = _wlmaker_layer_panel_launcher_at(
                    layer_panel_ptr, index);
                if (-2 < launcher) {
                    wlmaker_dock_menu_open_launcher(
                        server_ptr, layer_panel_ptr->is_dock ?
                        WLMAKER_COLUMN_DOCK : WLMAKER_COLUMN_CLIP,
                        launcher);
                }
            }
        }
        return true;
    }

    if (layer_panel_ptr->drag_pending &&
        BTN_LEFT == button_event_ptr->button &&
        WLMTK_BUTTON_UP == button_event_ptr->type) {
        _wlmaker_layer_panel_end_drag(layer_panel_ptr);
    }

    // Window Maker: A double-click on the launcher of a running application
    // shows it. (`wlmdock` launches it, if not running.)
    if (docklike && BTN_LEFT == button_event_ptr->button &&
        WLMTK_BUTTON_CLICK == button_event_ptr->type) {
        _wlmaker_layer_panel_click(layer_panel_ptr, button_event_ptr);
    }

    // Plain panels keep the pointer while a button is held: Dragging an
    // on-screen keyboard by its title moves the pointer off the surface.
    bool plain = !docklike && !layer_panel_ptr->is_appicons;
    if (plain &&
        WLMTK_BUTTON_DOWN == button_event_ptr->type &&
        !layer_panel_ptr->implicit_grab &&
        NULL != element_ptr->parent_container_ptr) {
        layer_panel_ptr->implicit_grab = true;
        wlmtk_container_pointer_grab(
            element_ptr->parent_container_ptr, element_ptr);
    }

    bool rv = layer_panel_ptr->orig_element_vmt.pointer_button(
        element_ptr, button_event_ptr);

    if (layer_panel_ptr->implicit_grab &&
        WLMTK_BUTTON_UP == button_event_ptr->type &&
        0 == server_ptr->wlr_seat_ptr->pointer_state.button_count) {
        layer_panel_ptr->implicit_grab = false;
        if (NULL != element_ptr->parent_container_ptr) {
            wlmtk_container_pointer_grab_release(
                element_ptr->parent_container_ptr, element_ptr);
        }
    }

    if (docklike &&
        BTN_LEFT == button_event_ptr->button &&
        WLMTK_BUTTON_DOWN == button_event_ptr->type &&
        NULL != element_ptr->parent_container_ptr &&
        NULL != server_ptr->input_manager_ptr) {
        struct wlr_cursor *c = wlmim_wlr_cursor(server_ptr->input_manager_ptr);
        layer_panel_ptr->drag_pending = true;
        layer_panel_ptr->dragging = false;
        layer_panel_ptr->drag_start_x = c->x;
        layer_panel_ptr->drag_start_y = c->y;
        if (!_wlmaker_layer_panel_tile_at(
                layer_panel_ptr,
                element_ptr->last_pointer_motion_event.x,
                element_ptr->last_pointer_motion_event.y,
                &layer_panel_ptr->press_index,
                &layer_panel_ptr->press_tile_x,
                &layer_panel_ptr->press_tile_y)) {
            layer_panel_ptr->press_index = -1;
        }
        wlmtk_container_pointer_grab(
            element_ptr->parent_container_ptr, element_ptr);
    }
    return rv;
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::pointer_accepts_motion. Beyond the
 * threshold with the button held, the Dock (from its main tile) or the
 * launcher is dragged: The Dock (client) loses the pointer, so the release
 * does not launch anything. Shows the balloons of the launchers.
 */
bool _wlmaker_layer_panel_element_pointer_accepts_motion(
    wlmtk_element_t *element_ptr,
    wlmtk_pointer_motion_event_t *motion_event_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_layer_panel_t,
        super_panel.super_container.super_element);
    wlmaker_server_t *server_ptr = layer_panel_ptr->server_ptr;

    // Implicit grab, off the panel: The motion goes to the surface that has
    // the pointer (surface-local coordinates may be negative or beyond its
    // size), without the panel losing the pointer focus.
    if (layer_panel_ptr->implicit_grab) {
        struct wlr_box box = wlmtk_element_get_dimensions_box(element_ptr);
        if (!wlr_box_contains_point(&box, motion_event_ptr->x,
                                    motion_event_ptr->y)) {
            struct wlr_seat *wlr_seat_ptr = server_ptr->wlr_seat_ptr;
            if (NULL != wlr_seat_ptr->pointer_state.focused_surface) {
                wlr_seat_pointer_notify_motion(
                    wlr_seat_ptr, motion_event_ptr->time_msec,
                    motion_event_ptr->x - box.x,
                    motion_event_ptr->y - box.y);
            }
            return true;
        }
    }

    if (NULL != layer_panel_ptr->tile_drag_ptr) {
        if (layer_panel_ptr->tile_drag_ptr == server_ptr->tile_drag_ptr) {
            struct wlr_cursor *c = wlmim_wlr_cursor(
                server_ptr->input_manager_ptr);
            wlmaker_tile_drag_motion(layer_panel_ptr->tile_drag_ptr,
                                     c->x, c->y);
        }
        return true;
    }

    if (layer_panel_ptr->drag_pending && !layer_panel_ptr->dragging) {
        struct wlr_cursor *c = wlmim_wlr_cursor(
            server_ptr->input_manager_ptr);
        double dx = c->x - layer_panel_ptr->drag_start_x;
        double dy = c->y - layer_panel_ptr->drag_start_y;
        if (dx * dx + dy * dy >= _wlmaker_layer_panel_drag_threshold *
            _wlmaker_layer_panel_drag_threshold) {
            bool launcher = layer_panel_ptr->is_appicons ?
                0 <= layer_panel_ptr->press_index :
                0 <= _wlmaker_layer_panel_launcher_at(
                    layer_panel_ptr, layer_panel_ptr->press_index);
            if (launcher && layer_panel_ptr->is_appicons) {
                _wlmaker_layer_panel_start_appicon_drag(
                    layer_panel_ptr, c->x, c->y);
                if (NULL == layer_panel_ptr->tile_drag_ptr) {
                    _wlmaker_layer_panel_end_drag(layer_panel_ptr);
                }
            } else if (launcher) {
                _wlmaker_layer_panel_start_tile_drag(
                    layer_panel_ptr, c->x, c->y);
                if (NULL == layer_panel_ptr->tile_drag_ptr) {
                    _wlmaker_layer_panel_end_drag(layer_panel_ptr);
                }
            } else if (layer_panel_ptr->is_dock) {
                layer_panel_ptr->dragging = true;
                wlmaker_clip_drag_start(
                    server_ptr, true, layer_panel_ptr->drag_start_x,
                    layer_panel_ptr->drag_start_y);
            } else {
                _wlmaker_layer_panel_end_drag(layer_panel_ptr);
            }
            if (NULL != layer_panel_ptr->tile_drag_ptr ||
                layer_panel_ptr->dragging) {
                wlr_seat_pointer_notify_clear_focus(server_ptr->wlr_seat_ptr);
            }
        }
    }
    if (layer_panel_ptr->dragging) {
        struct wlr_cursor *c = wlmim_wlr_cursor(server_ptr->input_manager_ptr);
        wlmaker_clip_drag_motion(server_ptr, c->x, c->y);
        return true;
    }
    if (NULL != layer_panel_ptr->tile_drag_ptr) return true;

    // The room `wlmdock` leaves for a dock-app among the launchers: The
    // pointer goes to the dock-app there.
    int index;
    if ((layer_panel_ptr->is_dock || layer_panel_ptr->is_clip_launchers) &&
        !layer_panel_ptr->drag_pending &&
        _wlmaker_layer_panel_tile_at(
            layer_panel_ptr, motion_event_ptr->x, motion_event_ptr->y,
            &index, NULL, NULL) &&
        -2 == _wlmaker_layer_panel_launcher_at(layer_panel_ptr, index)) {
        if (NULL != server_ptr->dock_fx_ptr) {
            wlmaker_dock_fx_balloon_leave(server_ptr->dock_fx_ptr,
                                          layer_panel_ptr);
        }
        layer_panel_ptr->balloon_index = -1;
        return false;
    }

    bool rv = layer_panel_ptr->orig_element_vmt.pointer_accepts_motion(
        element_ptr, motion_event_ptr);
    if (rv && (layer_panel_ptr->is_dock ||
               layer_panel_ptr->is_clip_launchers)) {
        wlmaker_clip_dock_hovered(server_ptr, layer_panel_ptr->is_dock);
    }
    if ((layer_panel_ptr->is_dock || layer_panel_ptr->is_clip_launchers ||
         layer_panel_ptr->is_appicons) &&
        !layer_panel_ptr->drag_pending) {
        _wlmaker_layer_panel_balloon(
            layer_panel_ptr, motion_event_ptr->x, motion_event_ptr->y);
    }
    if (layer_panel_ptr->is_dock) {
        // Window Maker's Autoexpand: A drawer opens on its tile.
        int index, launcher = -1;
        if (_wlmaker_layer_panel_tile_at(
                layer_panel_ptr, motion_event_ptr->x, motion_event_ptr->y,
                &index, NULL, NULL)) {
            launcher = _wlmaker_layer_panel_launcher_at(layer_panel_ptr, index);
        }
        if (0 > launcher ||
            NULL == wlmaker_clip_drawer_at(server_ptr, launcher)) {
            launcher = -1;
        }
        _wlmaker_layer_panel_hover_drawer(layer_panel_ptr, launcher);
    }
    return rv;
}

/* ------------------------------------------------------------------------- */
/** Implements @ref wlmtk_element_vmt_t::pointer_grab_cancel. Ends a drag. */
void _wlmaker_layer_panel_element_pointer_grab_cancel(
    wlmtk_element_t *element_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_layer_panel_t,
        super_panel.super_container.super_element);
    layer_panel_ptr->drag_pending = false;
    if (layer_panel_ptr->dragging) {
        layer_panel_ptr->dragging = false;
        wlmaker_clip_drag_cancel(layer_panel_ptr->server_ptr);
    }
    layer_panel_ptr->implicit_grab = false;
    if (NULL != layer_panel_ptr->tile_drag_ptr &&
        layer_panel_ptr->tile_drag_ptr ==
        layer_panel_ptr->server_ptr->tile_drag_ptr) {
        wlmaker_tile_drag_cancel(layer_panel_ptr->tile_drag_ptr);
    }
    layer_panel_ptr->tile_drag_ptr = NULL;
    layer_panel_ptr->orig_element_vmt.pointer_grab_cancel(element_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * @return The launcher at tile `index` of the Dock or the Clip's launchers
 *     (as from @ref _wlmaker_layer_panel_tile_at): Its index among the
 *     launchers; -1 for the Dock's main tile; -2 for the room `wlmdock`
 *     leaves for a dock-app there (launchers and dock-apps share the column).
 */
static int _wlmaker_layer_panel_launcher_at(
    wlmaker_layer_panel_t *layer_panel_ptr,
    int index)
{
    if (layer_panel_ptr->is_dock) {
        if (0 == index) return -1;
        --index;
    }
    if (0 > index) return -2;
    wlmaker_dock_column_t column;
    if (!wlmaker_clip_column(layer_panel_ptr->server_ptr,
                             layer_panel_ptr->is_dock, &column)) return index;
    // On the Clip's grid, the index is the launcher's.
    if (column.grid) return index < (int)column.launchers ? index : -2;
    size_t i;
    if (wlmaker_dock_column_dockapp_at(&column, index, &i) ||
        i >= column.launchers) return -2;
    return i;
}

/* ------------------------------------------------------------------------- */
/**
 * Finds the tile at `x`, `y` (panel coordinates) of the Dock or the Clip's
 * launchers, counted from the anchor: On the Dock, 0 is its main tile.
 */
bool _wlmaker_layer_panel_tile_at(
    wlmaker_layer_panel_t *layer_panel_ptr,
    double x,
    double y,
    int *index_ptr,
    int *tile_x_ptr,
    int *tile_y_ptr)
{
    wlmaker_dock_column_t column;
    if (!wlmaker_clip_column(layer_panel_ptr->server_ptr,
                             layer_panel_ptr->is_dock, &column)) return false;
    struct wlr_box b = wlmtk_element_get_dimensions_box(
        wlmtk_panel_element(&layer_panel_ptr->super_panel));
    if (column.grid) {
        // The Clip's launchers, in their cells of the grid. Elsewhere on the
        // surface (a dock-app's cell, or none): The pointer goes through.
        struct wlr_box pb;
        if (!wlmaker_layer_panel_get_box(layer_panel_ptr, &pb)) return false;
        int tx = 0, ty = 0;
        size_t i = wlmaker_clip_grid_icon_at_point(
            layer_panel_ptr->server_ptr, pb.x + (x - b.x), pb.y + (y - b.y),
            &tx, &ty);
        *index_ptr = (SIZE_MAX != i && i < column.launchers) ? (int)i : -3;
        if (NULL != tile_x_ptr) *tile_x_ptr = tx;
        if (NULL != tile_y_ptr) *tile_y_ptr = ty;
        return true;
    }
    int index = wlmaker_dock_tile_index_at(
        column.place, b.width, b.height, x - b.x, y - b.y, column.pitch);
    if (0 > index) return false;
    *index_ptr = index;
    // Position within the tile: Its offset from the anchor.
    int d = index * column.pitch;
    int tx = x - b.x, ty = y - b.y;
    switch (column.place.anchor) {
    case WLR_EDGE_TOP: ty -= d; break;
    case WLR_EDGE_BOTTOM: ty -= b.height - d - column.size; break;
    case WLR_EDGE_LEFT: tx -= d; break;
    case WLR_EDGE_RIGHT: tx -= b.width - d - column.size; break;
    default: break;
    }
    if (NULL != tile_x_ptr) *tile_x_ptr = tx;
    if (NULL != tile_y_ptr) *tile_y_ptr = ty;
    return true;
}

/* ------------------------------------------------------------------------- */
/** A click on a launcher: Shows its application, if double-clicked. */
void _wlmaker_layer_panel_click(
    wlmaker_layer_panel_t *layer_panel_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    wlmaker_server_t *server_ptr = layer_panel_ptr->server_ptr;
    wlmtk_element_t *e = wlmtk_panel_element(&layer_panel_ptr->super_panel);
    int index;
    if (!_wlmaker_layer_panel_tile_at(layer_panel_ptr,
                                      e->last_pointer_motion_event.x,
                                      e->last_pointer_motion_event.y,
                                      &index, NULL, NULL)) return;
    bool double_click = _wlmaker_layer_panel_double_click(
        layer_panel_ptr, index, button_event_ptr->time_msec);
    int launcher = _wlmaker_layer_panel_launcher_at(layer_panel_ptr, index);

    // Window Maker: A drawer opens, or closes, as a launcher would launch.
    wlmaker_drawer_t *drawer_ptr = layer_panel_ptr->is_dock ?
        wlmaker_clip_drawer_at(server_ptr, launcher) : NULL;
    if (NULL != drawer_ptr) {
        const char *v = bspl_dict_get_string_value(
            server_ptr->config_dict_ptr, "SingleClickLaunch");
        bool single = NULL != v &&
            (0 == strcasecmp(v, "Yes") || 0 == strcasecmp(v, "True"));
        if (single || double_click) {
            wlmaker_drawer_set_collapsed(
                drawer_ptr, !wlmaker_drawer_collapsed(drawer_ptr));
            layer_panel_ptr->last_click_msec = 0;
        }
        return;
    }
    if (!double_click) return;
    if (0 > launcher) return;
    bspl_array_t *a = wlmaker_dock_launchers_load(
        server_ptr, layer_panel_ptr->is_dock ? "Dock" : "Clip");
    if (NULL == a) return;
    if ((size_t)launcher < bspl_array_size(a)) {
        const char *app_id_ptr = wlmaker_dock_launcher_value(
            bspl_dict_from_object(bspl_array_at(a, launcher)), "AppID");
        if (0 < wlmaker_dock_app_windows(server_ptr, app_id_ptr, NULL)) {
            wlmaker_dock_app_activate(server_ptr, app_id_ptr);
        }
    }
    bspl_array_unref(a);
}

/* ------------------------------------------------------------------------- */
/** Starts dragging the launcher the button was pressed on. */
void _wlmaker_layer_panel_start_tile_drag(
    wlmaker_layer_panel_t *layer_panel_ptr,
    double x,
    double y)
{
    wlmaker_server_t *server_ptr = layer_panel_ptr->server_ptr;
    bool dock = layer_panel_ptr->is_dock;
    int index = _wlmaker_layer_panel_launcher_at(
        layer_panel_ptr, layer_panel_ptr->press_index);
    if (0 > index) return;
    bspl_array_t *a = wlmaker_dock_launchers_load(
        server_ptr, dock ? "Dock" : "Clip");
    if (NULL == a) return;
    bspl_dict_t *dict_ptr = NULL;
    if ((size_t)index < bspl_array_size(a)) {
        dict_ptr = bspl_dict_from_object(bspl_array_at(a, index));
    }
    if (NULL == dict_ptr) {
        bspl_array_unref(a);
        return;
    }
    char *icon_ptr = wlmaker_dock_launcher_icon_path(
        server_ptr->files_ptr, wlmaker_dock_launcher_value(dict_ptr, "Icon"));
    struct wlr_buffer *image_ptr = wlmaker_dock_tile_buffer(
        &server_ptr->style_ptr->tile, icon_ptr, NULL);
    if (NULL != icon_ptr) free(icon_ptr);
    if (NULL == image_ptr) {
        bspl_array_unref(a);
        return;
    }
    // A drawer's tile stays on the Dock, unless empty.
    wlmaker_drawer_t *drawer_ptr = dock ?
        wlmaker_clip_drawer_at(server_ptr, index) : NULL;
    wlmaker_tile_drag_source_t source = {
        .kind = WLMAKER_TILE_DRAG_LAUNCHER,
        .column = dock ? WLMAKER_COLUMN_DOCK : WLMAKER_COLUMN_CLIP,
        .drawer = NULL != drawer_ptr,
        .index = index,
        .image_ptr = image_ptr,
        .grab_x = layer_panel_ptr->press_tile_x,
        .grab_y = layer_panel_ptr->press_tile_y,
        .running = 0 < wlmaker_dock_app_windows(
            server_ptr, wlmaker_dock_launcher_value(dict_ptr, "AppID"), NULL),
        .locked = wlmaker_dock_launcher_flag(dict_ptr, "Lock") ||
        (NULL != drawer_ptr && !wlmaker_drawer_empty(drawer_ptr)) };
    if (NULL != drawer_ptr) wlmaker_drawer_set_collapsed(drawer_ptr, true);
    layer_panel_ptr->tile_drag_ptr = wlmaker_tile_drag_start(
        server_ptr, &source, x, y);
    wlr_buffer_drop(image_ptr);
    bspl_array_unref(a);
}

/* ------------------------------------------------------------------------- */
/**
 * Finds the application icon at `x`, `y` (panel coordinates): A row of
 * square tiles from the left, as high as the panel.
 */
bool _wlmaker_layer_panel_appicon_at(
    wlmaker_layer_panel_t *layer_panel_ptr,
    double x,
    double y,
    int *index_ptr,
    int *tile_x_ptr,
    int *tile_y_ptr)
{
    struct wlr_box b = wlmtk_element_get_dimensions_box(
        wlmtk_panel_element(&layer_panel_ptr->super_panel));
    int tx = x - b.x, ty = y - b.y;
    if (0 >= b.height || 0 > tx || 0 > ty || tx >= b.width ||
        ty >= b.height) return false;
    *index_ptr = tx / b.height;
    if (NULL != tile_x_ptr) *tile_x_ptr = tx - *index_ptr * b.height;
    if (NULL != tile_y_ptr) *tile_y_ptr = ty;
    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * @return Whether a click on tile `index` at `time_msec` is the second of a
 *     double-click (within the `Mouse.DoubleClickTime` of the config).
 */
bool _wlmaker_layer_panel_double_click(
    wlmaker_layer_panel_t *layer_panel_ptr,
    int index,
    uint32_t time_msec)
{
    wlmaker_server_t *server_ptr = layer_panel_ptr->server_ptr;
    uint64_t msec = 0;
    const char *msec_ptr = bspl_dict_get_string_value(
        bspl_dict_get_dict(server_ptr->config_dict_ptr, "Mouse"),
        "DoubleClickTime");
    if (NULL == msec_ptr || !bs_strconvert_uint64(msec_ptr, &msec, 10) ||
        0 == msec) msec = 300;
    uint32_t t = time_msec;
    bool double_click = 0 != layer_panel_ptr->last_click_msec &&
        index == layer_panel_ptr->last_click_index &&
        t - layer_panel_ptr->last_click_msec <= msec;
    layer_panel_ptr->last_click_msec = double_click ? 0 : (t ? t : 1);
    layer_panel_ptr->last_click_index = index;
    return double_click;
}

/* ------------------------------------------------------------------------- */
/** @return The keyboard modifiers held (WLR_MODIFIER_*). */
uint32_t _wlmaker_layer_panel_modifiers(wlmaker_server_t *server_ptr)
{
    struct wlr_keyboard *kb_ptr = NULL != server_ptr->wlr_seat_ptr ?
        wlr_seat_get_keyboard(server_ptr->wlr_seat_ptr) : NULL;
    return NULL != kb_ptr ? wlr_keyboard_get_modifiers(kb_ptr) : 0;
}

/* ------------------------------------------------------------------------- */
/**
 * A button on the application icons, as Window Maker's appIconMouseDown:
 * The right button opens the icon's menu, the middle one launches the
 * application again, a double-click unhides it. Held, the left button drags
 * the icon to the docks. Not passed to the client.
 */
bool _wlmaker_layer_panel_appicons_button(
    wlmaker_layer_panel_t *layer_panel_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    wlmaker_server_t *server_ptr = layer_panel_ptr->server_ptr;
    wlmtk_element_t *element_ptr = wlmtk_panel_element(
        &layer_panel_ptr->super_panel);
    int index = -1, tx = 0, ty = 0;
    bool on_tile = _wlmaker_layer_panel_appicon_at(
        layer_panel_ptr,
        element_ptr->last_pointer_motion_event.x,
        element_ptr->last_pointer_motion_event.y,
        &index, &tx, &ty);

    if (BTN_RIGHT == button_event_ptr->button ||
        BTN_MIDDLE == button_event_ptr->button) {
        if (WLMTK_BUTTON_DOWN != button_event_ptr->type || !on_tile) {
            return true;
        }
        bspl_array_t *a = wlmaker_appicons_load(NULL);
        bspl_dict_t *entry_ptr = wlmaker_appicons_at(a, index);
        if (BTN_RIGHT == button_event_ptr->button) {
            wlmaker_appicons_open_menu(server_ptr, entry_ptr);
        } else {
            wlmaker_appicons_launch(server_ptr, entry_ptr);
        }
        if (NULL != a) bspl_array_unref(a);
        return true;
    }
    if (BTN_LEFT != button_event_ptr->button) return true;

    switch (button_event_ptr->type) {
    case WLMTK_BUTTON_DOWN:
        if (NULL == element_ptr->parent_container_ptr ||
            NULL == server_ptr->input_manager_ptr) break;
        struct wlr_cursor *c = wlmim_wlr_cursor(server_ptr->input_manager_ptr);
        layer_panel_ptr->drag_pending = true;
        layer_panel_ptr->dragging = false;
        layer_panel_ptr->drag_start_x = c->x;
        layer_panel_ptr->drag_start_y = c->y;
        layer_panel_ptr->press_index = on_tile ? index : -1;
        layer_panel_ptr->press_tile_x = tx;
        layer_panel_ptr->press_tile_y = ty;
        wlmtk_container_pointer_grab(
            element_ptr->parent_container_ptr, element_ptr);
        break;
    case WLMTK_BUTTON_UP:
        if (layer_panel_ptr->drag_pending) {
            _wlmaker_layer_panel_end_drag(layer_panel_ptr);
        }
        break;
    case WLMTK_BUTTON_CLICK:
        if (!on_tile || !_wlmaker_layer_panel_double_click(
                layer_panel_ptr, index, button_event_ptr->time_msec)) break;
        bspl_array_t *a = wlmaker_appicons_load(NULL);
        wlmaker_appicons_double_click(
            server_ptr, wlmaker_appicons_at(a, index),
            _wlmaker_layer_panel_modifiers(server_ptr));
        if (NULL != a) bspl_array_unref(a);
        break;
    default:
        break;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Starts dragging the application icon the button was pressed on, as
 * Window Maker's wHandleAppIconMove: To the Dock, the Clip or a drawer,
 * where it becomes a launcher.
 */
void _wlmaker_layer_panel_start_appicon_drag(
    wlmaker_layer_panel_t *layer_panel_ptr,
    double x,
    double y)
{
    wlmaker_server_t *server_ptr = layer_panel_ptr->server_ptr;
    bspl_array_t *a = wlmaker_appicons_load(NULL);
    bspl_dict_t *launcher_ptr = wlmaker_appicons_launcher(
        server_ptr, wlmaker_appicons_at(a, layer_panel_ptr->press_index));
    if (NULL != a) bspl_array_unref(a);
    if (NULL == launcher_ptr) {
        bs_log(BS_INFO, "Appicon %d: Nothing to launch, not docked.",
               layer_panel_ptr->press_index);
        return;
    }
    char *icon_ptr = wlmaker_dock_launcher_icon_path(
        server_ptr->files_ptr,
        wlmaker_dock_launcher_value(launcher_ptr, "Icon"));
    struct wlr_buffer *image_ptr = wlmaker_dock_tile_buffer(
        &server_ptr->style_ptr->tile, icon_ptr, NULL);
    if (NULL != icon_ptr) free(icon_ptr);
    if (NULL == image_ptr) {
        bspl_dict_unref(launcher_ptr);
        return;
    }
    // The tile is drawn at the compositor's size: Where it was grabbed.
    struct wlr_box b = wlmtk_element_get_dimensions_box(
        wlmtk_panel_element(&layer_panel_ptr->super_panel));
    int size = server_ptr->style_ptr->tile.size;
    int grab_x = layer_panel_ptr->press_tile_x, grab_y =
        layer_panel_ptr->press_tile_y;
    if (0 < b.height && size != b.height) {
        grab_x = grab_x * size / b.height;
        grab_y = grab_y * size / b.height;
    }
    wlmaker_tile_drag_source_t source = {
        .kind = WLMAKER_TILE_DRAG_LAUNCHER,
        .column = WLMAKER_COLUMN_NONE,
        .image_ptr = image_ptr,
        .grab_x = grab_x,
        .grab_y = grab_y,
        .launcher_ptr = launcher_ptr };
    layer_panel_ptr->tile_drag_ptr = wlmaker_tile_drag_start(
        server_ptr, &source, x, y);
    wlr_buffer_drop(image_ptr);
    bspl_dict_unref(launcher_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Shows the balloon of the launcher at `x`, `y` (panel coordinates), like
 * Window Maker's for docked icons. None for the Dock's main tile.
 */
void _wlmaker_layer_panel_balloon(
    wlmaker_layer_panel_t *layer_panel_ptr,
    double x,
    double y)
{
    wlmaker_server_t *server_ptr = layer_panel_ptr->server_ptr;
    if (NULL == server_ptr->dock_fx_ptr) return;
    int index, tx, ty;
    bool dock = layer_panel_ptr->is_dock;
    bool found = layer_panel_ptr->is_appicons ?
        _wlmaker_layer_panel_appicon_at(layer_panel_ptr, x, y,
                                        &index, &tx, &ty) :
        _wlmaker_layer_panel_tile_at(layer_panel_ptr, x, y,
                                     &index, &tx, &ty);
    int launcher = (found && !layer_panel_ptr->is_appicons) ?
        _wlmaker_layer_panel_launcher_at(layer_panel_ptr, index) : index;
    if (!found || 0 > launcher) {
        wlmaker_dock_fx_balloon_leave(server_ptr->dock_fx_ptr, layer_panel_ptr);
        layer_panel_ptr->balloon_index = -1;
        return;
    }
    // Still the same tile: Its balloon is already shown, or pending.
    if (index == layer_panel_ptr->balloon_index) return;
    layer_panel_ptr->balloon_index = index;
    index = launcher;
    char *text_ptr = NULL;
    if (layer_panel_ptr->is_appicons) {
        // Window Maker's appicons: The application's name.
        bspl_array_t *a = wlmaker_appicons_load(NULL);
        const char *n_ptr = wlmaker_dock_launcher_value(
            wlmaker_appicons_at(a, index), "Name");
        if (NULL != n_ptr && '\0' != *n_ptr) text_ptr = logged_strdup(n_ptr);
        if (NULL != a) bspl_array_unref(a);
    } else {
        bspl_array_t *a = wlmaker_dock_launchers_load(
            server_ptr, dock ? "Dock" : "Clip");
        if (NULL != a && (size_t)index < bspl_array_size(a)) {
            text_ptr = wlmaker_dock_launcher_balloon_text(
                bspl_dict_from_object(bspl_array_at(a, index)));
        }
        if (NULL != a) bspl_array_unref(a);
    }

    struct wlr_box box;
    struct wlr_box area = {};
    if (NULL != text_ptr &&
        wlmaker_layer_panel_get_box(layer_panel_ptr, &box)) {
        int size = server_ptr->style_ptr->tile.size;
        box = (struct wlr_box){
            .x = box.x + (int)x - tx - (int)wlmtk_element_get_dimensions_box(
                wlmtk_panel_element(&layer_panel_ptr->super_panel)).x,
            .y = box.y + (int)y - ty - (int)wlmtk_element_get_dimensions_box(
                wlmtk_panel_element(&layer_panel_ptr->super_panel)).y,
            .width = size, .height = size - 2 };
        struct wlr_output *wlr_output_ptr = wlr_output_layout_output_at(
            server_ptr->wlr_output_layout_ptr,
            box.x + box.width / 2, box.y + box.height / 2);
        if (NULL != wlr_output_ptr) {
            wlr_output_layout_get_box(server_ptr->wlr_output_layout_ptr,
                                      wlr_output_ptr, &area);
        }
        wlmaker_dock_fx_balloon_enter(server_ptr->dock_fx_ptr,
                                      layer_panel_ptr, text_ptr, &box, &area);
    } else {
        wlmaker_dock_fx_balloon_leave(server_ptr->dock_fx_ptr, layer_panel_ptr);
    }
    if (NULL != text_ptr) free(text_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * The pointer is on the Dock's launcher `index`, if a drawer (else -1): The
 * drawer it was on before may close; the one it is on now opens.
 */
void _wlmaker_layer_panel_hover_drawer(
    wlmaker_layer_panel_t *layer_panel_ptr,
    int index)
{
    wlmaker_server_t *server_ptr = layer_panel_ptr->server_ptr;
    if (index != layer_panel_ptr->hover_drawer &&
        0 <= layer_panel_ptr->hover_drawer && NULL != server_ptr->clip_ptr) {
        wlmaker_drawer_t *d_ptr = wlmaker_clip_drawer_at(
            server_ptr, layer_panel_ptr->hover_drawer);
        if (NULL != d_ptr) wlmaker_drawer_left(d_ptr);
    }
    layer_panel_ptr->hover_drawer = index;
    if (0 > index || NULL == server_ptr->clip_ptr) return;
    wlmaker_drawer_t *d_ptr = wlmaker_clip_drawer_at(server_ptr, index);
    if (NULL != d_ptr) wlmaker_drawer_hovered(d_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_element_events_t::pointer_leave: Hides the balloon. */
void _wlmaker_layer_panel_handle_pointer_leave(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_layer_panel_t, pointer_leave_listener);
    if (layer_panel_ptr->is_dock || layer_panel_ptr->is_clip_launchers) {
        wlmaker_clip_dock_left(layer_panel_ptr->server_ptr,
                               layer_panel_ptr->is_dock);
    }
    _wlmaker_layer_panel_hover_drawer(layer_panel_ptr, -1);
    layer_panel_ptr->balloon_index = -1;
    if (NULL == layer_panel_ptr->server_ptr->dock_fx_ptr) return;
    wlmaker_dock_fx_balloon_leave(
        layer_panel_ptr->server_ptr->dock_fx_ptr, layer_panel_ptr);
}

/* ------------------------------------------------------------------------- */
/** Ends a (pending) drag of the Dock: Releases the pointer grab. */
void _wlmaker_layer_panel_end_drag(wlmaker_layer_panel_t *layer_panel_ptr)
{
    wlmtk_element_t *element_ptr = wlmtk_panel_element(
        &layer_panel_ptr->super_panel);
    layer_panel_ptr->drag_pending = false;
    layer_panel_ptr->dragging = false;
    if (NULL != element_ptr->parent_container_ptr) {
        wlmtk_container_pointer_grab_release(
            element_ptr->parent_container_ptr, element_ptr);
    }
    // The surface's own grab, from the button press: The release went to
    // the drag, never to the surface. Left, it kept the pointer on the panel
    // (any motion "accepted"), so the next click anywhere went to this
    // panel while the seat's focus was elsewhere.
    if (NULL != layer_panel_ptr->super_panel.super_container.
        pointer_grab_element_ptr) {
        layer_panel_ptr->orig_element_vmt.pointer_grab_cancel(element_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Translates the surface's state to the panel's positioning. For the Dock and
 * the Clip's launchers: From where the compositor has the Dock, or the Clip.
 */
wlmtk_panel_positioning_t _wlmaker_layer_panel_positioning(
    wlmaker_layer_panel_t *layer_panel_ptr,
    const struct wlr_layer_surface_v1_state *state_ptr)
{
    wlmtk_panel_positioning_t pos = {
        .anchor = state_ptr->anchor,
        .desired_width = state_ptr->desired_width,
        .desired_height = state_ptr->desired_height,

        .margin_left = state_ptr->margin.left,
        .margin_top = state_ptr->margin.top,
        .margin_right = state_ptr->margin.right,
        .margin_bottom = state_ptr->margin.bottom,

        .exclusive_zone = state_ptr->exclusive_zone,
        .exclusive_edge = state_ptr->exclusive_edge,
    };
    wlmaker_dock_place_t place;
    if ((!layer_panel_ptr->is_dock && !layer_panel_ptr->is_clip_launchers) ||
        !wlmaker_clip_get_place(
            layer_panel_ptr->server_ptr, layer_panel_ptr->is_dock, &place)) {
        return pos;
    }

    // The client's own distances (eg. that of the Clip's launchers from the
    // Clip), at its anchor and its edge.
    const int h = state_ptr->anchor & WLR_EDGE_LEFT ?
        state_ptr->margin.left : state_ptr->margin.right;
    const int v = state_ptr->anchor & WLR_EDGE_TOP ?
        state_ptr->margin.top : state_ptr->margin.bottom;
    bool vertical = wlmaker_dock_place_vertical(place);
    const int x = h + (vertical ? place.inset : place.offset);
    const int y = v + (vertical ? place.offset : place.inset);
    pos.anchor = wlmaker_dock_place_corner(place);
    pos.margin_left = pos.anchor & WLR_EDGE_LEFT ? x : 0;
    pos.margin_right = pos.anchor & WLR_EDGE_RIGHT ? x : 0;
    pos.margin_top = pos.anchor & WLR_EDGE_TOP ? y : 0;
    pos.margin_bottom = pos.anchor & WLR_EDGE_BOTTOM ? y : 0;
    if (0 != pos.exclusive_edge) pos.exclusive_edge = place.edge;
    if (0 < place.inset) pos.exclusive_zone = -1;
    return pos;
}

/* ------------------------------------------------------------------------- */
/** Implements wlmtk_panel_vmt_t::request_size. */
uint32_t _wlmaker_layer_panel_request_size(
    wlmtk_panel_t *panel_ptr,
    int width,
    int height)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        panel_ptr, wlmaker_layer_panel_t, super_panel);
    struct wlr_layer_surface_v1 *ls_ptr =
        layer_panel_ptr->wlr_layer_surface_v1_ptr;

    // Only a new size gets a configure. The desktop's layout, at each output
    // frame, requests the size of every panel: Re-sending the same size
    // makes the client commit, which needs another frame, and so on. That
    // was an endless configure/commit loop for the Dock and the Clip's
    // launchers (wlmdock), even when nothing changed. The size last sent is
    // that of the newest unacknowledged configure, or the acknowledged one.
    // wlroots forgets both when the surface unmaps: It gets a configure again.
    if (!wl_list_empty(&ls_ptr->configure_list)) {
        struct wlr_layer_surface_v1_configure *c_ptr = wl_container_of(
            ls_ptr->configure_list.prev, c_ptr, link);
        if (c_ptr->width == (uint32_t)width &&
            c_ptr->height == (uint32_t)height) return c_ptr->serial;
    } else if (ls_ptr->configured &&
               ls_ptr->pending.actual_width == (uint32_t)width &&
               ls_ptr->pending.actual_height == (uint32_t)height) {
        return ls_ptr->pending.configure_serial;
    }

    return wlr_layer_surface_v1_configure(ls_ptr, width, height);
}

/* ------------------------------------------------------------------------- */
/**
 * Handler for the `commit` signal of `wlr_surface`.
 *
 * Updates positioning and layer of the panel, as required.
 *
 * @param listener_ptr
 * @param data_ptr
 */
void _wlmaker_layer_panel_handle_surface_commit(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_layer_panel_t, surface_commit_listener);

    struct wlr_layer_surface_v1_state *state_ptr =
        &layer_panel_ptr->wlr_layer_surface_v1_ptr->pending;

    // Sanity check 'exclusive edge' setting. If it's set.
    if (state_ptr->committed & WLR_LAYER_SURFACE_V1_STATE_EXCLUSIVE_EDGE &&
        state_ptr->exclusive_edge != (state_ptr->exclusive_edge &
                                      state_ptr->anchor)) {
        wl_resource_post_error(
            layer_panel_ptr->wlr_layer_surface_v1_ptr->resource,
            ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_EXCLUSIVE_EDGE,
            "Invalid exclusive edge 0x%"PRIx32" for anchor 0x%"PRIx32,
            state_ptr->exclusive_edge, state_ptr->anchor);
        return;
    }

    // Sanity check position and anchor values.
    if (!_wlmaker_layer_panel_size_valid(
            state_ptr->desired_width, state_ptr->desired_height,
            state_ptr->anchor)) {
        bs_log(BS_WARNING, "Layer panel %p: Invalid size %d x %d for anchor "
               "0x%"PRIx32, layer_panel_ptr, state_ptr->desired_width,
               state_ptr->desired_height, state_ptr->anchor);
        wl_resource_post_error(
            layer_panel_ptr->wlr_layer_surface_v1_ptr->resource,
            ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
            "Invalid size %d x %d for anchor 0x%"PRIx32,
            state_ptr->desired_width, state_ptr->desired_height,
            state_ptr->anchor);
        return;
    }

    wlmtk_panel_positioning_t pos = _wlmaker_layer_panel_positioning(
        layer_panel_ptr, state_ptr);

    wlmtk_panel_commit(
        &layer_panel_ptr->super_panel,
        state_ptr->configure_serial,
        &pos);

    // Updates keyboard and layer values. Ignore failures here.
    _wlmaker_layer_panel_apply_layer(
        layer_panel_ptr,
        state_ptr->layer);
    _wlmaker_layer_panel_apply_keyboard(
        layer_panel_ptr,
        state_ptr->keyboard_interactive,
        state_ptr->layer);

    // The Dock's dock-apps follow the Dock.
    if (layer_panel_ptr->is_dock) {
        wlmaker_clip_dock_surface_changed(layer_panel_ptr->server_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Handler for the `map` signal of `wlmtk_surface_t`: Maps the panel to layer.
 *
 * @param listener_ptr
 * @param data_ptr
 */
void _wlmaker_layer_panel_handle_surface_map(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_layer_panel_t, surface_map_listener);

    wlmtk_element_set_visible(
        wlmtk_panel_element(&layer_panel_ptr->super_panel), true);
    // The exclusive zone only counts for visible panels: recompute the
    // usable area now (it was computed at configure time, before the map).
    wlmtk_layer_output_t *layer_output_ptr = wlmtk_panel_get_layer_output(
        &layer_panel_ptr->super_panel);
    if (NULL != layer_output_ptr) {
        wlmtk_layer_output_reconfigure(layer_output_ptr);
    }
    if (layer_panel_ptr->is_dock) {
        wlmaker_clip_dock_surface_changed(layer_panel_ptr->server_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Handler for the `unmap` signal of `wlmtk_surface_t`: Unmaps the panel.
 *
 * @param listener_ptr
 * @param data_ptr
 */
void _wlmaker_layer_panel_handle_surface_unmap(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_layer_panel_t, surface_unmap_listener);

    wlmtk_element_set_visible(
        wlmtk_panel_element(&layer_panel_ptr->super_panel), false);
    // The exclusive zone only counts for visible panels: recompute the
    // usable area now (it was computed at configure time, before the map).
    wlmtk_layer_output_t *layer_output_ptr = wlmtk_panel_get_layer_output(
        &layer_panel_ptr->super_panel);
    if (NULL != layer_output_ptr) {
        wlmtk_layer_output_reconfigure(layer_output_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Handler for the `destroy` signal of the `wlr_layer_surface_v1`: Destroys
 * the panel.
 *
 * @param listener_ptr
 * @param data_ptr
 */
void _wlmaker_layer_panel_handle_destroy(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_layer_panel_t, destroy_listener);

    layer_panel_ptr->wlr_layer_surface_v1_ptr = NULL;
    _wlmaker_layer_panel_destroy(layer_panel_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Handler for the `new_popup` signal of the `wlr_layer_surface_v1`: Creates
 * a new popup for this panel.
 *
 * @param listener_ptr
 * @param data_ptr            Points to the new `struct wlr_xdg_popup`.
 */
void _wlmaker_layer_panel_handle_new_popup(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmaker_layer_panel_t *layer_panel_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_layer_panel_t, new_popup_listener);
    struct wlr_xdg_popup *wlr_xdg_popup_ptr = data_ptr;

    wlmaker_xdg_popup_t *popup_ptr = wlmaker_xdg_popup_create(
        wlr_xdg_popup_ptr,
        layer_panel_ptr->server_ptr->wlr_seat_ptr,
        layer_panel_ptr->server_ptr->wlr_output_layout_ptr);
    if (NULL == popup_ptr) {
        wl_resource_post_error(
            wlr_xdg_popup_ptr->resource,
            WL_DISPLAY_ERROR_NO_MEMORY,
            "Failed wlmtk_xdg_popup2_create.");
        return;
    }

    wlmtk_container_add_element(
        &layer_panel_ptr->super_panel.popup_container,
        wlmaker_xdg_popup_element(popup_ptr));
}

/* == Unit tests =========================================================== */

static void test_create_destroy(bs_test_t *test_ptr);
static void test_size_valid(bs_test_t *test_ptr);

/** Unit test cases. */
static const bs_test_case_t wlmaker_layer_panel_test_cases[] = {
    { false, "create_destroy", test_create_destroy },
    { true, "size_valid", test_size_valid },
    BS_TEST_CASE_SENTINEL()
};

const bs_test_set_t wlmaker_layer_panel_test_set = BS_TEST_SET(
    true, "layer_panel", wlmaker_layer_panel_test_cases);

/* ------------------------------------------------------------------------- */
/** Exercises creation and teardown. */
void test_create_destroy(bs_test_t *test_ptr)
{
    struct wlr_layer_surface_v1 wlr_layer_surface_v1 = {};
    wlmaker_server_t server = {};

    wlmtk_surface_t *surface_ptr = wlmtk_surface_create(NULL, NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, surface_ptr);

    wl_signal_init(&wlr_layer_surface_v1.events.destroy);
    wl_signal_init(&wlr_layer_surface_v1.events.new_popup);

    wlmaker_layer_panel_t *layer_panel_ptr =
        _wlmaker_layer_panel_create_from_surface(
            &wlr_layer_surface_v1,
            &server,
            surface_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, layer_panel_ptr);

    wl_signal_emit(&wlr_layer_surface_v1.events.destroy, NULL);
}

/* ------------------------------------------------------------------------- */
/** Size 0 needs anchors on both sides. */
void test_size_valid(bs_test_t *test_ptr)
{
    const uint32_t l = WLR_EDGE_LEFT, r = WLR_EDGE_RIGHT;
    const uint32_t t = WLR_EDGE_TOP, b = WLR_EDGE_BOTTOM;
    BS_TEST_VERIFY_TRUE(test_ptr, _wlmaker_layer_panel_size_valid(10, 10, 0));
    BS_TEST_VERIFY_TRUE(test_ptr, _wlmaker_layer_panel_size_valid(
                            0, 48, b | l | r));
    BS_TEST_VERIFY_FALSE(test_ptr, _wlmaker_layer_panel_size_valid(
                             0, 48, b | l));
    BS_TEST_VERIFY_FALSE(test_ptr, _wlmaker_layer_panel_size_valid(0, 48, b));
    BS_TEST_VERIFY_TRUE(test_ptr, _wlmaker_layer_panel_size_valid(
                            64, 0, l | t | b));
    BS_TEST_VERIFY_FALSE(test_ptr, _wlmaker_layer_panel_size_valid(
                             64, 0, l | t));
    BS_TEST_VERIFY_FALSE(test_ptr, _wlmaker_layer_panel_size_valid(
                             0, 0, l | r | t));
}

/* == End of layer_panel.c ================================================== */
