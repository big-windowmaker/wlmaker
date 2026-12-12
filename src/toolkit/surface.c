/* ========================================================================= */
/**
 * @file surface.c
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

#include "surface.h"

#include <inttypes.h>

#include <libbase/libbase.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-protocol.h>
#include <wayland-util.h>
#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#undef WLR_USE_UNSTABLE

#include "element.h"
#include "container.h"
#include "gfxbuf.h"  // IWYU pragma: keep
#include "input.h"
#include "util.h"
#include "test.h"  // IWYU pragma: keep

/* == Declarations ========================================================= */

/** State of a `struct wlr_surface`, encapsuled for toolkit. */
struct _wlmtk_surface_t {
    /** Super class of the surface: An element. */
    wlmtk_element_t           super_element;
    /** Virtual method table of the super element before extending it. */
    wlmtk_element_vmt_t       orig_super_element_vmt;
    /** Seat. */
    struct wlr_seat           *wlr_seat_ptr;

    /** The `struct wlr_surface` wrapped. */
    struct wlr_surface        *wlr_surface_ptr;
    /** The `struct wlr_xdg_surface` wrapped. */
    struct wlr_xdg_surface        *wlr_xdg_surface_ptr;

    /** The scene API node displaying a surface and all it's sub-surfaces. */
    struct wlr_scene_tree     *wlr_scene_tree_ptr;
    /** Listener for the `destroy` signal of `wlr_scene_tree_ptr->node`. */
    struct wl_listener        wlr_scene_tree_node_destroy_listener;

    /** Committed width of the surface, in pixels. */
    int                       committed_width;
    /** Committed height of the surface, in pixels. */
    int                       committed_height;
    /** Whether an XDG surface is shown cropped to its window geometry. */
    bool                      clip_to_geometry;
    /** The parts of the surface shown, in surface coordinates (an X shape). */
    struct wlr_box            *shape_ptr;
    /** Number of rectangles at @ref shape_ptr. 0: The whole surface. */
    size_t                    shape_rects;
    /**
     * Copies of the surface below @ref wlr_scene_tree_ptr, one for each
     * rectangle of the shape after the first, each clipped to its own.
     */
    struct wlr_scene_tree     **shape_trees_ptr;
    /** Number of copies at @ref shape_trees_ptr. */
    size_t                    shape_trees;

    /** Listener for the `events.commit` signal of `wlr_surface`. */
    struct wl_listener        surface_commit_listener;
    /** Listener for the `map` signal of `wlr_surface`. */
    struct wl_listener        surface_map_listener;
    /** Listener for the `map` signal of `wlr_surface`. */
    struct wl_listener        surface_unmap_listener;

    /** Listener for @ref wlmtk_element_events_t::pointer_leave. */
    struct wl_listener        element_pointer_leave_listener;
    /** Listener for @ref wlmtk_element_events_t::pointer_motion. */
    struct wl_listener        element_pointer_motion_listener;

    /** Whether this surface is activated, ie. has keyboard focus. */
    bool                      activated;

    /**
     * A button was pressed on this surface, and not all buttons are up yet:
     * The implicit grab of `wl_pointer`. Until all buttons are released, the
     * pointer stays with the (sub)surface that got the press, also when it
     * moves beyond the surface, or over a surface that appears under it (a
     * notification, the Dock, another window). Without it, the client saw a
     * `leave` mid-drag and never the release: A drag in Inkscape broke off,
     * and GTK kept the button as held, ignoring the wheel until a new click.
     */
    bool                      pressed;
    /** Element-local minus surface-local position, taken at the press. */
    double                    press_dx;
    /** Element-local minus surface-local position, taken at the press. */
    double                    press_dy;
};

static bool _wlmtk_surface_init(
    wlmtk_surface_t *surface_ptr,
    struct wlr_surface *wlr_surface_ptr);
static bool _wlmtk_xdg_surface_init(
    wlmtk_surface_t *surface_ptr,
    struct wlr_xdg_surface *wlr_xdg_surface_ptr);
static void _wlmtk_surface_fini(wlmtk_surface_t *surface_ptr);

static void _wlmtk_surface_element_destroy(wlmtk_element_t *element_ptr);
static struct wlr_scene_node *_wlmtk_surface_element_create_scene_node(
    wlmtk_element_t *element_ptr,
    struct wlr_scene_tree *wlr_scene_tree_ptr);
static void _wlmtk_surface_element_get_dimensions(
    wlmtk_element_t *element_ptr,
    int *left_ptr,
    int *top_ptr,
    int *right_ptr,
    int *bottom_ptr);
static bool _wlmtk_surface_element_pointer_accepts_motion(
    wlmtk_element_t *element_ptr,
    wlmtk_pointer_motion_event_t *motion_event_ptr);
static bool _wlmtk_surface_element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr);
static bool _wlmtk_surface_element_pointer_axis(
    wlmtk_element_t *element_ptr,
    struct wlr_pointer_axis_event *wlr_pointer_axis_event_ptr);
static void _wlmtk_surface_element_pointer_grab_cancel(
    wlmtk_element_t *element_ptr);
static bool _wlmtk_surface_element_keyboard_event(
    wlmtk_element_t *element_ptr,
    struct wlr_keyboard_key_event *wlr_keyboard_key_event_ptr);

