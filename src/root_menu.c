/* ========================================================================= */
/**
 * @file root_menu.c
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

#include "root_menu.h"

#include "clip.h"

#include <inttypes.h>
#include <libbase/libbase.h>
#include <libbase/plist.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wayland-server-core.h>
#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#undef WLR_USE_UNSTABLE

#include "../etc/root_menu.h"
#include "action.h"
#include "action_item.h"
#include "config.h"
#include "context_menu.h"
#include "i18n.h"
#include "input/manager.h"
#include "menu_scroll.h"
#include "util/subprocess_monitor.h"
#include "server.h"

struct wlm_util_subprocess;

/* == Declarations ========================================================= */

/** State of the root menu. */
struct _wlmaker_root_menu_t {
    /** Window. */
    wlmtk_window_t           *window_ptr;

    /** The root menu base instance. */
    wlmtk_menu_t              *menu_ptr;
    /** Listener for @ref wlmtk_menu_events_t::open_changed. */
    struct wl_listener        menu_open_changed_listener;
    /** Listener for @ref wlmtk_menu_events_t::request_close. */
    struct wl_listener        menu_request_close_listener;
    /** Listener for @ref wlmtk_menu_events_t::outside_press. */
    struct wl_listener        menu_outside_press_listener;

    /** Listener for @ref wlmtk_window_events_t::request_close. */
    struct wl_listener        window_request_close_listener;
    /** Listener for @ref wlmtk_window_events_t::set_activated. */
    struct wl_listener        window_set_activated_listener;

    /** Back-link to the server. */
    wlmaker_server_t          *server_ptr;
    /** Scrolls the menu at the edge of the output. */
    wlmaker_menu_scroll_t     *menu_scroll_ptr;
    /** Pinned (by dragging its title bar): Stays open after an action. */
    bool                      pinned;
    /** Style of the submenus' titles: That of the windows' title bar. */
    struct wlmtk_menu_style   *title_style_ptr;
    /** The submenus' titles (@ref _wlmaker_root_menu_title_t). */
    bs_dllist_t               titles;
    /** Torn-off submenus (@ref _wlmaker_root_menu_torn_t). */
    bs_dllist_t               torn;
    /** Listener for @ref wlmtk_menu_events_t::inside_press. */
    struct wl_listener        menu_inside_press_listener;
};

/**
 * The title of a submenu, as Window Maker draws it: Dragging it tears off a
 * copy of the submenu, pinned, with the close button.
 */
typedef struct {
    /** Node in @ref wlmaker_root_menu_t::titles. */
    bs_dllist_node_t          dlnode;
    /** Back-link. */
    wlmaker_root_menu_t       *root_menu_ptr;
    /** The title item (first of the submenu). */
    wlmtk_menu_item_t         *item_ptr;
    /** The submenu's definition, for the copy. */
    bspl_array_t              *array_ptr;
    /** Listener for the item's destroy event. */
    struct wl_listener        destroy_listener;
    /** The item element's original virtual methods. */
    wlmtk_element_vmt_t       orig_vmt;
} _wlmaker_root_menu_title_t;

/** A torn-off submenu: A pinned menu window of its own. */
typedef struct {
    /** Node in @ref wlmaker_root_menu_t::torn. */
    bs_dllist_node_t          dlnode;
    /** Back-link. */
    wlmaker_root_menu_t       *root_menu_ptr;
    /** The menu. */
    wlmtk_menu_t              *menu_ptr;
    /** Its window. */
    wlmtk_window_t            *window_ptr;
    /** Listener for the window's close button. */
    struct wl_listener        request_close_listener;
    /** Destroys it after the close button's handler returned. */
    struct wl_event_source    *idle_ptr;
} _wlmaker_root_menu_torn_t;

/** State of a menu generator, while waiting for subprocess to complete. */
typedef struct {
    /** Subprocess handle. */
    struct wlm_util_subprocess *subprocess_handle_ptr;
    /** Back-link to the server. */
    wlmaker_server_t          *server_ptr;
    /** The menu this generator is going to populate. */
    wlmtk_menu_t              *menu_ptr;
    /** Dynamic buffer to hold stdout while the process is running. */
    bs_dynbuf_t               *stdout_dynbuf_ptr;
    /** Listener for @ref wlmtk_menu_events_t::destroy. */
    struct wl_listener        menu_destroy_listener;
    /** The command, kept to run it again each time the menu opens. */
    char                      *command_ptr;
    /** Items before the generated ones (the title): kept when it runs again. */
    size_t                    fixed_items;
    /** Listener for @ref wlmtk_menu_events_t::open_changed, when it runs again. */
    struct wl_listener        menu_open_changed_listener;
} wlmaker_root_menu_generator_t;

static void _wlmaker_root_menu_handle_window_request_close(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_root_menu_handle_window_set_activated(
    struct wl_listener *listener_ptr,
    void *data_ptr);

static void _wlmaker_root_menu_handle_menu_open_changed(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static bool _wlmaker_root_menu_window_at_cursor(
    wlmaker_root_menu_t *root_menu_ptr);
static void _wlmaker_root_menu_update_title_style(
    wlmaker_root_menu_t *root_menu_ptr);
static bool _wlmaker_root_menu_add_title(
    wlmaker_root_menu_t *root_menu_ptr,
    wlmtk_menu_t *submenu_ptr,
    bspl_array_t *array_ptr);
static void _wlmaker_root_menu_handle_inside_press(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_root_menu_tear_off(
    _wlmaker_root_menu_title_t *title_ptr);
static void _wlmaker_root_menu_torn_destroy(_wlmaker_root_menu_torn_t *torn_ptr);

/** The root menu, for the titles' element handlers (there is one). */
static wlmaker_root_menu_t *_wlmaker_root_menu_instance = NULL;
static void _wlmaker_root_menu_handle_outside_press(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_root_menu_handle_request_close(
    struct wl_listener *listener_ptr,
    void *data_ptr);

static bool _wlmaker_root_menu_init_menu_from_array(
    wlmtk_menu_t *menu_ptr,
    bspl_array_t *array_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr,
    wlmaker_server_t *server_ptr);
static bool _wlmaker_root_menu_populate_menu_items_from_array(
    wlmtk_menu_t *menu_ptr,
    bspl_array_t *array_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr,
    wlmaker_server_t *server_ptr);
static bool _wlmaker_root_menu_populate_menu_items_from_file(
    wlmtk_menu_t *menu_ptr,
    const char *filename_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr,
    wlmaker_server_t *server_ptr);
static bool _wlmaker_root_menu_populate_menu_items_from_generator(
    wlmtk_menu_t *menu_ptr,
    const char *command_ptr,
    bool on_open,
    wlmaker_server_t *server_ptr);

static bool _wlmaker_root_menu_generator_start(
    wlmaker_root_menu_generator_t *generator_ptr,
    const char *command_ptr);
static void _wlmaker_root_menu_generator_handle_menu_open_changed(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_root_menu_generator_destroy(
    wlmaker_root_menu_generator_t *gen_menu_ptr);
static void _wlmaker_root_menu_generator_handle_menu_destroy(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_root_menu_generator_handle_terminated(
    void *userdata_ptr,
    struct wlm_util_subprocess *subprocess_handle_ptr,
    int state,
    int code);

static wlmtk_menu_item_t *_wlmaker_root_menu_create_item_from_array(
    bspl_array_t *item_array_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr,
    wlmaker_server_t *server_ptr);
static wlmtk_menu_item_t *_wlmaker_root_menu_create_disabled_item(
    wlmtk_menu_style_ref_t *style_ref_ptr,
    const char *fmt_ptr,
    ...) __ARG_PRINTF__(2, 3);

/* == Data ================================================================= */

/** Indicates to load the file specified in following argument. */
static const char *_wlmaker_root_menu_statement_include = "IncludePlistMenu";
/** How far above the menu a press counts as on its title bar, in pixels. */
static const double _wlmaker_root_menu_titlebar_reach = 32;

/**
 * Indicates to generate the menu using a shell command specified in the
 * following argument.
 */
static const char *_wlmaker_root_menu_statement_generate = "GeneratePlistMenu";
/**
 * As @ref _wlmaker_root_menu_statement_generate, and runs the command again
 * each time the menu opens (Window Maker's "||" pipe menus): for contents
 * that change during the session, such as recent files.
 */
static const char *_wlmaker_root_menu_statement_generate_on_open =
    "GeneratePlistMenuOnOpen";

/**
 * Unit test injector: struct wl_display that will be terminated when
 * subprocess terminates. Must be NULL when not for in unit tests.
 */
static struct wl_display      *_wlmaker_root_menu_test_wl_display_ptr = NULL;
/** Number of generators, used to terminate display in unit tests. */
static size_t                 _wlmaker_root_menu_generators = 0;

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmaker_root_menu_t *wlmaker_root_menu_create(
    wlmaker_server_t *server_ptr,
    const char *arg_root_menu_file_ptr,
    wlmtk_window_style_ref_t *window_style_ref_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr)
{
    bspl_array_t *root_menu_array_ptr = bspl_array_from_object(
        wlmaker_config_object_load(
            server_ptr->files_ptr,
            "root_menu",
            arg_root_menu_file_ptr,
            "RootMenu.plist",
            embedded_binary_root_menu_data,
            embedded_binary_root_menu_size));
    if (NULL == root_menu_array_ptr) return NULL;

    if (bspl_array_size(root_menu_array_ptr) <= 1) {
        bs_log(BS_ERROR, "Needs > 1 array element for menu definition.");
        return NULL;
    }
    if (BSPL_STRING != bspl_object_type(
            bspl_array_at(root_menu_array_ptr, 0))) {
        bs_log(BS_ERROR, "Array element [0] must be a string.");
        return NULL;
    }

    wlmaker_root_menu_t *root_menu_ptr = logged_calloc(
        1, sizeof(wlmaker_root_menu_t));
    if (NULL == root_menu_ptr) return NULL;
    root_menu_ptr->server_ptr = server_ptr;
    root_menu_ptr->server_ptr->root_menu_ptr = root_menu_ptr;
    _wlmaker_root_menu_instance = root_menu_ptr;
    _wlmaker_root_menu_update_title_style(root_menu_ptr);

    root_menu_ptr->menu_ptr = wlmtk_menu_create(menu_style_ref_ptr);
    if (NULL == root_menu_ptr->menu_ptr) {
        wlmaker_root_menu_destroy(root_menu_ptr);
        bspl_array_unref(root_menu_array_ptr);
        return NULL;
    }
    if (!_wlmaker_root_menu_init_menu_from_array(
            root_menu_ptr->menu_ptr,
            root_menu_array_ptr,
            menu_style_ref_ptr,
            server_ptr)) {
        bspl_array_unref(root_menu_array_ptr);
        return NULL;
    }

    wlmtk_util_connect_listener_signal(
        &wlmtk_menu_events(root_menu_ptr->menu_ptr)->open_changed,
        &root_menu_ptr->menu_open_changed_listener,
        _wlmaker_root_menu_handle_menu_open_changed);
    wlmtk_util_connect_listener_signal(
        &wlmtk_menu_events(root_menu_ptr->menu_ptr)->request_close,
        &root_menu_ptr->menu_request_close_listener,
        _wlmaker_root_menu_handle_request_close);
    wlmtk_util_connect_listener_signal(
        &wlmtk_menu_events(root_menu_ptr->menu_ptr)->outside_press,
        &root_menu_ptr->menu_outside_press_listener,
        _wlmaker_root_menu_handle_outside_press);
    wlmtk_util_connect_listener_signal(
        &wlmtk_menu_events(root_menu_ptr->menu_ptr)->inside_press,
        &root_menu_ptr->menu_inside_press_listener,
        _wlmaker_root_menu_handle_inside_press);

    root_menu_ptr->window_ptr = wlmtk_window_create(
        wlmtk_menu_element(root_menu_ptr->menu_ptr),
        window_style_ref_ptr,
        menu_style_ref_ptr);
    if (NULL == root_menu_ptr->window_ptr) {
        wlmaker_root_menu_destroy(root_menu_ptr);
        bspl_array_unref(root_menu_array_ptr);
        return NULL;
    }
    wlmtk_util_connect_listener_signal(
        &wlmtk_window_events(root_menu_ptr->window_ptr)->request_close,
        &root_menu_ptr->window_request_close_listener,
        _wlmaker_root_menu_handle_window_request_close);
    wlmtk_util_connect_listener_signal(
        &wlmtk_window_events(root_menu_ptr->window_ptr)->set_activated,
        &root_menu_ptr->window_set_activated_listener,
        _wlmaker_root_menu_handle_window_set_activated);

    wlmtk_window_set_title(
        root_menu_ptr->window_ptr,
        bspl_array_string_value_at(root_menu_array_ptr, 0));
    wlmtk_window_set_server_side_decorated(root_menu_ptr->window_ptr, true);

    root_menu_ptr->menu_scroll_ptr = wlmaker_menu_scroll_create(
        server_ptr, root_menu_ptr->window_ptr, root_menu_ptr->menu_ptr);
    if (NULL == root_menu_ptr->menu_scroll_ptr) {
        wlmaker_root_menu_destroy(root_menu_ptr);
        bspl_array_unref(root_menu_array_ptr);
        return NULL;
    }

    bspl_array_unref(root_menu_array_ptr);
    return root_menu_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmaker_root_menu_destroy(wlmaker_root_menu_t *root_menu_ptr)
{
    if (_wlmaker_root_menu_instance == root_menu_ptr) {
        _wlmaker_root_menu_instance = NULL;
    }
    while (NULL != root_menu_ptr->torn.head_ptr) {
        _wlmaker_root_menu_torn_destroy(BS_CONTAINER_OF(
            root_menu_ptr->torn.head_ptr, _wlmaker_root_menu_torn_t, dlnode));
    }
    if (NULL != root_menu_ptr->menu_scroll_ptr) {
        wlmaker_menu_scroll_destroy(root_menu_ptr->menu_scroll_ptr);
        root_menu_ptr->menu_scroll_ptr = NULL;
    }
    if (NULL != root_menu_ptr->server_ptr) {
        BS_ASSERT(root_menu_ptr->server_ptr->root_menu_ptr == root_menu_ptr);
        root_menu_ptr->server_ptr->root_menu_ptr = NULL;
        root_menu_ptr->server_ptr = NULL;;
    }

    if (NULL != root_menu_ptr->window_ptr) {
        // Unmap, in case it's not unmapped yet.
        wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(
            root_menu_ptr->window_ptr);
        if (NULL != workspace_ptr) {
            wlmtk_workspace_unmap_window(workspace_ptr,
                                          root_menu_ptr->window_ptr);
        }

        wlmtk_util_disconnect_listener(
            &root_menu_ptr->window_request_close_listener);
        wlmtk_util_disconnect_listener(
            &root_menu_ptr->window_set_activated_listener);

        wlmtk_window_destroy(root_menu_ptr->window_ptr);
        root_menu_ptr->window_ptr = NULL;
    }

    if (NULL != root_menu_ptr->menu_ptr) {
        wlmtk_util_disconnect_listener(
            &root_menu_ptr->menu_request_close_listener);
        wlmtk_util_disconnect_listener(
            &root_menu_ptr->menu_outside_press_listener);
        wlmtk_util_disconnect_listener(
            &root_menu_ptr->menu_inside_press_listener);
        wlmtk_util_disconnect_listener(
            &root_menu_ptr->menu_open_changed_listener);
        wlmtk_menu_destroy(root_menu_ptr->menu_ptr);
        root_menu_ptr->menu_ptr = NULL;
    }
    if (NULL != root_menu_ptr->title_style_ptr) {
        wlmtk_menu_style_ref_release(
            wlmtk_menu_style_to_ref(root_menu_ptr->title_style_ptr));
        root_menu_ptr->title_style_ptr = NULL;
    }
    free(root_menu_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmaker_root_menu_reload(
    wlmaker_server_t *server_ptr,
    const char *arg_root_menu_file_ptr)
{
    wlmaker_root_menu_t *old_ptr = server_ptr->root_menu_ptr;
    if (NULL != old_ptr &&
        NULL != wlmtk_window_get_workspace(old_ptr->window_ptr)) {
        bs_log(BS_WARNING, "Root menu is open, not reloading it.");
        return false;
    }

    // wlmaker_root_menu_create() registers the new menu with the server.
    server_ptr->root_menu_ptr = NULL;
    wlmaker_root_menu_t *new_ptr = wlmaker_root_menu_create(
        server_ptr,
        arg_root_menu_file_ptr,
        wlmtk_window_style_to_ref(server_ptr->style_ptr->window_style_ptr),
        wlmtk_menu_style_to_ref(server_ptr->style_ptr->menu_style_ptr));
    if (NULL == new_ptr) {
        bs_log(BS_WARNING, "Failed to reload the root menu, keeping it.");
        server_ptr->root_menu_ptr = old_ptr;
        return false;
    }
    wlmtk_menu_set_open(wlmaker_root_menu_menu(new_ptr), false);

    if (NULL != old_ptr) {
        server_ptr->root_menu_ptr = old_ptr;
        wlmaker_root_menu_destroy(old_ptr);
    }
    server_ptr->root_menu_ptr = new_ptr;
    return true;
}

/* ------------------------------------------------------------------------- */
wlmtk_window_t *wlmaker_root_menu_window(wlmaker_root_menu_t *root_menu_ptr)
{
    return root_menu_ptr->window_ptr;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_root_menu_pinned(wlmaker_root_menu_t *root_menu_ptr)
{
    return root_menu_ptr->pinned;
}

/* ------------------------------------------------------------------------- */
wlmtk_menu_t *wlmaker_root_menu_menu(wlmaker_root_menu_t *root_menu_ptr)
{
    return root_menu_ptr->menu_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmaker_root_menu_open(wlmaker_root_menu_t *root_menu_ptr,
                            enum wlmtk_menu_mode mode)
{
    wlmaker_server_t *server_ptr = root_menu_ptr->server_ptr;
    wlmtk_workspace_t *workspace_ptr = wlmtk_desktop_get_current_workspace(
        server_ptr->desktop_ptr);
    struct wlr_cursor *wlr_cursor_ptr = wlmim_wlr_cursor(
        server_ptr->input_manager_ptr);
    int x = wlr_cursor_ptr->x, y = wlr_cursor_ptr->y;

    wlmtk_workspace_map_window(workspace_ptr, root_menu_ptr->window_ptr);
    wlmtk_workspace_set_window_position(
        workspace_ptr, root_menu_ptr->window_ptr, x, y);

    struct wlr_box area = wlmtk_desktop_get_usable_area(
        server_ptr->desktop_ptr,
        wlmaker_server_get_output_at_cursor(server_ptr));
    struct wlr_box bbox = wlmtk_window_get_bounding_box(
        root_menu_ptr->window_ptr);
    struct wlr_box pos = wlmaker_context_menu_confine(
        &area, bbox.x, bbox.y, bbox.width, bbox.height);
    // Not under the icons of the Clip's grid, which are above the windows.
    wlmaker_clip_grid_avoid(server_ptr, &pos, &area);
    wlmtk_workspace_set_window_position(
        workspace_ptr, root_menu_ptr->window_ptr,
        x + pos.x - bbox.x, y + pos.y - bbox.y);
    wlmtk_menu_set_bounds(root_menu_ptr->menu_ptr, &area);

    wlmtk_menu_set_mode(root_menu_ptr->menu_ptr, mode);
    wlmtk_menu_set_open(root_menu_ptr->menu_ptr, true);
}

/* ------------------------------------------------------------------------- */
void wlmaker_root_menu_open_by_button(wlmaker_root_menu_t *root_menu_ptr,
                                      uint32_t button)
{
    wlmaker_root_menu_open(root_menu_ptr, WLMTK_MENU_MODE_RIGHTCLICK);
    wlmtk_menu_set_open_button(root_menu_ptr->menu_ptr, button);
}

/* ------------------------------------------------------------------------- */
void wlmaker_root_menu_summon(wlmaker_root_menu_t *root_menu_ptr,
                              enum wlmtk_menu_mode mode,
                              uint32_t button)
{
    wlmaker_server_t *server_ptr = root_menu_ptr->server_ptr;
    if (wlmtk_menu_is_open(root_menu_ptr->menu_ptr)) {
        wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(
            root_menu_ptr->window_ptr);
        bool seen = false, pinned = root_menu_ptr->pinned;
        if (NULL != workspace_ptr &&
            workspace_ptr == wlmtk_desktop_get_current_workspace(
                server_ptr->desktop_ptr) &&
            wlmtk_workspace_get_windows_dllist(workspace_ptr)->head_ptr ==
            wlmtk_dlnode_from_window(root_menu_ptr->window_ptr)) {
            struct wlr_box b = wlmtk_window_get_bounding_box(
                root_menu_ptr->window_ptr);
            seen = wlr_output_layout_contains_point(
                server_ptr->wlr_output_layout_ptr, NULL,
                b.x + b.width / 2, b.y + b.height / 2);
        }
        // Closing also unpins it, and unmaps its window from any workspace.
        wlmtk_menu_set_open(root_menu_ptr->menu_ptr, false);
        // The key closes a menu that is seen, as Window Maker's does; the
        // button opens it at the pointer, as on a menu opened by the button.
        if (seen && !pinned && WLMTK_MENU_MODE_NORMAL == mode) return;
    }
    // Also when only the window was left on a workspace.
    wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(
        root_menu_ptr->window_ptr);
    if (NULL != workspace_ptr) {
        wlmtk_workspace_unmap_window(workspace_ptr, root_menu_ptr->window_ptr);
    }
    if (WLMTK_MENU_MODE_RIGHTCLICK == mode) {
        wlmaker_root_menu_open_by_button(root_menu_ptr, button);
    } else {
        wlmaker_root_menu_open(root_menu_ptr, mode);
    }
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/** Handles when window close button is pressed: Hides the menu. */
void _wlmaker_root_menu_handle_window_request_close(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_root_menu_t *root_menu_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_root_menu_t, window_request_close_listener);
    wlmtk_menu_set_open(root_menu_ptr->menu_ptr, false);

}

/* ------------------------------------------------------------------------- */
/** Handles when the menu is activated: Get keyboard focus. */
void _wlmaker_root_menu_handle_window_set_activated(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_root_menu_t *root_menu_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_root_menu_t, window_set_activated_listener);

    wlmtk_element_t *e = wlmtk_menu_element(root_menu_ptr->menu_ptr);
    if (NULL != e->parent_container_ptr) {
        wlmtk_container_set_keyboard_focus_element(
            e->parent_container_ptr,
            e,
            wlmtk_window_is_activated(root_menu_ptr->window_ptr));
    }
}


/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_menu_events_t::open_changed. Unmaps window on close. */
void _wlmaker_root_menu_handle_menu_open_changed(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_root_menu_t *root_menu_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_root_menu_t, menu_open_changed_listener);
    if (!wlmtk_menu_is_open(root_menu_ptr->menu_ptr)) {
        root_menu_ptr->pinned = false;
    }
    if (!wlmtk_menu_is_open(root_menu_ptr->menu_ptr) &&
        NULL != wlmtk_window_get_workspace(root_menu_ptr->window_ptr)) {
        wlmtk_workspace_unmap_window(
            wlmtk_window_get_workspace(root_menu_ptr->window_ptr),
            root_menu_ptr->window_ptr);
    } else {

        uint32_t properties = 0;
        if (WLMTK_MENU_MODE_RIGHTCLICK ==
            wlmtk_menu_get_mode(root_menu_ptr->menu_ptr)) {
            properties |= WLMTK_WINDOW_PROPERTY_RIGHTCLICK;
            wlmtk_container_pointer_grab(
                wlmtk_menu_element(
                    root_menu_ptr->menu_ptr)->parent_container_ptr,
                wlmtk_menu_element(root_menu_ptr->menu_ptr));
        } else {
            properties |= WLMTK_WINDOW_PROPERTY_CLOSABLE;
        }
        wlmtk_window_set_properties(root_menu_ptr->window_ptr, properties);

    }
}

/* ------------------------------------------------------------------------- */
void wlmaker_root_menu_restyle(wlmaker_root_menu_t *root_menu_ptr)
{
    wlmaker_server_t *server_ptr = root_menu_ptr->server_ptr;
    if (NULL == server_ptr) return;
    for (bs_dllist_node_t *d = root_menu_ptr->torn.head_ptr; NULL != d;
         d = d->next_ptr) {
        _wlmaker_root_menu_torn_t *t = BS_CONTAINER_OF(
            d, _wlmaker_root_menu_torn_t, dlnode);
        wlmtk_menu_set_style(
            t->menu_ptr,
            wlmtk_menu_style_to_ref(server_ptr->style_ptr->menu_style_ptr));
        wlmtk_window_set_style(
            t->window_ptr,
            wlmtk_window_style_to_ref(server_ptr->style_ptr->window_style_ptr),
            wlmtk_menu_style_to_ref(server_ptr->style_ptr->menu_style_ptr));
    }
    // The menus took the items' style: The titles get theirs again.
    _wlmaker_root_menu_update_title_style(root_menu_ptr);
    for (bs_dllist_node_t *d = root_menu_ptr->titles.head_ptr; NULL != d;
         d = d->next_ptr) {
        _wlmaker_root_menu_title_t *t = BS_CONTAINER_OF(
            d, _wlmaker_root_menu_title_t, dlnode);
        wlmtk_menu_item_set_style(
            t->item_ptr, wlmtk_menu_style_to_ref(root_menu_ptr->title_style_ptr));
    }
}

/* ------------------------------------------------------------------------- */
/** The titles' style: The menu's, with the fill, font, colors and height of
 * the windows' title bar (Window Maker draws a submenu's title so). */
void _wlmaker_root_menu_update_title_style(wlmaker_root_menu_t *root_menu_ptr)
{
    wlmaker_server_t *server_ptr = root_menu_ptr->server_ptr;
    if (NULL == server_ptr || NULL == server_ptr->style_ptr ||
        NULL == server_ptr->style_ptr->menu_style_ptr ||
        NULL == server_ptr->style_ptr->window_style_ptr) return;
    if (NULL == root_menu_ptr->title_style_ptr) {
        root_menu_ptr->title_style_ptr = wlmtk_menu_style_create();
        if (NULL == root_menu_ptr->title_style_ptr) return;
    }
    const struct wlmtk_titlebar_style *ts_ptr =
        &server_ptr->style_ptr->window_style_ptr->titlebar;
    struct wlmtk_menu_style *s_ptr = root_menu_ptr->title_style_ptr;
    *s_ptr = *server_ptr->style_ptr->menu_style_ptr;
    s_ptr->item.fill = ts_ptr->focussed_fill;
    s_ptr->item.highlighted_fill = ts_ptr->focussed_fill;
    s_ptr->item.font = ts_ptr->font;
    s_ptr->item.height = ts_ptr->height;
    s_ptr->item.enabled_text_color = ts_ptr->focussed_text_color;
    s_ptr->item.highlighted_text_color = ts_ptr->focussed_text_color;
    s_ptr->item.disabled_text_color = ts_ptr->focussed_text_color;
}

/* ------------------------------------------------------------------------- */
/** Finds the title record of `element_ptr`. */
static _wlmaker_root_menu_title_t *_wlmaker_root_menu_title_of(
    wlmaker_root_menu_t *root_menu_ptr,
    wlmtk_element_t *element_ptr)
{
    for (bs_dllist_node_t *d = root_menu_ptr->titles.head_ptr; NULL != d;
         d = d->next_ptr) {
        _wlmaker_root_menu_title_t *t = BS_CONTAINER_OF(
            d, _wlmaker_root_menu_title_t, dlnode);
        if (wlmtk_menu_item_element(t->item_ptr) == element_ptr) return t;
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/** A press on a title (menu in window mode: pinned, or torn off). */
static bool _wlmaker_root_menu_title_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    _wlmaker_root_menu_title_t *t = NULL;
    if (NULL != _wlmaker_root_menu_instance) {
        t = _wlmaker_root_menu_title_of(_wlmaker_root_menu_instance, element_ptr);
    }
    if (NULL == t) return false;
    if (BTN_LEFT == button_event_ptr->button &&
        WLMTK_BUTTON_DOWN == button_event_ptr->type) {
        _wlmaker_root_menu_tear_off(t);
        return true;
    }
    return t->orig_vmt.pointer_button(element_ptr, button_event_ptr);
}

/* ------------------------------------------------------------------------- */
/** The title record goes with its item. */
static void _wlmaker_root_menu_handle_title_destroy(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    _wlmaker_root_menu_title_t *t = BS_CONTAINER_OF(
        listener_ptr, _wlmaker_root_menu_title_t, destroy_listener);
    wlmtk_util_disconnect_listener(&t->destroy_listener);
    bs_dllist_remove(&t->root_menu_ptr->titles, &t->dlnode);
    if (NULL != t->array_ptr) bspl_array_unref(t->array_ptr);
    free(t);
}

/* ------------------------------------------------------------------------- */
/** Puts the title on top of `submenu_ptr`, defined by `array_ptr`. */
bool _wlmaker_root_menu_add_title(
    wlmaker_root_menu_t *root_menu_ptr,
    wlmtk_menu_t *submenu_ptr,
    bspl_array_t *array_ptr)
{
    if (NULL == root_menu_ptr->title_style_ptr) return false;
    _wlmaker_root_menu_title_t *t = logged_calloc(
        1, sizeof(_wlmaker_root_menu_title_t));
    if (NULL == t) return false;
    t->root_menu_ptr = root_menu_ptr;
    t->item_ptr = wlmtk_menu_item_create(
        wlmtk_menu_style_to_ref(root_menu_ptr->title_style_ptr));
    if (NULL == t->item_ptr) {
        free(t);
        return false;
    }
    wlmtk_menu_item_set_text(t->item_ptr,
                             bspl_array_string_value_at(array_ptr, 0));
    wlmtk_menu_item_set_enabled(t->item_ptr, false);
    t->array_ptr = bspl_array_ref(array_ptr);
    static const wlmtk_element_vmt_t vmt = {
        .pointer_button = _wlmaker_root_menu_title_pointer_button,
    };
    t->orig_vmt = wlmtk_element_extend(wlmtk_menu_item_element(t->item_ptr), &vmt);
    wlmtk_util_connect_listener_signal(
        &wlmtk_menu_item_events(t->item_ptr)->destroy,
        &t->destroy_listener,
        _wlmaker_root_menu_handle_title_destroy);
    bs_dllist_push_back(&root_menu_ptr->titles, &t->dlnode);
    wlmtk_menu_add_item(submenu_ptr, t->item_ptr);
    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Whether the title is shown at (x, y), on top: Its submenu open (the scene
 * nodes of the title and of all its ancestors enabled) and no other menu
 * over it there. The title of a closed submenu keeps the position it had
 * when last shown: Without this, a click on an item that is now at that
 * place tore off the closed submenu (Aplicativos web > Telegram tore off
 * Aparência > Papéis de parede).
 */
static bool _wlmaker_root_menu_title_under_cursor(
    wlmaker_root_menu_t *root_menu_ptr,
    _wlmaker_root_menu_title_t *t,
    double x,
    double y)
{
    wlmtk_element_t *e = wlmtk_menu_item_element(t->item_ptr);
    if (!e->visible || NULL == e->wlr_scene_node_ptr) return false;
    int lx, ly;
    if (!wlr_scene_node_coords(e->wlr_scene_node_ptr, &lx, &ly)) return false;
    int ex, ey, l, tp, r, b;
    wlmtk_element_get_absolute_position(e, &ex, &ey);
    wlmtk_element_get_dimensions(e, &l, &tp, &r, &b);
    if (x < ex + l || x >= ex + r || y < ey + tp || y >= ey + b) return false;

    struct wlr_scene *scene_ptr = root_menu_ptr->server_ptr->wlr_scene_ptr;
    if (NULL == scene_ptr) return true;  // Unit tests: no scene.
    double nx, ny;
    struct wlr_scene_node *n = wlr_scene_node_at(
        &scene_ptr->tree.node, x, y, &nx, &ny);
    for (; NULL != n; n = (NULL != n->parent) ? &n->parent->node : NULL) {
        if (n == e->wlr_scene_node_ptr) return true;
    }
    return false;
}

/* ------------------------------------------------------------------------- */
/** A press inside the root menu opened by a click: On a title, tear off. */
void _wlmaker_root_menu_handle_inside_press(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmaker_root_menu_t *root_menu_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_root_menu_t, menu_inside_press_listener);
    wlmtk_menu_outside_press_t *press_ptr = data_ptr;
    if (BTN_LEFT != press_ptr->button_event_ptr->button) return;
    struct wlr_cursor *c_ptr = wlmim_wlr_cursor(
        root_menu_ptr->server_ptr->input_manager_ptr);
    for (bs_dllist_node_t *d = root_menu_ptr->titles.head_ptr; NULL != d;
         d = d->next_ptr) {
        _wlmaker_root_menu_title_t *t = BS_CONTAINER_OF(
            d, _wlmaker_root_menu_title_t, dlnode);
        if (_wlmaker_root_menu_title_under_cursor(
                root_menu_ptr, t, c_ptr->x, c_ptr->y)) {
            press_ptr->claimed = true;
            _wlmaker_root_menu_tear_off(t);
            return;
        }
    }
}

/* ------------------------------------------------------------------------- */
/** Closes (destroys) a torn-off submenu, after the close button's handler. */
static void _wlmaker_root_menu_torn_idle(void *data_ptr)
{
    _wlmaker_root_menu_torn_t *t = data_ptr;
    t->idle_ptr = NULL;  // An idle source frees itself once dispatched.
    _wlmaker_root_menu_torn_destroy(t);
}

/* ------------------------------------------------------------------------- */
/** The close button of a torn-off submenu. */
static void _wlmaker_root_menu_handle_torn_close(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    _wlmaker_root_menu_torn_t *t = BS_CONTAINER_OF(
        listener_ptr, _wlmaker_root_menu_torn_t, request_close_listener);
    if (NULL != t->idle_ptr) return;
    wlmtk_workspace_t *ws_ptr = wlmtk_window_get_workspace(t->window_ptr);
    if (NULL != ws_ptr) wlmtk_workspace_unmap_window(ws_ptr, t->window_ptr);
    t->idle_ptr = wl_event_loop_add_idle(
        wl_display_get_event_loop(t->root_menu_ptr->server_ptr->wl_display_ptr),
        _wlmaker_root_menu_torn_idle, t);
}

/* ------------------------------------------------------------------------- */
void _wlmaker_root_menu_torn_destroy(_wlmaker_root_menu_torn_t *t)
{
    if (NULL != t->idle_ptr) {
        wl_event_source_remove(t->idle_ptr);
        t->idle_ptr = NULL;
    }
    wlmtk_util_disconnect_listener(&t->request_close_listener);
    bs_dllist_remove(&t->root_menu_ptr->torn, &t->dlnode);
    if (NULL != t->window_ptr) {
        wlmtk_workspace_t *ws_ptr = wlmtk_window_get_workspace(t->window_ptr);
        if (NULL != ws_ptr) wlmtk_workspace_unmap_window(ws_ptr, t->window_ptr);
        wlmtk_window_destroy(t->window_ptr);
    }
    if (NULL != t->menu_ptr) wlmtk_menu_destroy(t->menu_ptr);
    free(t);
}

/* ------------------------------------------------------------------------- */
/**
 * Window Maker: Dragging a submenu's title tears it off: A copy of it, as a
 * window of its own, pinned (with the close button), that moves with the
 * pointer. The root menu closes, unless pinned.
 */
void _wlmaker_root_menu_tear_off(_wlmaker_root_menu_title_t *title_ptr)
{
    wlmaker_root_menu_t *root_menu_ptr = title_ptr->root_menu_ptr;
    wlmaker_server_t *server_ptr = root_menu_ptr->server_ptr;
    wlmtk_workspace_t *workspace_ptr = wlmtk_desktop_get_current_workspace(
        server_ptr->desktop_ptr);
    if (NULL == workspace_ptr) return;
    int x, y;
    wlmtk_element_get_absolute_position(
        wlmtk_menu_item_element(title_ptr->item_ptr), &x, &y);

    _wlmaker_root_menu_torn_t *t = logged_calloc(
        1, sizeof(_wlmaker_root_menu_torn_t));
    if (NULL == t) return;
    t->root_menu_ptr = root_menu_ptr;
    bs_dllist_push_back(&root_menu_ptr->torn, &t->dlnode);
    wlmtk_menu_style_ref_t *menu_style_ref_ptr = wlmtk_menu_style_to_ref(
        server_ptr->style_ptr->menu_style_ptr);
    t->menu_ptr = wlmtk_menu_create(menu_style_ref_ptr);
    if (NULL == t->menu_ptr ||
        !_wlmaker_root_menu_init_menu_from_array(
            t->menu_ptr, title_ptr->array_ptr, menu_style_ref_ptr, server_ptr)) {
        _wlmaker_root_menu_torn_destroy(t);
        return;
    }
    t->window_ptr = wlmtk_window_create(
        wlmtk_menu_element(t->menu_ptr),
        wlmtk_window_style_to_ref(server_ptr->style_ptr->window_style_ptr),
        menu_style_ref_ptr);
    if (NULL == t->window_ptr) {
        _wlmaker_root_menu_torn_destroy(t);
        return;
    }
    wlmtk_util_connect_listener_signal(
        &wlmtk_window_events(t->window_ptr)->request_close,
        &t->request_close_listener,
        _wlmaker_root_menu_handle_torn_close);
    wlmtk_window_set_title(t->window_ptr,
                           bspl_array_string_value_at(title_ptr->array_ptr, 0));
    wlmtk_window_set_server_side_decorated(t->window_ptr, true);
    wlmtk_window_set_properties(t->window_ptr, WLMTK_WINDOW_PROPERTY_CLOSABLE);
    wlmtk_menu_set_mode(t->menu_ptr, WLMTK_MENU_MODE_NORMAL);
    wlmtk_menu_set_open(t->menu_ptr, true);

    if (!root_menu_ptr->pinned) {
        wlmtk_menu_set_open(root_menu_ptr->menu_ptr, false);
    }
    wlmtk_workspace_map_window(workspace_ptr, t->window_ptr);
    wlmtk_workspace_set_window_position(workspace_ptr, t->window_ptr, x, y);
    wlmtk_workspace_begin_window_move(workspace_ptr, t->window_ptr);
}

/* ------------------------------------------------------------------------- */
/** @return Whether a window (other than the root menu) is under the cursor. */
bool _wlmaker_root_menu_window_at_cursor(wlmaker_root_menu_t *root_menu_ptr)
{
    wlmaker_server_t *server_ptr = root_menu_ptr->server_ptr;
    wlmtk_workspace_t *workspace_ptr = wlmtk_desktop_get_current_workspace(
        server_ptr->desktop_ptr);
    if (NULL == workspace_ptr) return false;
    struct wlr_cursor *c_ptr = wlmim_wlr_cursor(server_ptr->input_manager_ptr);
    bs_dllist_t *list_ptr = wlmtk_workspace_get_windows_dllist(workspace_ptr);
    for (bs_dllist_node_t *d = list_ptr->head_ptr; NULL != d; d = d->next_ptr) {
        wlmtk_window_t *w = wlmtk_window_from_dlnode(d);
        if (w == root_menu_ptr->window_ptr || wlmtk_window_is_minimized(w)) {
            continue;
        }
        struct wlr_box b = wlmtk_window_get_bounding_box(w);
        if (wlr_box_contains_point(&b, c_ptr->x, c_ptr->y)) return true;
    }
    return false;
}

/* ------------------------------------------------------------------------- */
/**
 * Listens to @ref wlmtk_menu_events_t::outside_press. Window Maker: Dragging
 * the title bar of a menu opened by a click pins it. It stays open (also
 * after choosing an item), with the close button, and moves along.
 */
void _wlmaker_root_menu_handle_outside_press(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmaker_root_menu_t *root_menu_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_root_menu_t, menu_outside_press_listener);
    wlmtk_menu_outside_press_t *press_ptr = data_ptr;
    wlmtk_element_t *e = wlmtk_menu_element(root_menu_ptr->menu_ptr);
    int width = 0;
    wlmtk_element_get_dimensions(e, NULL, NULL, &width, NULL);
    uint32_t button = press_ptr->button_event_ptr->button;
    // The title bar is right above the menu.
    bool on_title = BTN_LEFT == button && press_ptr->y < 0 &&
        press_ptr->y >= -_wlmaker_root_menu_titlebar_reach &&
        press_ptr->x >= 0 && press_ptr->x < width;
    // Window Maker: The menu's button (right, unless changed in WPrefs)
    // elsewhere on the desktop opens the menu there at once (over a window,
    // it just closes).
    if (!on_title &&
        !root_menu_ptr->pinned &&
        0 == strcasecmp("ApplicationsMenu", wlmaker_server_root_button_action(
                            root_menu_ptr->server_ptr, button)) &&
        !_wlmaker_root_menu_window_at_cursor(root_menu_ptr)) {
        press_ptr->claimed = true;
        wlmtk_menu_set_open(root_menu_ptr->menu_ptr, false);
        wlmaker_root_menu_open_by_button(root_menu_ptr, button);
        return;
    }
    if (!on_title) return;
    wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(
        root_menu_ptr->window_ptr);
    if (NULL == workspace_ptr) return;

    press_ptr->claimed = true;
    root_menu_ptr->pinned = true;
    if (NULL != e->parent_container_ptr) {
        wlmtk_container_pointer_grab_release(e->parent_container_ptr, e);
    }
    wlmtk_menu_set_mode(root_menu_ptr->menu_ptr, WLMTK_MENU_MODE_NORMAL);
    wlmtk_window_set_properties(root_menu_ptr->window_ptr,
                                WLMTK_WINDOW_PROPERTY_CLOSABLE);
    wlmtk_workspace_begin_window_move(workspace_ptr, root_menu_ptr->window_ptr);
}

/* ------------------------------------------------------------------------- */
/** Listens to @ref wlmtk_menu_events_t::request_close. Closes the menu. */
void _wlmaker_root_menu_handle_request_close(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_root_menu_t *root_menu_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_root_menu_t, menu_request_close_listener);

    wlmtk_menu_set_open(root_menu_ptr->menu_ptr, false);
}

/* ------------------------------------------------------------------------- */
/**
 * Initializes the menu from the menu configuration array.
 *
 * The menu configuration is a Plist array. The first item is the menu's title,
 * while the second item defines the nature of the menu configuration:
 *
 * It can define a set of menu items, in form of Plist arrays:
 * @verbinclude tests/data/menu.plist
 *
 * Or, it is a definition to include a Plist menu:
 * @verbinclude tests/data/menu-include.plist
 *
 * Or, it is a definition to generate a Plist menu:
 * @verbinclude tests/data/menu-generate.plist
 *
 * @param menu_ptr
 * @param array_ptr
 * @param menu_style_ref_ptr
 * @param server_ptr
 *
 * @return true on success.
 */
bool _wlmaker_root_menu_init_menu_from_array(
    wlmtk_menu_t *menu_ptr,
    bspl_array_t *array_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr,
    wlmaker_server_t *server_ptr)
{
    // (1) object must be array, and have >= 2 elements: title and content.
    if (2 > bspl_array_size(array_ptr)) {
        bs_log(BS_ERROR, "Plist menu definition array size must be >= 2.");
        return false;
    }

    bspl_object_t *content_object_ptr = bspl_array_at(array_ptr, 1);
    switch (bspl_object_type(content_object_ptr)) {
    case BSPL_ARRAY:

        // Indicates the first element is an item with a submenu, and there
        // are optionally further elements. Populate the parent menu from
        // that.
        return _wlmaker_root_menu_populate_menu_items_from_array(
            menu_ptr,
            array_ptr,
            menu_style_ref_ptr,
            server_ptr);

    case BSPL_STRING:

        if (3 > bspl_array_size(array_ptr)) {
            bs_log(BS_ERROR, "Must have 3 objects on \"%s\"",
                   bspl_array_string_value_at(array_ptr, 1));
            return false;
        }

        if (0 == strcmp(
                bspl_string_value_from_object(content_object_ptr),
                _wlmaker_root_menu_statement_include)) {

            return _wlmaker_root_menu_populate_menu_items_from_file(
                menu_ptr,
                bspl_array_string_value_at(array_ptr, 2),
                menu_style_ref_ptr,
                server_ptr);

        } else if (0 == strcmp(
                       bspl_string_value_from_object(content_object_ptr),                               _wlmaker_root_menu_statement_generate)) {

            return _wlmaker_root_menu_populate_menu_items_from_generator(
                menu_ptr,
                bspl_array_string_value_at(array_ptr, 2),
                false,
                server_ptr);

        } else if (0 == strcmp(
                       bspl_string_value_from_object(content_object_ptr),
                       _wlmaker_root_menu_statement_generate_on_open)) {

            return _wlmaker_root_menu_populate_menu_items_from_generator(
                menu_ptr,
                bspl_array_string_value_at(array_ptr, 2),
                true,
                server_ptr);
        }
        bs_log(BS_ERROR, "Unknown menu definition \"%s\"",
               bspl_string_value_from_object(content_object_ptr));
        return false;

    default:
        break;
    }

    bs_log(BS_ERROR, "Unhandled object type to populate menu.");
    return false;
}

/* ------------------------------------------------------------------------- */
/**
 * Populates the menu's items from the Plist array. This handles the case of
 * a menu configuration that specifies the menu items as a Plist array.
 *
 * The first item of `array_ptr` is the menu's title, and each further item
 * is expected to be another Plist array, defining a menu item.
 *
 * @param menu_ptr
 * @param array_ptr
 * @param menu_style_ref_ptr
 * @param server_ptr
 *
 * @return true on success
 */
bool _wlmaker_root_menu_populate_menu_items_from_array(
    wlmtk_menu_t *menu_ptr,
    bspl_array_t *array_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr,
    wlmaker_server_t *server_ptr)
{
    if (bspl_array_size(array_ptr) <= 1) {
        bs_log(BS_ERROR, "Needs > 1 array element for menu definition.");
        return false;
    }
    const char *name_ptr = bspl_array_string_value_at(array_ptr, 0);
    if (NULL == name_ptr) {
        bs_log(BS_ERROR, "Array element [0] must be a string.");
        return false;
    }

    for (size_t i = 1; i < bspl_array_size(array_ptr); ++i) {
        bspl_array_t *item_array_ptr = bspl_array_from_object(
            bspl_array_at(array_ptr, i));
        if (NULL == item_array_ptr) {
            bs_log(BS_ERROR, "Menu %s: Element [%zu] must be an array",
                   name_ptr, i);
            return false;
        }

        if (NULL == bspl_array_string_value_at(item_array_ptr, 0)) {
            bs_log(BS_ERROR,
                   "Menu %s: First element of item [%zu] must be a string",
                   name_ptr, i);
            return false;
        }

        wlmtk_menu_item_t *menu_item_ptr =
            _wlmaker_root_menu_create_item_from_array(
                item_array_ptr,
                menu_style_ref_ptr,
                server_ptr);
        if (NULL == menu_item_ptr) return false;
        wlmtk_menu_add_item(menu_ptr, menu_item_ptr);
    }

    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Loads a Plist array from file and populates the menu's items from it.
 *
 * @param menu_ptr
 * @param filename_ptr
 * @param menu_style_ref_ptr
 * @param server_ptr
 *
 * @return true on success
 */
bool _wlmaker_root_menu_populate_menu_items_from_file(
    wlmtk_menu_t *menu_ptr,
    const char *filename_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr,
    wlmaker_server_t *server_ptr)
{
    char *path_ptr = bs_file_resolve_path(filename_ptr, NULL);
    if (NULL == path_ptr) {
        bs_log(BS_ERROR, "Failed bs_file_resolve_path(\"%s\", NULL)",
               filename_ptr);
        return false;
    }

    bspl_object_t *object_ptr = bspl_create_object_from_plist_file(path_ptr);
    free(path_ptr);
    if (NULL == object_ptr || BSPL_ARRAY != bspl_object_type(object_ptr)) {
        bs_log(BS_ERROR, "Failed to load Plist ARRAY from \"%s\"",
               filename_ptr);
        if (NULL != object_ptr) bspl_object_unref(object_ptr);
        return false;
    }

    bool rv = _wlmaker_root_menu_populate_menu_items_from_array(
            menu_ptr,
            bspl_array_from_object(object_ptr),
            menu_style_ref_ptr,
            server_ptr);
    if (!rv) {
        bs_log(BS_ERROR, "Failed to generate menu from Plist file \"%s\"",
               filename_ptr);
    }
    bspl_object_unref(object_ptr);
    return rv;
}

/* ------------------------------------------------------------------------- */
/**
 * Launches a subprocess, to populate the menu's items.
 *
 * Uses a @ref wlmaker_root_menu_generator_t to track state of the subprocess
 * and to tie it with the menu's lifecycle.
 *
 * @param menu_ptr
 * @param command_ptr
 * @param on_open             Runs the command again each time the menu opens.
 * @param server_ptr
 *
 * @return true on success
 */
bool _wlmaker_root_menu_populate_menu_items_from_generator(
    wlmtk_menu_t *menu_ptr,
    const char *command_ptr,
    bool on_open,
    wlmaker_server_t *server_ptr)
{
    wlmaker_root_menu_generator_t *generator_ptr = logged_calloc(
        1, sizeof(wlmaker_root_menu_generator_t));
    if (NULL == generator_ptr) return false;
    generator_ptr->server_ptr = server_ptr;
    generator_ptr->menu_ptr = menu_ptr;
    generator_ptr->fixed_items = wlmtk_menu_items_size(menu_ptr);

    generator_ptr->stdout_dynbuf_ptr = bs_dynbuf_create(1024, INT32_MAX);
    if (NULL == generator_ptr->stdout_dynbuf_ptr) goto error;

    wlmtk_util_connect_listener_signal(
        &wlmtk_menu_events(menu_ptr)->destroy,
        &generator_ptr->menu_destroy_listener,
        _wlmaker_root_menu_generator_handle_menu_destroy);

    if (on_open) {
        generator_ptr->command_ptr = logged_strdup(command_ptr);
        if (NULL == generator_ptr->command_ptr) goto error;
        wlmtk_util_connect_listener_signal(
            &wlmtk_menu_events(menu_ptr)->open_changed,
            &generator_ptr->menu_open_changed_listener,
            _wlmaker_root_menu_generator_handle_menu_open_changed);
    }

    // Also when it runs again on open: the menu then shows the last
    // contents until the new ones arrive.
    if (!_wlmaker_root_menu_generator_start(generator_ptr, command_ptr)) {
        goto error;
    }
    return true;

error:
    _wlmaker_root_menu_generator_destroy(generator_ptr);
    return false;
}

/* ------------------------------------------------------------------------- */
/** Starts the generator's subprocess. */
bool _wlmaker_root_menu_generator_start(
    wlmaker_root_menu_generator_t *generator_ptr,
    const char *command_ptr)
{
    generator_ptr->stdout_dynbuf_ptr->length = 0;
    const char *args[] = { "/bin/sh", "-c", command_ptr, NULL };
    bs_subprocess_t *subprocess_ptr = bs_subprocess_create(
        args[0], args, NULL);
    if (NULL == subprocess_ptr) return false;

    if (!bs_subprocess_start(subprocess_ptr)) {
        bs_subprocess_destroy(subprocess_ptr);
        return false;
    }
    bs_log(BS_INFO,
           "Created subprocess %p [%"PRIdMAX"] for \"/bin/sh\" \"-c\" \"%s\"",
           subprocess_ptr,
           (intmax_t)bs_subprocess_pid(subprocess_ptr),
           command_ptr);

    generator_ptr->subprocess_handle_ptr = wlm_util_subprocess_monitor_entrust(
        generator_ptr->server_ptr->monitor_ptr,
        subprocess_ptr,
        _wlmaker_root_menu_generator_handle_terminated,
        generator_ptr,
        generator_ptr->stdout_dynbuf_ptr);
    if (NULL == generator_ptr->subprocess_handle_ptr) {
        bs_subprocess_destroy(subprocess_ptr);
        return false;
    }
    _wlmaker_root_menu_generators++;
    return true;
}

/* ------------------------------------------------------------------------- */
/** Runs the command again when the menu opens, unless it is still running. */
void _wlmaker_root_menu_generator_handle_menu_open_changed(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_root_menu_generator_t *generator_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_root_menu_generator_t,
        menu_open_changed_listener);
    if (!wlmtk_menu_is_open(generator_ptr->menu_ptr) ||
        NULL != generator_ptr->subprocess_handle_ptr) return;
    if (!_wlmaker_root_menu_generator_start(
            generator_ptr, generator_ptr->command_ptr)) {
        bs_log(BS_ERROR, "Failed to run \"%s\" again",
               generator_ptr->command_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** Dtor for the menu generator. */
void _wlmaker_root_menu_generator_destroy(
    wlmaker_root_menu_generator_t *generator_ptr)
{
    if (NULL != generator_ptr->subprocess_handle_ptr) {
        wlm_util_subprocess_monitor_cede(
            generator_ptr->server_ptr->monitor_ptr,
            generator_ptr->subprocess_handle_ptr);
        generator_ptr->subprocess_handle_ptr = NULL;
    }

    if (NULL != generator_ptr->stdout_dynbuf_ptr) {
        bs_dynbuf_destroy(generator_ptr->stdout_dynbuf_ptr);
        generator_ptr->stdout_dynbuf_ptr = NULL;
    }

    wlmtk_util_disconnect_listener(&generator_ptr->menu_destroy_listener);
    if (NULL != generator_ptr->command_ptr) {
        wlmtk_util_disconnect_listener(
            &generator_ptr->menu_open_changed_listener);
        free(generator_ptr->command_ptr);
    }
    free(generator_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_menu_events_t::destroy. Calls dtor. */
void _wlmaker_root_menu_generator_handle_menu_destroy(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_root_menu_generator_t *generator_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_root_menu_generator_t, menu_destroy_listener);

    generator_ptr->menu_ptr = NULL;
    _wlmaker_root_menu_generator_destroy(generator_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handler for when the subprocess is terminated. */
void _wlmaker_root_menu_generator_handle_terminated(
    void *userdata_ptr,
    struct wlm_util_subprocess *subprocess_handle_ptr,
    int state,
    int code)
{
    wlmaker_root_menu_generator_t *generator_ptr = userdata_ptr;
    wlmtk_menu_item_t *menu_item_ptr = NULL;
    // The menu's current style: a theme reload while the menu stayed open
    // restyled the menu and released the style it was created with.
    wlmtk_menu_style_ref_t *style_ref_ptr = wlmtk_menu_get_style_ref(
        generator_ptr->menu_ptr);

    // Run again on open: the new contents replace the last ones.
    while (wlmtk_menu_items_size(generator_ptr->menu_ptr) >
           generator_ptr->fixed_items) {
        wlmtk_menu_item_t *old_ptr = wlmtk_menu_item_at(
            generator_ptr->menu_ptr,
            wlmtk_menu_items_size(generator_ptr->menu_ptr) - 1);
        wlmtk_menu_remove_item(generator_ptr->menu_ptr, old_ptr);
        wlmtk_menu_item_destroy(old_ptr);
    }

    if (0 != state) {
        if (INT_MIN != state) {
            menu_item_ptr = _wlmaker_root_menu_create_disabled_item(
                style_ref_ptr,
                wlmaker_i18n("Failed, exit code %d"), state);
            bs_log(BS_ERROR, "Subprocess %p failed, exit code %d",
                   subprocess_handle_ptr, state);
        } else {
            menu_item_ptr = _wlmaker_root_menu_create_disabled_item(
                style_ref_ptr,
                wlmaker_i18n("Failed, signal %d"), code);
            bs_log(BS_ERROR, "Subprocess %p failed, signal %d",
                   subprocess_handle_ptr, code);
        }
    } else {

        bs_log(BS_INFO, "Subprocess %p terminated", subprocess_handle_ptr);

        bspl_object_t *object_ptr = bspl_create_object_from_dynbuf(
            generator_ptr->stdout_dynbuf_ptr);
        if (NULL == object_ptr ||
            BSPL_ARRAY != bspl_object_type(object_ptr)) {
            menu_item_ptr = _wlmaker_root_menu_create_disabled_item(
                style_ref_ptr,
                wlmaker_i18n("Failed to parse Plist ARRAY from \"%.*s\""),
                (int)(generator_ptr->stdout_dynbuf_ptr->length),
                (char*)(generator_ptr->stdout_dynbuf_ptr->data_ptr));
            bs_log(BS_ERROR,
                   "Failed to parse Plist ARRAY from \"%.*s\"",
                   (int)(generator_ptr->stdout_dynbuf_ptr->length),
                   (char*)(generator_ptr->stdout_dynbuf_ptr->data_ptr));
        } else {

            if (!_wlmaker_root_menu_populate_menu_items_from_array(
                    generator_ptr->menu_ptr,
                    bspl_array_from_object(object_ptr),
                    style_ref_ptr,
                    generator_ptr->server_ptr)) {
                menu_item_ptr = _wlmaker_root_menu_create_disabled_item(
                    style_ref_ptr,
                    wlmaker_i18n(
                        "Failed to populate menu from Plist ARRAY \"%.*s\""),
                    (int)(generator_ptr->stdout_dynbuf_ptr->length),
                    (char*)(generator_ptr->stdout_dynbuf_ptr->data_ptr));
                bs_log(BS_ERROR,
                       "Failed to populate menu from Plist ARRAY \"%.*s\"",
                       (int)(generator_ptr->stdout_dynbuf_ptr->length),
                       (char*)(generator_ptr->stdout_dynbuf_ptr->data_ptr));
            }
        }
        if (NULL != object_ptr) {
            bspl_object_unref(object_ptr);
            object_ptr = NULL;
        }
    }

    if (NULL!= menu_item_ptr) {
        wlmtk_menu_add_item(generator_ptr->menu_ptr, menu_item_ptr);
    }

    generator_ptr->subprocess_handle_ptr = NULL;
    _wlmaker_root_menu_generators--;

    if (NULL != _wlmaker_root_menu_test_wl_display_ptr &&
        0 >= _wlmaker_root_menu_generators) {
        wl_display_terminate(_wlmaker_root_menu_test_wl_display_ptr);
        _wlmaker_root_menu_test_wl_display_ptr = NULL;
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Creates a menu item from the Plist array.
 *
 * The Plist array either defines a menu action item, where the array elements
 * are `(Title, ActionName, OptionalActionArg)`. Or, it defines a submenu, as
 * specified in @ref _wlmaker_root_menu_init_menu_from_array.
 * Or, it has only a title, then it will be shown as disabled menu item.
 *
 * For the list of permitted `ActionName` values, see @ref wlmaker_action_desc.

 * @param item_array_ptr
 * @param menu_style_ref_ptr
 * @param server_ptr
 *
 * @return The menu item, or NULL on error.
 */
wlmtk_menu_item_t *_wlmaker_root_menu_create_item_from_array(
    bspl_array_t *item_array_ptr,
    wlmtk_menu_style_ref_t *menu_style_ref_ptr,
    wlmaker_server_t *server_ptr)
{
    wlmtk_menu_item_t *menu_item_ptr = wlmtk_menu_item_create(
        menu_style_ref_ptr);
    if (NULL == menu_item_ptr) return NULL;

    if (!wlmtk_menu_item_set_text(
            menu_item_ptr,
            bspl_array_string_value_at(item_array_ptr, 0))) goto error;

    if (1 >= bspl_array_size(item_array_ptr)) {
        wlmtk_menu_item_set_enabled(menu_item_ptr, false);
    } else {
        // If second element is a string that translates to an action: Bind it.
        int action;
        if (bspl_enum_name_to_value(
                wlmaker_action_desc,
                bspl_array_string_value_at(item_array_ptr, 1),
                &action)) {
            wlmaker_menu_item_bind_action(
                menu_item_ptr,
                action,
                bspl_array_string_value_at(item_array_ptr, 2),
                server_ptr);
            return menu_item_ptr;
        }

        wlmtk_menu_t *submenu_ptr = wlmtk_menu_create(menu_style_ref_ptr);
        if (NULL == submenu_ptr) goto error;
        wlmtk_menu_item_set_submenu(menu_item_ptr, submenu_ptr);
        // Window Maker: A submenu has its title on top (tear it off there).
        if (NULL != server_ptr->root_menu_ptr) {
            _wlmaker_root_menu_add_title(
                server_ptr->root_menu_ptr, submenu_ptr, item_array_ptr);
        }

        if (!_wlmaker_root_menu_init_menu_from_array(
                submenu_ptr,
                item_array_ptr,
                menu_style_ref_ptr,
                server_ptr)) {
            goto error;
        }
    }
    return menu_item_ptr;

error:
    wlmtk_menu_item_destroy(menu_item_ptr);
    return NULL;
}

/* ------------------------------------------------------------------------- */
/**
 * Creates a disabled menu item as a means to display generator state.
 *
 * @param style_ref_ptr
 * @param fmt_ptr
 *
 * @return the disabled menu item, or NULL on error.
 */
wlmtk_menu_item_t *_wlmaker_root_menu_create_disabled_item(
    wlmtk_menu_style_ref_t *style_ref_ptr,
    const char *fmt_ptr,
    ...)
{
    va_list ap;
    char buf[1024];

    va_start(ap, fmt_ptr);
    vsnprintf(buf, sizeof(buf), fmt_ptr, ap);
    va_end(ap);

    wlmtk_menu_item_t *menu_item_ptr = wlmtk_menu_item_create(style_ref_ptr);
    if (NULL == menu_item_ptr) {
        bs_log(BS_ERROR, "Failed wlmtk_menu_item_create(%p) for \"%s\"",
               style_ref_ptr, buf);
        return NULL;
    }

    wlmtk_menu_item_set_text(menu_item_ptr, buf);
    wlmtk_menu_item_set_enabled(menu_item_ptr, false);
    return menu_item_ptr;
}

/* == Unit tests =========================================================== */

static void test_default_menu(bs_test_t *test_ptr);
static void test_generated_menu(bs_test_t *test_ptr);
static void test_summon(bs_test_t *test_ptr);

/** Unit test cases. */
static const bs_test_case_t wlmaker_root_menu_test_cases[] = {
    { true, "default_menu", test_default_menu },
    { true, "generated_menu", test_generated_menu },
    { true, "summon", test_summon },
    BS_TEST_CASE_SENTINEL()
};

const bs_test_set_t wlmaker_root_menu_test_set = BS_TEST_SET(
    true, "root_menu", wlmaker_root_menu_test_cases);

/* ------------------------------------------------------------------------- */
/** Verifies that the compiled-in configuration translates into a menu. */
void test_default_menu(bs_test_t *test_ptr)
{
    wlmaker_server_t server = {};

    wlmtk_window_style_ref_t *wsr = wlmtk_window_style_to_ref(wlmtk_window_style_create());
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wsr);
    wlmtk_menu_style_ref_t *msr = wlmtk_menu_style_to_ref(wlmtk_menu_style_create());
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, msr);
    wlmaker_root_menu_t *root_menu_ptr = wlmaker_root_menu_create(
        &server, NULL, wsr, msr);
    BS_TEST_VERIFY_NEQ(test_ptr, NULL, root_menu_ptr);
    wlmaker_root_menu_destroy(root_menu_ptr);
    wlmtk_window_style_ref_release(wsr);
    wlmtk_menu_style_ref_release(msr);
}

/* ------------------------------------------------------------------------- */
/** Verifies that an example menu with generator is translated. */
void test_generated_menu(bs_test_t *test_ptr)
{
    wlmtk_window_style_ref_t *wsr = wlmtk_window_style_to_ref(wlmtk_window_style_create());
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wsr);
    wlmtk_menu_style_ref_t *msr = wlmtk_menu_style_to_ref(wlmtk_menu_style_create());
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, msr);

    wlmaker_server_t server = {
        .wl_display_ptr = wl_display_create(),
        .wlr_scene_ptr = wlr_scene_create()
    };
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, server.wlr_scene_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, server.wl_display_ptr);
    wl_signal_init(&server.window_created_event);
    wl_signal_init(&server.window_destroyed_event);
    server.wlr_output_layout_ptr = wlr_output_layout_create(
        server.wl_display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, server.wlr_output_layout_ptr);
    struct wlmtk_desktop_style ds = {};
    server.desktop_ptr = wlmtk_desktop_create(
        server.wlr_scene_ptr, &ds, server.wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, server.desktop_ptr);
    server.monitor_ptr = wlm_util_subprocess_monitor_create(
        wl_display_get_event_loop(server.wl_display_ptr));
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, server.monitor_ptr);

#ifndef WLMAKER_SOURCE_DIR
#error "Missing definition of WLMAKER_SOURCE_DIR!"
#endif
    BS_TEST_VERIFY_EQ_OR_RETURN(test_ptr, 0, chdir(WLMAKER_SOURCE_DIR));
    wlmaker_root_menu_t *root_menu_ptr;

    // Exercise & verify including a submenu from a file.
    root_menu_ptr = wlmaker_root_menu_create(
        &server,
        bs_test_data_path(test_ptr, "menu-include.plist"),
        wsr,
        msr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, root_menu_ptr);
    wlmtk_menu_t *menu_ptr = wlmaker_root_menu_menu(root_menu_ptr);
    BS_TEST_VERIFY_NEQ(test_ptr, 0, wlmtk_menu_items_size(menu_ptr));
    wlmaker_root_menu_destroy(root_menu_ptr);

    // Exercise & verify generating a submenu from a shell command.
    root_menu_ptr = wlmaker_root_menu_create(
        &server,
        bs_test_data_path(test_ptr, "menu-generate.plist"),
        wsr,
        msr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, root_menu_ptr);
    menu_ptr = wlmaker_root_menu_menu(root_menu_ptr);
    _wlmaker_root_menu_test_wl_display_ptr = server.wl_display_ptr;
    wl_display_run(server.wl_display_ptr);
    BS_TEST_VERIFY_NEQ(test_ptr, 0, wlmtk_menu_items_size(menu_ptr));
    wlmaker_root_menu_destroy(root_menu_ptr);

    // A menu generated on open runs again each time it opens, and the new
    // items replace the last ones (the command adds one item per run).
    root_menu_ptr = wlmaker_root_menu_create(
        &server,
        bs_test_data_path(test_ptr, "menu-generate-on-open.plist"),
        wsr,
        msr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, root_menu_ptr);
    menu_ptr = wlmaker_root_menu_menu(root_menu_ptr);
    _wlmaker_root_menu_test_wl_display_ptr = server.wl_display_ptr;
    wl_display_run(server.wl_display_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 1, wlmtk_menu_items_size(menu_ptr));
    wlmtk_menu_set_open(menu_ptr, false);
    wlmtk_menu_set_open(menu_ptr, true);
    _wlmaker_root_menu_test_wl_display_ptr = server.wl_display_ptr;
    wl_display_run(server.wl_display_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, 2, wlmtk_menu_items_size(menu_ptr));
    wlmaker_root_menu_destroy(root_menu_ptr);
    char counter[256];
    const char *tmpdir_ptr = getenv("TMPDIR");
    snprintf(counter, sizeof(counter), "%s/wlmaker-menu-on-open-%d",
             NULL != tmpdir_ptr ? tmpdir_ptr : "/tmp", (int)getpid());
    unlink(counter);

    // A theme reload restyles an open menu and releases the style it was
    // created with: the items generated next take the menu's new style.
    struct wlmtk_menu_style *old_style_ptr = wlmtk_menu_style_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, old_style_ptr);
    old_style_ptr->item.height = 10;
    struct wlmtk_menu_style *new_style_ptr = wlmtk_menu_style_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, new_style_ptr);
    new_style_ptr->item.height = 23;
    root_menu_ptr = wlmaker_root_menu_create(
        &server,
        bs_test_data_path(test_ptr, "menu-generate-on-open.plist"),
        wsr,
        wlmtk_menu_style_to_ref(old_style_ptr));
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, root_menu_ptr);
    menu_ptr = wlmaker_root_menu_menu(root_menu_ptr);
    _wlmaker_root_menu_test_wl_display_ptr = server.wl_display_ptr;
    wl_display_run(server.wl_display_ptr);
    wlmtk_menu_set_style(menu_ptr, wlmtk_menu_style_to_ref(new_style_ptr));
    wlmtk_menu_style_ref_release(wlmtk_menu_style_to_ref(old_style_ptr));
    wlmtk_menu_set_open(menu_ptr, false);
    wlmtk_menu_set_open(menu_ptr, true);
    _wlmaker_root_menu_test_wl_display_ptr = server.wl_display_ptr;
    wl_display_run(server.wl_display_ptr);
    wlmtk_menu_item_t *generated_ptr = wlmtk_menu_item_at(menu_ptr, 1);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, generated_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr, 23,
        wlmtk_element_get_dimensions_box(
            wlmtk_menu_item_element(generated_ptr)).height);
    wlmaker_root_menu_destroy(root_menu_ptr);
    wlmtk_menu_style_ref_release(wlmtk_menu_style_to_ref(new_style_ptr));
    unlink(counter);

    // Exercise & verify that a menu can be generated from output of the
    // `wlmtool` command.
    // Note: RootMenuDebian.plist is generated, it in WLMAKER_BINARY_DIR.
#ifndef WLMAKER_BINARY_DIR
#error "Missing definition of WLMAKER_BINARY_DIR!"
#endif
    root_menu_ptr = wlmaker_root_menu_create(
        &server,
        WLMAKER_BINARY_DIR "/etc/RootMenuDebian.plist",
        wsr,
        msr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, root_menu_ptr);
    menu_ptr = wlmaker_root_menu_menu(root_menu_ptr);
    _wlmaker_root_menu_test_wl_display_ptr = server.wl_display_ptr;
    wl_display_run(server.wl_display_ptr);
    BS_TEST_VERIFY_NEQ(test_ptr, 0, wlmtk_menu_items_size(menu_ptr));

    wlmtk_menu_item_t *item_ptr = wlmtk_menu_item_at(menu_ptr, 0);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, item_ptr);
    menu_ptr = wlmtk_menu_item_get_submenu(item_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, menu_ptr);
    BS_TEST_VERIFY_NEQ(test_ptr, 0, wlmtk_menu_items_size(menu_ptr));
    item_ptr = wlmtk_menu_item_at(menu_ptr, 0);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, item_ptr);
    BS_TEST_VERIFY_EQ(
        test_ptr,
        WLMTK_MENU_ITEM_ENABLED,
        wlmtk_menu_item_get_state(item_ptr));

    wlmaker_root_menu_destroy(root_menu_ptr);

    wlm_util_subprocess_monitor_destroy(server.monitor_ptr);
    wlmtk_desktop_destroy(server.desktop_ptr);
    wl_display_destroy(server.wl_display_ptr);
    wlr_scene_node_destroy(&server.wlr_scene_ptr->tree.node);
    wlmtk_window_style_ref_release(wsr);
    wlmtk_menu_style_ref_release(msr);
}

/* ------------------------------------------------------------------------- */
/** Tests @ref wlmaker_root_menu_summon: Always gives a menu that is seen. */
void test_summon(bs_test_t *test_ptr)
{
    wlmaker_server_t server = {
        .wl_display_ptr = wl_display_create(),
        .wlr_scene_ptr = wlr_scene_create()
    };
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, server.wl_display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, server.wlr_scene_ptr);
    server.wlr_output_layout_ptr = wlr_output_layout_create(
        server.wl_display_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add_auto(server.wlr_output_layout_ptr, &output);
    struct wlmtk_desktop_style ds = {};
    server.desktop_ptr = wlmtk_desktop_create(
        server.wlr_scene_ptr, &ds, server.wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, server.desktop_ptr);
    struct wlmtk_tile_style tile_style = {};
    wlmtk_workspace_t *ws1_ptr = wlmtk_workspace_create(
        server.wlr_output_layout_ptr, "1", &tile_style);
    wlmtk_workspace_t *ws2_ptr = wlmtk_workspace_create(
        server.wlr_output_layout_ptr, "2", &tile_style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws1_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws2_ptr);
    wlmtk_desktop_add_workspace(server.desktop_ptr, ws1_ptr);
    wlmtk_desktop_add_workspace(server.desktop_ptr, ws2_ptr);
    server.wlr_seat_ptr = wlr_seat_create(server.wl_display_ptr, "seat0");
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, server.wlr_seat_ptr);
    // The cursor (at 0, 0) gets a layout of its own, without the output: A
    // test output cannot hold a cursor.
    struct wlr_output_layout *cursor_layout_ptr = wlr_output_layout_create(
        server.wl_display_ptr);
    struct wlmim_cursor_style cs = { .name_ptr = "default", .size = 24 };
    server.input_manager_ptr = wlmim_input_manager_create(
        server.wl_display_ptr, NULL, cursor_layout_ptr,
        server.wlr_seat_ptr, NULL, &cs, NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, server.input_manager_ptr);

    wlmtk_window_style_ref_t *wsr = wlmtk_window_style_to_ref(
        wlmtk_window_style_create());
    wlmtk_menu_style_ref_t *msr = wlmtk_menu_style_to_ref(
        wlmtk_menu_style_create());
    wlmaker_root_menu_t *rm_ptr = wlmaker_root_menu_create(
        &server, NULL, wsr, msr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, rm_ptr);
    wlmtk_menu_t *m_ptr = wlmaker_root_menu_menu(rm_ptr);
    wlmtk_window_t *w_ptr = wlmaker_root_menu_window(rm_ptr);

    // Opens; again, closes (Window Maker).
    wlmaker_root_menu_summon(rm_ptr, WLMTK_MENU_MODE_NORMAL, 0);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_menu_is_open(m_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, ws1_ptr, wlmtk_window_get_workspace(w_ptr));
    wlmaker_root_menu_summon(rm_ptr, WLMTK_MENU_MODE_NORMAL, 0);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_menu_is_open(m_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, NULL, wlmtk_window_get_workspace(w_ptr));

    // Left open on another workspace: Opens on the current one.
    wlmaker_root_menu_summon(rm_ptr, WLMTK_MENU_MODE_NORMAL, 0);
    wlmtk_desktop_switch_to_next_workspace(server.desktop_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, ws2_ptr, wlmtk_desktop_get_current_workspace(
                          server.desktop_ptr));
    wlmaker_root_menu_summon(rm_ptr, WLMTK_MENU_MODE_NORMAL, 0);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_menu_is_open(m_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, ws2_ptr, wlmtk_window_get_workspace(w_ptr));

    // Behind a window: Comes to the top, open.
    wlmtk_window_t *other_ptr = wlmtk_test_window_create(NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, other_ptr);
    wlmtk_workspace_map_window(ws2_ptr, other_ptr);
    bs_dllist_t *wl_ptr = wlmtk_workspace_get_windows_dllist(ws2_ptr);
    BS_TEST_VERIFY_EQ(test_ptr, wlmtk_dlnode_from_window(other_ptr),
                      wl_ptr->head_ptr);
    wlmaker_root_menu_summon(rm_ptr, WLMTK_MENU_MODE_NORMAL, 0);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_menu_is_open(m_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, wlmtk_dlnode_from_window(w_ptr),
                      wl_ptr->head_ptr);

    // The button, on a menu that is seen: Opens it at the pointer.
    wlmaker_root_menu_summon(rm_ptr, WLMTK_MENU_MODE_RIGHTCLICK, BTN_RIGHT);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_menu_is_open(m_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, WLMTK_MENU_MODE_RIGHTCLICK,
                      wlmtk_menu_get_mode(m_ptr));
    wlmtk_menu_set_open(m_ptr, false);
    wlmaker_root_menu_summon(rm_ptr, WLMTK_MENU_MODE_NORMAL, 0);

    // Pinned and seen: The key opens it at the pointer, unpinned.
    rm_ptr->pinned = true;
    wlmaker_root_menu_summon(rm_ptr, WLMTK_MENU_MODE_NORMAL, 0);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_menu_is_open(m_ptr));
    BS_TEST_VERIFY_FALSE(test_ptr, rm_ptr->pinned);
    // Pinned on another workspace: Comes here.
    rm_ptr->pinned = true;
    wlmtk_desktop_switch_to_previous_workspace(server.desktop_ptr);
    wlmaker_root_menu_summon(rm_ptr, WLMTK_MENU_MODE_NORMAL, 0);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_menu_is_open(m_ptr));
    BS_TEST_VERIFY_EQ(test_ptr, ws1_ptr, wlmtk_window_get_workspace(w_ptr));

    // Off every output (eg. its monitor went away): Opens again, on it.
    wlmtk_workspace_set_window_position(ws1_ptr, w_ptr, 5000, 5000);
    wlmaker_root_menu_summon(rm_ptr, WLMTK_MENU_MODE_NORMAL, 0);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_menu_is_open(m_ptr));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_element(w_ptr)->x < 1024);

    wlmtk_menu_set_open(m_ptr, false);
    BS_TEST_VERIFY_EQ(test_ptr, NULL, wlmtk_window_get_workspace(w_ptr));
    wlmtk_workspace_unmap_window(ws2_ptr, other_ptr);
    wlmtk_window_destroy(other_ptr);
    wlmaker_root_menu_destroy(rm_ptr);
    wlmtk_window_style_ref_release(wsr);
    wlmtk_menu_style_ref_release(msr);
    wlmim_input_manager_destroy(server.input_manager_ptr);
    wlr_output_layout_destroy(cursor_layout_ptr);
    wlr_seat_destroy(server.wlr_seat_ptr);
    wlmtk_desktop_remove_workspace(server.desktop_ptr, ws2_ptr);
    wlmtk_workspace_destroy(ws2_ptr);
    wlmtk_desktop_remove_workspace(server.desktop_ptr, ws1_ptr);
    wlmtk_workspace_destroy(ws1_ptr);
    wlmtk_desktop_destroy(server.desktop_ptr);
    wl_display_destroy(server.wl_display_ptr);
    wlr_scene_node_destroy(&server.wlr_scene_ptr->tree.node);
}

/* == End of root_menu.c =================================================== */