static void _wlmtk_surface_handle_wlr_scene_tree_node_destroy(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmtk_surface_handle_surface_commit(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmtk_surface_handle_surface_map(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmtk_surface_handle_surface_unmap(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmtk_surface_handle_element_pointer_leave(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmtk_surface_handle_element_pointer_motion(
    struct wl_listener *listener_ptr,
    void *data_ptr);

static bool _wlmtk_surface_clip_box(
    wlmtk_surface_t *surface_ptr,
    const struct wlr_box *shape_ptr,
    struct wlr_box *box_ptr,
    bool *away_ptr);
static void _wlmtk_surface_forget_shape_trees(
    wlmtk_surface_t *surface_ptr,
    bool destroy);
static void _wlmtk_surface_element_apply_clip(wlmtk_element_t *element_ptr);
static void _wlmtk_surface_commit_size(
    wlmtk_surface_t *surface_ptr,
    int width,
    int height);

/* == Data ================================================================= */

/** The surface holding the implicit grab, see @ref wlmtk_surface_t::pressed. */
static wlmtk_surface_t *_wlmtk_surface_pressed_ptr = NULL;

/** Method table for the element's virtual methods. */
static const wlmtk_element_vmt_t surface_element_vmt = {
    .destroy = _wlmtk_surface_element_destroy,
    .create_scene_node = _wlmtk_surface_element_create_scene_node,
    .get_dimensions = _wlmtk_surface_element_get_dimensions,
    .pointer_accepts_motion = _wlmtk_surface_element_pointer_accepts_motion,
    .pointer_button = _wlmtk_surface_element_pointer_button,
    .pointer_axis = _wlmtk_surface_element_pointer_axis,
    .pointer_grab_cancel = _wlmtk_surface_element_pointer_grab_cancel,
    .keyboard_event = _wlmtk_surface_element_keyboard_event,
    .apply_clip = _wlmtk_surface_element_apply_clip,
};

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmtk_surface_t *wlmtk_surface_create(
    struct wlr_surface *wlr_surface_ptr,
    struct wlr_seat *wlr_seat_ptr)
{
    wlmtk_surface_t *surface_ptr = logged_calloc(1, sizeof(wlmtk_surface_t));
    if (NULL == surface_ptr) return NULL;

    if (!_wlmtk_surface_init(surface_ptr, wlr_surface_ptr)) {
        wlmtk_surface_destroy(surface_ptr);
        return NULL;
    }
    surface_ptr->wlr_seat_ptr = wlr_seat_ptr;

    return surface_ptr;
}

/* ------------------------------------------------------------------------- */
wlmtk_surface_t *wlmtk_xdg_surface_create(
    struct wlr_xdg_surface *wlr_xdg_surface_ptr,
    struct wlr_seat *wlr_seat_ptr)
{
    wlmtk_surface_t *surface_ptr = logged_calloc(1, sizeof(wlmtk_surface_t));
    if (NULL == surface_ptr) return NULL;

    if (!_wlmtk_xdg_surface_init(surface_ptr, wlr_xdg_surface_ptr)) {
        wlmtk_surface_destroy(surface_ptr);
        return NULL;
    }
    surface_ptr->wlr_seat_ptr = wlr_seat_ptr;

    return surface_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_surface_destroy(wlmtk_surface_t *surface_ptr)
{
    _wlmtk_surface_fini(surface_ptr);
    free(surface_ptr);
}

/* ------------------------------------------------------------------------- */
wlmtk_element_t *wlmtk_surface_element(wlmtk_surface_t *surface_ptr)
{
    return &surface_ptr->super_element;
}

/* ------------------------------------------------------------------------- */
void wlmtk_surface_get_size(
    wlmtk_surface_t *surface_ptr,
    int *width_ptr,
    int *height_ptr)
{
    if (NULL != width_ptr) *width_ptr = surface_ptr->committed_width;
    if (NULL != height_ptr) *height_ptr = surface_ptr->committed_height;
}

/* ------------------------------------------------------------------------- */
void wlmtk_surface_set_activated(
    wlmtk_surface_t *surface_ptr,
    bool activated)
{
    if (surface_ptr->activated == activated) return;

    if (NULL != surface_ptr->wlr_seat_ptr) {
        struct wlr_keyboard *wlr_keyboard_ptr = wlr_seat_get_keyboard(
            surface_ptr->wlr_seat_ptr);
        if (activated) {
            // Sets keyboard focus also without a keyboard: The seat tracks
            // the focus, so that keys of a keyboard added later (hotplug,
            // virtual keyboard) go to this surface.
            wlr_seat_keyboard_notify_enter(
                surface_ptr->wlr_seat_ptr,
                surface_ptr->wlr_surface_ptr,
                NULL != wlr_keyboard_ptr ? wlr_keyboard_ptr->keycodes : NULL,
                NULL != wlr_keyboard_ptr ? wlr_keyboard_ptr->num_keycodes : 0,
                NULL != wlr_keyboard_ptr ? &wlr_keyboard_ptr->modifiers : NULL);
        } else if (surface_ptr->wlr_seat_ptr->keyboard_state.focused_surface ==
                   surface_ptr->wlr_surface_ptr) {
            wlr_seat_keyboard_clear_focus(surface_ptr->wlr_seat_ptr);
        }
    }

    if (NULL != surface_ptr->super_element.parent_container_ptr) {
        wlmtk_container_set_keyboard_focus_element(
            surface_ptr->super_element.parent_container_ptr,
            &surface_ptr->super_element,
            activated);
    }
    surface_ptr->activated = activated;
}

/* ------------------------------------------------------------------------- */
bool wlmtk_surface_is_activated(wlmtk_surface_t *surface_ptr)
{
    return surface_ptr->activated;
}

/* ------------------------------------------------------------------------- */
void wlmtk_surface_connect_map_listener_signal(
    wlmtk_surface_t *surface_ptr,
    struct wl_listener *listener_ptr,
    wl_notify_func_t handler)
{
    if (NULL == surface_ptr->wlr_surface_ptr) return;
    wlmtk_util_connect_listener_signal(
        &surface_ptr->wlr_surface_ptr->events.map,
        listener_ptr,
        handler);
}

/* ------------------------------------------------------------------------- */
void wlmtk_surface_connect_unmap_listener_signal(
    wlmtk_surface_t *surface_ptr,
    struct wl_listener *listener_ptr,
    wl_notify_func_t handler)
{
    if (NULL == surface_ptr->wlr_surface_ptr) return;
    wlmtk_util_connect_listener_signal(
        &surface_ptr->wlr_surface_ptr->events.unmap,
        listener_ptr,
        handler);
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/**
 * Initializes the surface.
 *
 * @param surface_ptr
 * @param wlr_surface_ptr
 *
 * @return true on success.
 */
bool _wlmtk_surface_init(
    wlmtk_surface_t *surface_ptr,
    struct wlr_surface *wlr_surface_ptr)
{
    BS_ASSERT(NULL != surface_ptr);
    *surface_ptr = (wlmtk_surface_t){};

    if (!wlmtk_element_init(&surface_ptr->super_element)) {
        _wlmtk_surface_fini(surface_ptr);
        return false;
    }
    surface_ptr->orig_super_element_vmt = wlmtk_element_extend(
        &surface_ptr->super_element, &surface_element_vmt);
    wlmtk_util_connect_listener_signal(
        &surface_ptr->super_element.events.pointer_leave,
        &surface_ptr->element_pointer_leave_listener,
        _wlmtk_surface_handle_element_pointer_leave);
    wlmtk_util_connect_listener_signal(
        &surface_ptr->super_element.events.pointer_motion,
        &surface_ptr->element_pointer_motion_listener,
        _wlmtk_surface_handle_element_pointer_motion);

    surface_ptr->wlr_surface_ptr = wlr_surface_ptr;
    if (NULL != surface_ptr->wlr_surface_ptr) {
        surface_ptr->wlr_surface_ptr->data = surface_ptr;
        wlmtk_util_connect_listener_signal(
            &wlr_surface_ptr->events.commit,
            &surface_ptr->surface_commit_listener,
            _wlmtk_surface_handle_surface_commit);
        wlmtk_util_connect_listener_signal(
            &wlr_surface_ptr->events.map,
            &surface_ptr->surface_map_listener,
            _wlmtk_surface_handle_surface_map);
        wlmtk_util_connect_listener_signal(
            &wlr_surface_ptr->events.unmap,
            &surface_ptr->surface_unmap_listener,
            _wlmtk_surface_handle_surface_unmap);
        surface_ptr->wlr_surface_ptr->data = surface_ptr;
    }

    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Initializes the surface, based off an XDG surface.
 *
 * TODO(kaeser@gubbe.ch): Merge with _wlmtk_surface_init.
 *
 * @param surface_ptr
 * @param wlr_xdg_surface_ptr
 *
 * @return true on success.
 */
bool _wlmtk_xdg_surface_init(
    wlmtk_surface_t *surface_ptr,
    struct wlr_xdg_surface *wlr_xdg_surface_ptr)
{
    BS_ASSERT(NULL != surface_ptr);
    *surface_ptr = (wlmtk_surface_t){};

    if (!wlmtk_element_init(&surface_ptr->super_element)) {
        _wlmtk_surface_fini(surface_ptr);
        return false;
    }
    surface_ptr->orig_super_element_vmt = wlmtk_element_extend(
        &surface_ptr->super_element, &surface_element_vmt);
    wlmtk_util_connect_listener_signal(
        &surface_ptr->super_element.events.pointer_leave,
        &surface_ptr->element_pointer_leave_listener,
        _wlmtk_surface_handle_element_pointer_leave);
    wlmtk_util_connect_listener_signal(
        &surface_ptr->super_element.events.pointer_motion,
        &surface_ptr->element_pointer_motion_listener,
        _wlmtk_surface_handle_element_pointer_motion);

    surface_ptr->wlr_xdg_surface_ptr = wlr_xdg_surface_ptr;
    surface_ptr->wlr_surface_ptr = wlr_xdg_surface_ptr->surface;
    if (NULL != surface_ptr->wlr_surface_ptr) {
        surface_ptr->wlr_surface_ptr->data = surface_ptr;
        wlmtk_util_connect_listener_signal(
            &surface_ptr->wlr_surface_ptr->events.commit,
            &surface_ptr->surface_commit_listener,
            _wlmtk_surface_handle_surface_commit);
        wlmtk_util_connect_listener_signal(
            &surface_ptr->wlr_surface_ptr->events.map,
            &surface_ptr->surface_map_listener,
            _wlmtk_surface_handle_surface_map);
        wlmtk_util_connect_listener_signal(
            &surface_ptr->wlr_surface_ptr->events.unmap,
            &surface_ptr->surface_unmap_listener,
            _wlmtk_surface_handle_surface_unmap);
        surface_ptr->wlr_surface_ptr->data = surface_ptr;
    }

    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Un-initializes the surface.
 *
 * @param surface_ptr
 */
void _wlmtk_surface_fini(wlmtk_surface_t *surface_ptr)
{
    if (_wlmtk_surface_pressed_ptr == surface_ptr) {
        _wlmtk_surface_pressed_ptr = NULL;
    }
    _wlmtk_surface_forget_shape_trees(surface_ptr, true);
    if (NULL != surface_ptr->shape_ptr) free(surface_ptr->shape_ptr);
    if (NULL != surface_ptr->wlr_scene_tree_ptr) {
        wlmtk_util_disconnect_listener(
            &surface_ptr->wlr_scene_tree_node_destroy_listener);
    }

    if (NULL != surface_ptr->wlr_surface_ptr) {
        surface_ptr->wlr_surface_ptr->data = NULL;
        surface_ptr->wlr_surface_ptr = NULL;
        wlmtk_util_disconnect_listener(&surface_ptr->surface_commit_listener);
        wlmtk_util_disconnect_listener(&surface_ptr->surface_map_listener);
        wlmtk_util_disconnect_listener(&surface_ptr->surface_unmap_listener);
    }

    wlmtk_util_disconnect_listener(
        &surface_ptr->element_pointer_motion_listener);
    wlmtk_util_disconnect_listener(
        &surface_ptr->element_pointer_leave_listener);
    wlmtk_element_fini(&surface_ptr->super_element);
    *surface_ptr = (wlmtk_surface_t){};
}

/* ------------------------------------------------------------------------- */
/** Implements @ref wlmtk_element_vmt_t::destroy. Calls the dtor. */
void _wlmtk_surface_element_destroy(wlmtk_element_t *element_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_surface_t, super_element);
    wlmtk_surface_destroy(surface_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::create_scene_node. Creates the node.
 *
 * @param element_ptr
 * @param wlr_scene_tree_ptr
 *
 * @return The scene graph API node of the node displaying the surface and all
 *     of it's sub-surfaces. Or NULL on error.
 */
struct wlr_scene_node *_wlmtk_surface_element_create_scene_node(
    wlmtk_element_t *element_ptr,
    struct wlr_scene_tree *wlr_scene_tree_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_surface_t, super_element);
    BS_ASSERT(NULL == surface_ptr->wlr_scene_tree_ptr);

    if (NULL != surface_ptr->wlr_xdg_surface_ptr) {
        surface_ptr->wlr_scene_tree_ptr = wlr_scene_xdg_surface_create(
            wlr_scene_tree_ptr, surface_ptr->wlr_xdg_surface_ptr);
    } else {
        surface_ptr->wlr_scene_tree_ptr = wlr_scene_subsurface_tree_create(
            wlr_scene_tree_ptr, surface_ptr->wlr_surface_ptr);
    }
    if (NULL == surface_ptr->wlr_scene_tree_ptr) return NULL;

    wlmtk_util_connect_listener_signal(
        &surface_ptr->wlr_scene_tree_ptr->node.events.destroy,
        &surface_ptr->wlr_scene_tree_node_destroy_listener,
        _wlmtk_surface_handle_wlr_scene_tree_node_destroy);
    return &surface_ptr->wlr_scene_tree_ptr->node;
}

/* ------------------------------------------------------------------------- */
/**
 * Implementation of the element's get_dimensions method: Return dimensions.
 *
 * @param element_ptr
 * @param left_ptr            Leftmost position. May be NULL.
 * @param top_ptr             Topmost position. May be NULL.
 * @param right_ptr           Rightmost position. Ma be NULL.
 * @param bottom_ptr          Bottommost position. May be NULL.
 */
void _wlmtk_surface_element_get_dimensions(
    wlmtk_element_t *element_ptr,
    int *left_ptr,
    int *top_ptr,
    int *right_ptr,
    int *bottom_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_surface_t, super_element);

    if (NULL != left_ptr) *left_ptr = 0;
    if (NULL != top_ptr) *top_ptr = 0;
    if (NULL != right_ptr) *right_ptr = surface_ptr->committed_width;
    if (NULL != bottom_ptr) *bottom_ptr = surface_ptr->committed_height;
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::pointer_accepts_motion.
 *
 * @param element_ptr
 * @param motion_event_ptr
 *
 * @return true if there is a surface (or sub-surface) at the given coordinates
 * that will accept the pointer's movement.
 */
bool _wlmtk_surface_element_pointer_accepts_motion(
    wlmtk_element_t *element_ptr,
    wlmtk_pointer_motion_event_t *motion_event_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_surface_t, super_element);

    if (NULL == surface_ptr->super_element.wlr_scene_node_ptr) return false;
    // Implicit grab: The pointer stays here until all buttons are up.
    if (surface_ptr->pressed) return true;

    // Get the layout local coordinates of the node, so we can adjust the
    // node-local (x, y) for the `wlr_scene_node_at` call.
    int lx, ly;
    if (!wlr_scene_node_coords(
            surface_ptr->super_element.wlr_scene_node_ptr, &lx, &ly)) {
        return false;
    }
    // Get the node below the cursor. Return if there's no buffer node.
    double node_x, node_y;
    struct wlr_scene_node *wlr_scene_node_ptr = wlr_scene_node_at(
        surface_ptr->super_element.wlr_scene_node_ptr,
        motion_event_ptr->x + lx,
        motion_event_ptr->y + ly,
        &node_x,
        &node_y);

    return (NULL != wlr_scene_node_ptr &&
            WLR_SCENE_NODE_BUFFER == wlr_scene_node_ptr->type);
}

/* ------------------------------------------------------------------------- */
/**
 * Passes pointer button event further to the focused surface, if any.
 *
 * The actual passing is handled by `wlr_seat`. Here we just verify that the
 * currently-focused surface (or sub-surface) is part of this surface.
 *
 * @param element_ptr
 * @param button_event_ptr
 *
 * @return Whether the button event was consumed.
 */
bool _wlmtk_surface_element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_surface_t, super_element);

    // Complain if the surface isn't part of our responsibility.
    struct wlr_surface *focused_wlr_surface_ptr =
        surface_ptr->wlr_seat_ptr->pointer_state.focused_surface;
    if (NULL == focused_wlr_surface_ptr) return false;
    // TODO(kaeser@gubbe.ch): Dragging the pointer from an activated window
    // over to a non-activated window will trigger the condition here on the
    // WLMTK_BUTTON_UP event. Needs a test and fixing.
    // Additionally, this appears to trigger when creating a new XWL popup and
    // the UP event goes to the new surface. Also needs test & fixing.
    // The seat's pointer focus is another surface (eg. a dock-app's, whose
    // tile came under the pointer as the Dock changed): Not this surface's
    // button. It ended the session, from a click on the Dock.
    if (WLMTK_BUTTON_UP != button_event_ptr->type &&
        surface_ptr->wlr_surface_ptr !=
        wlr_surface_get_root_surface(focused_wlr_surface_ptr)) {
        bs_log(BS_WARNING, "Surface %p: Button %"PRIu32" while the pointer "
               "focus is on surface %p. Not forwarded.",
               surface_ptr->wlr_surface_ptr, button_event_ptr->button,
               focused_wlr_surface_ptr);
        return false;
    }

    // We're only forwarding PRESSED & RELEASED events.
    if (WLMTK_BUTTON_DOWN == button_event_ptr->type ||
        WLMTK_BUTTON_UP == button_event_ptr->type) {
        enum wl_pointer_button_state state =
            (button_event_ptr->type == WLMTK_BUTTON_DOWN) ?
            WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED;
        wlr_seat_pointer_notify_button(
            surface_ptr->wlr_seat_ptr,
            button_event_ptr->time_msec,
            button_event_ptr->button,
            state);
    }

    // Implicit grab (see @ref wlmtk_surface_t::pressed). The seat counts the
    // buttons held on the focused surface.
    wlmtk_container_t *container_ptr = element_ptr->parent_container_ptr;
    struct wlr_seat *seat_ptr = surface_ptr->wlr_seat_ptr;
    if (NULL == container_ptr) return true;
    if (WLMTK_BUTTON_DOWN == button_event_ptr->type &&
        !surface_ptr->pressed &&
        0 < seat_ptr->pointer_state.button_count) {
        surface_ptr->pressed = true;
        _wlmtk_surface_pressed_ptr = surface_ptr;
        surface_ptr->press_dx = element_ptr->last_pointer_motion_event.x -
            seat_ptr->pointer_state.sx;
        surface_ptr->press_dy = element_ptr->last_pointer_motion_event.y -
            seat_ptr->pointer_state.sy;
        wlmtk_container_pointer_grab(container_ptr, element_ptr);
    } else if (WLMTK_BUTTON_UP == button_event_ptr->type &&
               surface_ptr->pressed &&
               0 == seat_ptr->pointer_state.button_count) {
        surface_ptr->pressed = false;
        _wlmtk_surface_pressed_ptr = NULL;
        // The pointer focus is computed again, from where the pointer is.
        wlmtk_container_pointer_grab_release(container_ptr, element_ptr);
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/** Implements @ref wlmtk_element_vmt_t::pointer_grab_cancel. */
void _wlmtk_surface_element_pointer_grab_cancel(wlmtk_element_t *element_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_surface_t, super_element);
    surface_ptr->pressed = false;
    if (_wlmtk_surface_pressed_ptr == surface_ptr) {
        _wlmtk_surface_pressed_ptr = NULL;
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Passes pointer axis events further to the focused surface, if any.
 *
 * The actual passing is handled by `wlr_seat`. Here we just verify that the
 * currently-focused surface (or sub-surface) is part of this surface.
 *
 * @param element_ptr
 * @param wlr_pointer_axis_event_ptr
 *
 * @return Whether the axis event was consumed.
 */
bool _wlmtk_surface_element_pointer_axis(
        wlmtk_element_t *element_ptr,
        struct wlr_pointer_axis_event *wlr_pointer_axis_event_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_surface_t, super_element);

    // Complain if the surface isn't part of our responsibility.
    struct wlr_surface *focused_wlr_surface_ptr =
        surface_ptr->wlr_seat_ptr->pointer_state.focused_surface;
    if (NULL == focused_wlr_surface_ptr) return false;

    wlr_seat_pointer_notify_axis(
        surface_ptr->wlr_seat_ptr,
        wlr_pointer_axis_event_ptr->time_msec,
        wlr_pointer_axis_event_ptr->orientation,
        wlr_pointer_axis_event_ptr->delta,
        wlr_pointer_axis_event_ptr->delta_discrete,
        wlr_pointer_axis_event_ptr->source
        , wlr_pointer_axis_event_ptr->relative_direction
        );
    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::keyboard_event. Handle keyboard events.
 *
 * Registers the surface as active, and forwards events there.
 *
 * @param element_ptr
 * @param wlr_keyboard_key_event_ptr
 *
 * @return true if the axis event was handled.
 */
bool _wlmtk_surface_element_keyboard_event(
    wlmtk_element_t *element_ptr,
    struct wlr_keyboard_key_event *wlr_keyboard_key_event_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_surface_t, super_element);

    if (!surface_ptr->activated) return false;

    // Guard clauses.
    if (NULL == surface_ptr->wlr_seat_ptr) return false;

    wlr_seat_keyboard_notify_key(
        surface_ptr->wlr_seat_ptr,
        wlr_keyboard_key_event_ptr->time_msec,
        wlr_keyboard_key_event_ptr->keycode,
        wlr_keyboard_key_event_ptr->state);
    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Handler for the `destroy` signal of `wlr_scene_tree_ptr->node`.
 *
 * We have this registered to clear out the extra pointer we're holding to
 * @ref wlmtk_surface_t::wlr_scene_tree_ptr. @ref wlmtk_element_t has a
 * separate destroy handler that will take care of actual cleanup.
 * */
void _wlmtk_surface_handle_wlr_scene_tree_node_destroy(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_surface_t, wlr_scene_tree_node_destroy_listener);
    // The copies of the shape are children: They go with it.
    _wlmtk_surface_forget_shape_trees(surface_ptr, false);
    surface_ptr->wlr_scene_tree_ptr = NULL;
    wlmtk_util_disconnect_listener(&surface_ptr->wlr_scene_tree_node_destroy_listener);
}

/* ------------------------------------------------------------------------- */
/** Handler for the `commit` signal of `wlr_surface`. */
void _wlmtk_surface_handle_surface_commit(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_surface_t, surface_commit_listener);

    // An XDG surface's size is its window geometry: Without the client's
    // shadows and resize margins (the scene tree is offset by the geometry).
    int width = surface_ptr->wlr_surface_ptr->current.width;
    int height = surface_ptr->wlr_surface_ptr->current.height;
    if (NULL != surface_ptr->wlr_xdg_surface_ptr &&
        0 < surface_ptr->wlr_xdg_surface_ptr->geometry.width &&
        0 < surface_ptr->wlr_xdg_surface_ptr->geometry.height) {
        width = surface_ptr->wlr_xdg_surface_ptr->geometry.width;
        height = surface_ptr->wlr_xdg_surface_ptr->geometry.height;
    }
    _wlmtk_surface_element_apply_clip(&surface_ptr->super_element);
    _wlmtk_surface_commit_size(surface_ptr, width, height);
}

/* ------------------------------------------------------------------------- */
/**
 * Computes the part of the surface to show: The XDG window geometry (if
 * requested), a rectangle of the shape, and the element's clip, all
 * intersected.
 *
 * @param surface_ptr
 * @param shape_ptr           A rectangle of the shape, or NULL.
 * @param box_ptr             The part, in surface coordinates.
 * @param away_ptr            Set when the clips leave nothing of the surface.
 *
 * @return Whether the surface is cropped to `box_ptr`.
 */
bool _wlmtk_surface_clip_box(
    wlmtk_surface_t *surface_ptr,
    const struct wlr_box *shape_ptr,
    struct wlr_box *box_ptr,
    bool *away_ptr)
{
    wlmtk_element_t *element_ptr = &surface_ptr->super_element;
    // The element's origin is the top left of the window geometry; the scene
    // clips relative to the surface.
    struct wlr_box geometry = {};
    if (NULL != surface_ptr->wlr_xdg_surface_ptr) {
        geometry = surface_ptr->wlr_xdg_surface_ptr->geometry;
    }
    bool crop = surface_ptr->clip_to_geometry && !wlr_box_empty(&geometry);
    *away_ptr = false;
    *box_ptr = geometry;
    if (NULL != shape_ptr) {
        *away_ptr = crop && !wlr_box_intersection(box_ptr, box_ptr, shape_ptr);
        if (!crop) *box_ptr = *shape_ptr;
        crop = true;
    }
    if (element_ptr->clipped && !wlr_box_empty(&element_ptr->clip)) {
        struct wlr_box clip = element_ptr->clip;
        clip.x += geometry.x;
        clip.y += geometry.y;
        // To the scene, an empty clip is none.
        *away_ptr = *away_ptr ||
            (crop && !wlr_box_intersection(box_ptr, box_ptr, &clip));
        if (!crop) *box_ptr = clip;
        crop = true;
    }
    return crop;
}

/* ------------------------------------------------------------------------- */
/**
 * Drops the copies of the surface that show the shape's further rectangles.
 *
 * @param surface_ptr
 * @param destroy             Destroys their scene nodes. False: They are
 *                            gone already, with @ref wlr_scene_tree_ptr.
 */
void _wlmtk_surface_forget_shape_trees(
    wlmtk_surface_t *surface_ptr,
    bool destroy)
{
    for (size_t i = 0; destroy && i < surface_ptr->shape_trees; ++i) {
        if (NULL != surface_ptr->shape_trees_ptr[i]) {
            wlr_scene_node_destroy(&surface_ptr->shape_trees_ptr[i]->node);
        }
    }
    if (NULL != surface_ptr->shape_trees_ptr) {
        free(surface_ptr->shape_trees_ptr);
        surface_ptr->shape_trees_ptr = NULL;
    }
    surface_ptr->shape_trees = 0;
}

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::apply_clip. Crops the surface and its
 * sub-surfaces as @ref _wlmtk_surface_clip_box computes, to the shape's first
 * rectangle, and each copy to one of the others.
 *
 * The copies are children of the surface's scene tree, so they move and hide
 * with it; clipping that tree also sets the clip of every subsurface tree
 * below it, so the copies get their own clip after it.
 *
 * @param element_ptr
 */
void _wlmtk_surface_element_apply_clip(wlmtk_element_t *element_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_surface_t, super_element);
    struct wlr_scene_tree *tree_ptr = surface_ptr->wlr_scene_tree_ptr;
    if (NULL == tree_ptr) return;

    struct wlr_box box;
    bool away;
    bool crop = _wlmtk_surface_clip_box(
        surface_ptr, surface_ptr->shape_ptr, &box, &away);
    wlmtk_element_set_clipped_away(element_ptr, away);
    wlr_scene_subsurface_tree_set_clip(&tree_ptr->node, crop ? &box : NULL);

    if (1 >= surface_ptr->shape_rects) return;
    if (NULL == surface_ptr->shape_trees_ptr) {
        surface_ptr->shape_trees_ptr = logged_calloc(
            surface_ptr->shape_rects - 1, sizeof(struct wlr_scene_tree *));
        if (NULL == surface_ptr->shape_trees_ptr) return;
        surface_ptr->shape_trees = surface_ptr->shape_rects - 1;
        for (size_t i = 0; i < surface_ptr->shape_trees; ++i) {
            surface_ptr->shape_trees_ptr[i] = wlr_scene_subsurface_tree_create(
                tree_ptr, surface_ptr->wlr_surface_ptr);
        }
    }
    for (size_t i = 0; i < surface_ptr->shape_trees; ++i) {
        struct wlr_scene_tree *copy_ptr = surface_ptr->shape_trees_ptr[i];
        if (NULL == copy_ptr) continue;
        bool copy_away;
        _wlmtk_surface_clip_box(
            surface_ptr, &surface_ptr->shape_ptr[i + 1], &box, &copy_away);
        // To the scene, an empty clip is none: Nothing to show, no copy.
        wlr_scene_node_set_enabled(&copy_ptr->node, !copy_away);
        wlr_scene_subsurface_tree_set_clip(&copy_ptr->node, &box);
    }
}

/* ------------------------------------------------------------------------- */
void wlmtk_surface_set_shape(wlmtk_surface_t *surface_ptr,
                             const struct wlr_box *rects_ptr,
                             size_t rects)
{
    _wlmtk_surface_forget_shape_trees(surface_ptr, true);
    if (NULL != surface_ptr->shape_ptr) {
        free(surface_ptr->shape_ptr);
        surface_ptr->shape_ptr = NULL;
    }
    surface_ptr->shape_rects = 0;
    if (NULL != rects_ptr && 0 < rects) {
        surface_ptr->shape_ptr = logged_calloc(rects, sizeof(struct wlr_box));
        if (NULL != surface_ptr->shape_ptr) {
            memcpy(surface_ptr->shape_ptr, rects_ptr,
                   rects * sizeof(struct wlr_box));
            surface_ptr->shape_rects = rects;
        }
    }
    _wlmtk_surface_element_apply_clip(&surface_ptr->super_element);
}

/* ------------------------------------------------------------------------- */
void wlmtk_surface_set_clip_to_geometry(wlmtk_surface_t *surface_ptr,
                                        bool clip)
{
    surface_ptr->clip_to_geometry = clip;
    _wlmtk_surface_element_apply_clip(&surface_ptr->super_element);
}

/* ------------------------------------------------------------------------- */
/**
 * Handles the `surface_map` signal: Makes the surface visible.
 *
 * @param listener_ptr
 * @param data_ptr
 */
void _wlmtk_surface_handle_surface_map(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_surface_t, surface_map_listener);
    wlmtk_element_set_visible(wlmtk_surface_element(surface_ptr), true);

    // A press opened a surface of the same client (a menu that GTK opens on
    // the press): It may take the pointer, so a press-drag-release picks its
    // item. A surface of another client (a notification) never does.
    wlmtk_surface_t *pressed_ptr = _wlmtk_surface_pressed_ptr;
    if (NULL != pressed_ptr && pressed_ptr != surface_ptr &&
        NULL != pressed_ptr->wlr_surface_ptr &&
        NULL != surface_ptr->wlr_surface_ptr &&
        wl_resource_get_client(pressed_ptr->wlr_surface_ptr->resource) ==
        wl_resource_get_client(surface_ptr->wlr_surface_ptr->resource)) {
        wlmtk_element_t *element_ptr = wlmtk_surface_element(pressed_ptr);
        pressed_ptr->pressed = false;
        _wlmtk_surface_pressed_ptr = NULL;
        if (NULL != element_ptr->parent_container_ptr) {
            wlmtk_container_pointer_grab_release(
                element_ptr->parent_container_ptr, element_ptr);
        }
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Handles the `surface_unmap` signal: Makes the surface invisible.
 *
 * @param listener_ptr
 * @param data_ptr
 */
void _wlmtk_surface_handle_surface_unmap(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_surface_t, surface_unmap_listener);
    wlmtk_element_set_visible( wlmtk_surface_element(surface_ptr), false);
}

/* ------------------------------------------------------------------------- */
/**
 * Handles pointer leave: If there's a WLR (sub)surface currently holding
 * focus, that will be cleared.
 *
 * @param listener_ptr
 * @param data_ptr
 */
void _wlmtk_surface_handle_element_pointer_leave(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_surface_t, element_pointer_leave_listener);

    // Guard clause.
    if (NULL == surface_ptr->wlr_seat_ptr) return;
    if (surface_ptr->pressed) return;

    // If the current surface's parent is our surface: clear it.
    struct wlr_surface *focused_wlr_surface_ptr =
        surface_ptr->wlr_seat_ptr->pointer_state.focused_surface;
    if (NULL != focused_wlr_surface_ptr &&
        wlr_surface_get_root_surface(focused_wlr_surface_ptr) ==
        surface_ptr->wlr_surface_ptr) {
        wlr_seat_pointer_clear_focus(surface_ptr->wlr_seat_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Handles pointer motion: Passes the motion events to client's surface(s).
 *
 * Identifies the surface (or sub-surface) at the given coordinates, and pass
 * on the motion event to that surface. If needed, will update the seat's
 * pointer focus.
 *
 * @param listener_ptr
 * @param data_ptr            Points to a @ref wlmtk_pointer_motion_event_t.
 */
void _wlmtk_surface_handle_element_pointer_motion(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmtk_surface_t *surface_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_surface_t, element_pointer_motion_listener);
    wlmtk_pointer_motion_event_t *motion_event_ptr = data_ptr;

    if (NULL == surface_ptr->super_element.wlr_scene_node_ptr) return;

    // Get the layout local coordinates of the node, so we can adjust the
    // node-local (x, y) for the `wlr_scene_node_at` call.
    int lx, ly;
    if (!wlr_scene_node_coords(
            surface_ptr->super_element.wlr_scene_node_ptr, &lx, &ly)) {
        return;
    }
    // Get the node below the cursor. Return if there's no buffer node.
    double node_x, node_y;
    struct wlr_scene_node *wlr_scene_node_ptr = wlr_scene_node_at(
        surface_ptr->super_element.wlr_scene_node_ptr,
        motion_event_ptr->x + lx,
        motion_event_ptr->y + ly,
        &node_x,
        &node_y);

    struct wlr_scene_surface *wlr_scene_surface_ptr = NULL;
    if (NULL != wlr_scene_node_ptr &&
        WLR_SCENE_NODE_BUFFER == wlr_scene_node_ptr->type) {
        wlr_scene_surface_ptr = wlr_scene_surface_try_from_buffer(
            wlr_scene_buffer_from_node(wlr_scene_node_ptr));
    }
    if (NULL == wlr_scene_surface_ptr) {
        // Implicit grab: Beyond the surface, the (sub)surface that got the
        // press keeps the pointer, at positions relative to it.
        if (surface_ptr->pressed && NULL != surface_ptr->wlr_seat_ptr &&
            NULL != surface_ptr->wlr_seat_ptr->pointer_state.focused_surface) {
            wlr_seat_pointer_notify_motion(
                surface_ptr->wlr_seat_ptr,
                motion_event_ptr->time_msec,
                motion_event_ptr->x - surface_ptr->press_dx,
                motion_event_ptr->y - surface_ptr->press_dy);
        }
        return;
    }

    BS_ASSERT(surface_ptr->wlr_surface_ptr ==
              wlr_surface_get_root_surface(wlr_scene_surface_ptr->surface));
    if (NULL != surface_ptr->wlr_seat_ptr) {
        wlr_seat_pointer_notify_enter(
            surface_ptr->wlr_seat_ptr,
            wlr_scene_surface_ptr->surface,
            node_x, node_y);
        wlr_seat_pointer_notify_motion(
            surface_ptr->wlr_seat_ptr,
            motion_event_ptr->time_msec,
            node_x, node_y);
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Surface commits a new size: Store the size, and update the parent's layout.
 *
 * @param surface_ptr
 * @param width
 * @param height
 */
void _wlmtk_surface_commit_size(
    wlmtk_surface_t *surface_ptr,
    int width,
    int height)
{
    if (surface_ptr->committed_width != width ||
        surface_ptr->committed_height != height) {
        surface_ptr->committed_width = width;
        surface_ptr->committed_height = height;
    }

    if (NULL != surface_ptr->super_element.parent_container_ptr) {
        wlmtk_container_invalidate_layout(
            surface_ptr->super_element.parent_container_ptr);
    }
}


/* == Unit tests =========================================================== */

static void test_create_destroy(bs_test_t *test_ptr);
static void test_dimensions(bs_test_t *test_ptr);
static void test_shape(bs_test_t *test_ptr);

/** Test cases */
static const bs_test_case_t _wlmtk_surface_test_cases[] = {
    { 1, "create_destroy", test_create_destroy },
    { 1, "dimensions", test_dimensions },
    { 1, "shape", test_shape },
    BS_TEST_CASE_SENTINEL()
};

const bs_test_set_t wlmtk_surface_test_set = BS_TEST_SET(
    true, "surface", _wlmtk_surface_test_cases);

/* ------------------------------------------------------------------------- */
/** Tests ctor and dtor. */
void test_create_destroy(bs_test_t *test_ptr)
{
    wlmtk_surface_t *surface_ptr = wlmtk_surface_create(NULL, NULL);
    BS_TEST_VERIFY_NEQ(test_ptr, NULL, surface_ptr);

    BS_TEST_VERIFY_EQ(
        test_ptr,
        &surface_ptr->super_element,
        wlmtk_surface_element(surface_ptr));

    wlmtk_surface_destroy(surface_ptr);
}

/* ------------------------------------------------------------------------- */
/** Verifies that dimensions from the surface propagate thorugh. */
void test_dimensions(bs_test_t *test_ptr)
{
    struct wlr_surface wlr_surface = {};
    wl_list_init(&wlr_surface.current.subsurfaces_below);
    wl_list_init(&wlr_surface.current.subsurfaces_above);
    wl_signal_init(&wlr_surface.events.commit);
    wl_signal_init(&wlr_surface.events.destroy);
    wl_signal_init(&wlr_surface.events.map);
    wl_signal_init(&wlr_surface.events.unmap);

    wlmtk_surface_t *s = wlmtk_surface_create(&wlr_surface, NULL);
    BS_TEST_VERIFY_NEQ(test_ptr, NULL, s);

    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 0, 0, 0,
        wlmtk_element_get_dimensions_box(wlmtk_surface_element(s)));

    wlr_surface.current.width = 640;
    wlr_surface.current.height = 480;
    wl_signal_emit(&wlr_surface.events.commit, NULL);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(
        test_ptr, 0, 0, 640, 480,
        wlmtk_element_get_dimensions_box(wlmtk_surface_element(s)));

    wlmtk_surface_destroy(s);
}

/* ------------------------------------------------------------------------- */
/** A shape crops a surface without XDG geometry, and meets the element clip. */
void test_shape(bs_test_t *test_ptr)
{
    wlmtk_surface_t *s = wlmtk_surface_create(NULL, NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, s);
    wlmtk_element_t *e = wlmtk_surface_element(s);
    struct wlr_box box;
    bool away;

    BS_TEST_VERIFY_FALSE(
        test_ptr, _wlmtk_surface_clip_box(s, s->shape_ptr, &box, &away));

    struct wlr_box shape = { .x = 4, .y = 4, .width = 56, .height = 56 };
    wlmtk_surface_set_shape(s, &shape, 1);
    BS_TEST_VERIFY_TRUE(
        test_ptr, _wlmtk_surface_clip_box(s, s->shape_ptr, &box, &away));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 4, 4, 56, 56, box);
    BS_TEST_VERIFY_FALSE(test_ptr, away);

    struct wlr_box clip = { .x = 0, .y = 0, .width = 30, .height = 64 };
    wlmtk_element_set_clip(e, &clip);
    BS_TEST_VERIFY_TRUE(
        test_ptr, _wlmtk_surface_clip_box(s, s->shape_ptr, &box, &away));
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 4, 4, 26, 56, box);
    BS_TEST_VERIFY_FALSE(test_ptr, away);

    clip = (struct wlr_box){ .x = 61, .y = 0, .width = 3, .height = 64 };
    wlmtk_element_set_clip(e, &clip);
    _wlmtk_surface_clip_box(s, s->shape_ptr, &box, &away);
    BS_TEST_VERIFY_TRUE(test_ptr, away);

    // Each further rectangle meets the element clip on its own.
    struct wlr_box rects[2] = {
        { .x = 0, .y = 0, .width = 10, .height = 10 },
        { .x = 50, .y = 0, .width = 14, .height = 64 } };
    wlmtk_surface_set_shape(s, rects, 2);
    BS_TEST_VERIFY_EQ(test_ptr, 2, s->shape_rects);
    _wlmtk_surface_clip_box(s, &s->shape_ptr[1], &box, &away);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 61, 0, 3, 64, box);
    BS_TEST_VERIFY_FALSE(test_ptr, away);
    _wlmtk_surface_clip_box(s, &s->shape_ptr[0], &box, &away);
    BS_TEST_VERIFY_TRUE(test_ptr, away);

    wlmtk_surface_set_shape(s, NULL, 0);
    BS_TEST_VERIFY_EQ(test_ptr, NULL, s->shape_ptr);
    wlmtk_element_set_clip(e, NULL);
    BS_TEST_VERIFY_FALSE(
        test_ptr, _wlmtk_surface_clip_box(s, s->shape_ptr, &box, &away));

    wlmtk_surface_destroy(s);
}

/* == End of surface.c ===================================================== */
