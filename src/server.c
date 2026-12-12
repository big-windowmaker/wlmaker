/* ========================================================================= */
/**
 * @file server.c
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

#include "server.h"

#include "dnd.h"

#include <inttypes.h>
#include <libbase/libbase.h>
#include <libbase/plist.h>
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wayland-server-core.h>
#define WLR_USE_UNSTABLE
#include <wlr/backend.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_dialog_v1.h>
#include <wlr/types/wlr_xdg_toplevel_tag_v1.h>
#undef WLR_USE_UNSTABLE

#include "action.h"
#include "default_configuration.h"
#include "input/manager.h"
#include "task_list.h"
#include "toolkit/toolkit.h"
#include "workspace_manager.h"
#include "toplevel_tracker.h"
#include "xdg_toplevel.h"
#include "zones.h"

/* == Declarations ========================================================= */

/** Name of the "seat". */
static const char             *seat_name_ptr = "seat0";

static bool _wlmaker_server_axis_filter(
    void *ud_ptr,
    const struct wlr_pointer_axis_event *wlr_pointer_axis_event_ptr,
    uint32_t modifiers);
static void _wlmaker_server_unclaimed_axis_event_handler(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_server_unclaimed_button_event_handler(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_server_handle_dock_fx_theme_changed(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_server_handle_input_activity(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static bool _wlmaker_server_task_list_key(xkb_keysym_t keysym,
                                          uint32_t modifiers,
                                          void *ud_ptr);
static void _wlmaker_server_end_task_list(wlmaker_server_t *server_ptr,
                                          bool commit);
static void _wlmaker_server_handle_deactivate_task_list(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void handle_request_set_selection(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void handle_request_set_primary_selection(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_server_handle_xdg_activation_request_activate(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_server_handle_xdg_activation_new_token(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmaker_server_log_protocol_error(
    void *ud_ptr,
    enum wl_protocol_logger_type direction,
    const struct wl_protocol_logger_message *message_ptr);

/** Listener for `new_token` of `wlr_xdg_activation_v1` (one server). */
static struct wl_listener _xdg_activation_new_token_listener;
/** Marks a token that stems from input on a focused surface. */
static char _xdg_activation_from_input;

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmaker_server_t *wlmaker_server_create(
    bspl_dict_t *config_dict_ptr,
    wlm_util_files_t *files_ptr,
    wlmaker_config_style_t *style_ptr,
    const wlmaker_server_options_t *options_ptr)
{
    wlmaker_server_t *server_ptr = logged_calloc(1, sizeof(wlmaker_server_t));
    if (NULL == server_ptr) return NULL;
    server_ptr->options_ptr = options_ptr;
    server_ptr->files_ptr = files_ptr;
    server_ptr->style_ptr = style_ptr;

    server_ptr->config_dict_ptr = bspl_dict_ref(config_dict_ptr);
    if (NULL == server_ptr->config_dict_ptr) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    wl_signal_init(&server_ptr->task_list_enabled_event);
    wl_signal_init(&server_ptr->task_list_disabled_event);

    wl_signal_init(&server_ptr->window_created_event);
    wl_signal_init(&server_ptr->window_destroyed_event);
    wl_signal_init(&server_ptr->theme_changed_event);

    // Prepare display and socket.
    server_ptr->wl_display_ptr = wl_display_create();
    if (NULL == server_ptr->wl_display_ptr) {
        bs_log(BS_ERROR, "Failed wl_display_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }
    // A protocol error disconnects the client, and libwayland only logs
    // "error in client communication": Log the error itself. (2026-11-20:
    // the Dock and the Clip's launchers went away like that, cause unknown.)
    server_ptr->protocol_logger_ptr = wl_display_add_protocol_logger(
        server_ptr->wl_display_ptr, _wlmaker_server_log_protocol_error, NULL);
    server_ptr->wl_socket_name_ptr = wl_display_add_socket_auto(
        server_ptr->wl_display_ptr);
    if (NULL == server_ptr->wl_socket_name_ptr) {
        bs_log(BS_ERROR, "Failed wl_display_add_socket_auto()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->wlr_viewporter_ptr = wlr_viewporter_create(
        server_ptr->wl_display_ptr);
    if (NULL == server_ptr->wlr_viewporter_ptr) {
        bs_log(BS_ERROR, "Failed wlr_viewporter_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->wlr_fractional_scale_manager_ptr =
        wlr_fractional_scale_manager_v1_create(server_ptr->wl_display_ptr, 1);
    if (NULL == server_ptr->wlr_fractional_scale_manager_ptr) {
        bs_log(BS_ERROR, "Failed wlr_fractional_scale_manager_v1_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    // Configure the seat, which is the potential set of input devices operated
    // by one user at a computer's "seat".
    server_ptr->wlr_seat_ptr = wlr_seat_create(
        server_ptr->wl_display_ptr, seat_name_ptr);
    if (NULL == server_ptr->wlr_seat_ptr) {
        bs_log(BS_ERROR, "Failed wlr_seat_create()");
        wlmaker_server_destroy(server_ptr);
    }

    // The scene graph.
    server_ptr->wlr_scene_ptr = wlr_scene_create();
    if (NULL == server_ptr->wlr_scene_ptr) {
        bs_log(BS_ERROR, "Failed wlr_scene_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->wlr_output_layout_ptr = wlr_output_layout_create(
        server_ptr->wl_display_ptr);
    if (NULL == server_ptr->wlr_output_layout_ptr) {
        bs_log(BS_ERROR, "Failed wlr_output_layout_create(%p)",
               server_ptr->wl_display_ptr);
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    char *f = wlm_util_files_xdg_config_fname(
        server_ptr->files_ptr, "OutputState.plist");
    if (NULL == f) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }
    server_ptr->backend_ptr = wlmbe_backend_create(
        server_ptr->wl_display_ptr,
        server_ptr->wlr_scene_ptr,
        server_ptr->wlr_output_layout_ptr,
        server_ptr->options_ptr->width,
        server_ptr->options_ptr->height,
        server_ptr->config_dict_ptr,
        f);
    free(f);
    if (NULL == server_ptr->backend_ptr) {
        bs_log(BS_ERROR, "Failed wlmbe_backend_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    // desktop element.
    server_ptr->desktop_ptr = wlmtk_desktop_create(
        server_ptr->wlr_scene_ptr,
        &server_ptr->style_ptr->desktop,
        server_ptr->wlr_output_layout_ptr);
    if (NULL == server_ptr->desktop_ptr) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }
    wlmaker_server_configure_desktop(server_ptr, server_ptr->config_dict_ptr);

    server_ptr->workspace_manager_ptr = wlm_workspace_manager_create(
        server_ptr->wl_display_ptr,
        server_ptr->wlr_output_layout_ptr,
        server_ptr->desktop_ptr);
    if (NULL == server_ptr->workspace_manager_ptr) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    // root element wrapper.
    server_ptr->root_ptr = wlmtk_root_create(
        wlmtk_desktop_element(server_ptr->desktop_ptr),
        server_ptr->wlr_output_layout_ptr);
    if (NULL == server_ptr->root_ptr) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }
    wlmtk_util_connect_listener_signal(
        &wlmtk_root_events(server_ptr->root_ptr)->unclaimed_button_event,
        &server_ptr->unclaimed_button_event_listener,
        _wlmaker_server_unclaimed_button_event_handler);
    wlmtk_util_connect_listener_signal(
        &wlmtk_root_events(server_ptr->root_ptr)->unclaimed_axis_event,
        &server_ptr->unclaimed_axis_event_listener,
        _wlmaker_server_unclaimed_axis_event_handler);

    // Effects of Dock and Clip: Above the desktop.
    server_ptr->dock_fx_ptr = wlmaker_dock_fx_create(
        &server_ptr->wlr_scene_ptr->tree,
        wl_display_get_event_loop(server_ptr->wl_display_ptr));
    if (NULL == server_ptr->dock_fx_ptr) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }
    wlmaker_dock_fx_set_balloon_style(
        server_ptr->dock_fx_ptr, &style_ptr->balloon);
    wlmtk_util_connect_listener_signal(
        &server_ptr->theme_changed_event,
        &server_ptr->dock_fx_theme_changed_listener,
        _wlmaker_server_handle_dock_fx_theme_changed);

    // Drag and drop of clients: The dragged icons are above all.
    server_ptr->dnd_ptr = wlmaker_dnd_create(
        server_ptr, &server_ptr->wlr_scene_ptr->tree);
    if (NULL == server_ptr->dnd_ptr) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->input_manager_ptr = wlmim_input_manager_create(
        server_ptr->wl_display_ptr,
        wlmbe_backend_wlr(server_ptr->backend_ptr),
        server_ptr->wlr_output_layout_ptr,
        server_ptr->wlr_seat_ptr,
        server_ptr->config_dict_ptr,
        &style_ptr->cursor,
        server_ptr->root_ptr);
    if (NULL == server_ptr->input_manager_ptr) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }
    // Wheel bindings (eg. Ctrl+Alt+wheel to zoom), and the zoom's pointer.
    wlmim_set_axis_filter(
        server_ptr->input_manager_ptr,
        _wlmaker_server_axis_filter,
        server_ptr);
    wlmbe_zoom_set_cursor(
        wlmbe_backend_zoom(server_ptr->backend_ptr),
        wlmim_wlr_cursor(server_ptr->input_manager_ptr));
    wlmtk_util_connect_listener_signal(
        &wlmim_events(server_ptr->input_manager_ptr)->deactivate_task_list,
        &server_ptr->deactivate_task_list_listener,
        _wlmaker_server_handle_deactivate_task_list);
    wlmtk_util_connect_listener_signal(
        &wlmim_events(server_ptr->input_manager_ptr)->activity,
        &server_ptr->input_activity_listener,
        _wlmaker_server_handle_input_activity);

    // Session lock manager.
    server_ptr->lock_mgr_ptr = wlmaker_lock_mgr_create(server_ptr);
    if (NULL == server_ptr->lock_mgr_ptr) {
        bs_log(BS_ERROR, "Failed wlmaker_lock_mgr_create(%p)", server_ptr);
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    // Idle monitor.
    server_ptr->idle_monitor_ptr = wlmaker_idle_monitor_create(server_ptr);
    if (NULL == server_ptr->idle_monitor_ptr) {
        bs_log(BS_ERROR, "Failed wlmaker_idle_monitor_create(%p)", server_ptr);
        return NULL;
    }

    // The below clipboard-related helpers all setup a listener |display_destroy|
    // for freeing the assets held via the respective create() calls. Hence no
    // need to call a clean-up method from our end.
    server_ptr->wlr_data_device_manager_ptr = wlr_data_device_manager_create(
        server_ptr->wl_display_ptr);
    if (NULL == server_ptr->wlr_data_device_manager_ptr) {
        bs_log(BS_ERROR, "Failed wlr_data_device_manager_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }
    server_ptr->wlr_primary_selection_v1_device_manager_ptr =
        wlr_primary_selection_v1_device_manager_create(
            server_ptr->wl_display_ptr);
    if (NULL == server_ptr->wlr_primary_selection_v1_device_manager_ptr) {
        bs_log(BS_ERROR, "Failed wlr_primary_selection_v1_device_manager_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }
    server_ptr->wlr_data_control_manager_v1_ptr =
        wlr_data_control_manager_v1_create(server_ptr->wl_display_ptr);
    if (NULL == server_ptr->wlr_data_control_manager_v1_ptr) {
        bs_log(BS_ERROR, "Failed wlr_data_control_manager_v1_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    wlmtk_util_connect_listener_signal(
        &server_ptr->wlr_seat_ptr->events.request_set_selection,
        &server_ptr->request_set_selection_listener,
        handle_request_set_selection);
    wlmtk_util_connect_listener_signal(
        &server_ptr->wlr_seat_ptr->events.request_set_primary_selection,
        &server_ptr->request_set_primary_selection_listener,
        handle_request_set_primary_selection);

    server_ptr->xdg_shell_ptr = wlmaker_xdg_shell_create(server_ptr);
    if (NULL == server_ptr->xdg_shell_ptr) {
        bs_log(BS_ERROR, "Failed wlmaker_xdg_shell_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->xdg_decoration_manager_ptr =
        wlmaker_xdg_decoration_manager_create(
            server_ptr->wl_display_ptr,
            server_ptr->config_dict_ptr);
    if (NULL == server_ptr->xdg_decoration_manager_ptr) {
        bs_log(BS_ERROR,
               "Failed wlmaker_xdg_decoration_manager_create(%p, %p)",
               server_ptr->wl_display_ptr,
               server_ptr->config_dict_ptr);
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    // Toplevel tags and dialog hints: Offered, not used yet. KDE's window
    // system plugin (KF6) takes them for granted and crashed without them
    // (Spectacle, as it shows its window).
    if (NULL == wlr_xdg_toplevel_tag_manager_v1_create(
            server_ptr->wl_display_ptr, 1)) {
        bs_log(BS_WARNING, "Failed wlr_xdg_toplevel_tag_manager_v1_create()");
    }
    if (NULL == wlr_xdg_wm_dialog_v1_create(server_ptr->wl_display_ptr, 1)) {
        bs_log(BS_WARNING, "Failed wlr_xdg_wm_dialog_v1_create()");
    }

    server_ptr->wlr_xdg_activation_v1_ptr = wlr_xdg_activation_v1_create(
        server_ptr->wl_display_ptr);
    if (NULL == server_ptr->wlr_xdg_activation_v1_ptr) {
        bs_log(BS_ERROR, "Failed wlr_xdg_activation_v1_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }
    wlmtk_util_connect_listener_signal(
        &server_ptr->wlr_xdg_activation_v1_ptr->events.request_activate,
        &server_ptr->xdg_activation_request_activate_listener,
        _wlmaker_server_handle_xdg_activation_request_activate);
    wlmtk_util_connect_listener_signal(
        &server_ptr->wlr_xdg_activation_v1_ptr->events.new_token,
        &_xdg_activation_new_token_listener,
        _wlmaker_server_handle_xdg_activation_new_token);

    server_ptr->layer_shell_ptr = wlmaker_layer_shell_create(server_ptr);
    if (NULL == server_ptr->layer_shell_ptr) {
        bs_log(BS_ERROR, "Failed wlmaker_layer_shell_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->icon_manager_ptr = wlmaker_icon_manager_create(
        server_ptr->wl_display_ptr, server_ptr);
    if (NULL == server_ptr->icon_manager_ptr) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->input_observation_manager_ptr =
        wlmaker_input_observation_manager_create(
            server_ptr->wl_display_ptr,
            server_ptr->wlr_seat_ptr,
            wlmim_wlr_cursor(server_ptr->input_manager_ptr));
    if (NULL == server_ptr->input_observation_manager_ptr) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    if (server_ptr->options_ptr->start_xwayland) {
        server_ptr->xwl_ptr = wlmaker_xwl_create(server_ptr);
        if (NULL == server_ptr->xwl_ptr) {
            wlmaker_server_destroy(server_ptr);
            return NULL;
        }
    }

    server_ptr->toplevel_tracker_ptr = wlmaker_toplevel_tracker_create(
        server_ptr->wl_display_ptr);
    if (NULL == server_ptr->toplevel_tracker_ptr) {
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->monitor_ptr = wlm_util_subprocess_monitor_create(
        wl_display_get_event_loop(server_ptr->wl_display_ptr));
    if (NULL == server_ptr->monitor_ptr) {
        bs_log(BS_ERROR, "Failed wlm_util_subprocess_monitor_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->locate_pointer_ptr = wlmaker_locate_pointer_create(
        server_ptr,
        bspl_dict_get_dict(server_ptr->config_dict_ptr, "LocatePointer"));
    if (NULL == server_ptr->locate_pointer_ptr) {
        bs_log(BS_ERROR, "Failed wlmaker_locate_pointer_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->force_close_ptr = wlmaker_force_close_create(
        server_ptr,
        bspl_dict_get_dict(server_ptr->config_dict_ptr, "ForceClose"));
    if (NULL == server_ptr->force_close_ptr) {
        bs_log(BS_ERROR, "Failed wlmaker_force_close_create()");
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    server_ptr->corner_ptr = wlmaker_corner_create(
        bspl_dict_get_dict(server_ptr->config_dict_ptr, "HotCorner"),
        wl_display_get_event_loop(server_ptr->wl_display_ptr),
        server_ptr->wlr_output_layout_ptr,
        wlmim_wlr_cursor(server_ptr->input_manager_ptr),
        &wlmim_events(server_ptr->input_manager_ptr)->cursor_position_updated,
        server_ptr);
    if (NULL == server_ptr->corner_ptr) {
        bs_log(BS_ERROR, "Failed wlmaker_corner_create(%p, %p, %p, %p, %p, %p)",
               bspl_dict_get_dict(server_ptr->config_dict_ptr, "HotCorner"),
               wl_display_get_event_loop(server_ptr->wl_display_ptr),
               server_ptr->wlr_output_layout_ptr,
               wlmim_wlr_cursor(server_ptr->input_manager_ptr),
               &wlmim_events(server_ptr->input_manager_ptr)->cursor_position_updated,
               server_ptr);
        wlmaker_server_destroy(server_ptr);
        return NULL;
    }

    return server_ptr;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_server_reload(wlmaker_server_t *server_ptr)
{
    bs_log(BS_INFO, "Reloading configuration, theme and root menu.");
    bspl_object_t *object_ptr = wlmaker_config_object_load(
        server_ptr->files_ptr,
        "wlmaker config",
        server_ptr->config_fname_ptr,
        "Config.plist",
        embedded_binary_default_configuration_data,
        embedded_binary_default_configuration_size);
    bspl_dict_t *config_dict_ptr = bspl_dict_from_object(object_ptr);
    if (NULL == config_dict_ptr) {
        bs_log(BS_ERROR, "Failed to reload the configuration, keeping it.");
        if (NULL != object_ptr) bspl_object_unref(object_ptr);
        return false;
    }
    bool rv = true;

    if (!wlmaker_server_bind_keys(server_ptr, config_dict_ptr)) rv = false;
    if (!wlmim_input_manager_reconfigure(
            server_ptr->input_manager_ptr, config_dict_ptr)) rv = false;
    if (!wlmbe_zoom_configure(
            wlmbe_backend_zoom(server_ptr->backend_ptr),
            bspl_dict_get_dict(config_dict_ptr, "Zoom"))) rv = false;
    wlmaker_server_configure_desktop(server_ptr, config_dict_ptr);
    if (NULL != server_ptr->xdg_decoration_manager_ptr &&
        !wlmaker_xdg_decoration_manager_reconfigure(
            server_ptr->xdg_decoration_manager_ptr, config_dict_ptr)) {
        rv = false;
    }
    if (NULL != server_ptr->locate_pointer_ptr &&
        !wlmaker_locate_pointer_reconfigure(
            server_ptr->locate_pointer_ptr,
            bspl_dict_get_dict(config_dict_ptr, "LocatePointer"))) {
        rv = false;
    }
    if (NULL != server_ptr->force_close_ptr &&
        !wlmaker_force_close_reconfigure(
            server_ptr->force_close_ptr,
            bspl_dict_get_dict(config_dict_ptr, "ForceClose"))) {
        rv = false;
    }
    bspl_dict_t *corner_dict_ptr = bspl_dict_get_dict(
        config_dict_ptr, "HotCorner");
    if (NULL != server_ptr->corner_ptr && NULL != corner_dict_ptr &&
        !wlmaker_corner_reconfigure(server_ptr->corner_ptr, corner_dict_ptr)) {
        rv = false;
    }

    bspl_dict_unref(server_ptr->config_dict_ptr);
    server_ptr->config_dict_ptr = config_dict_ptr;

    // Theme: As on start, the `--theme_file` argument or 'ThemeFile'.
    const char *theme_fname_ptr = server_ptr->theme_fname_ptr;
    if (NULL == theme_fname_ptr) {
        theme_fname_ptr = bspl_dict_get_string_value(
            config_dict_ptr, "ThemeFile");
    }
    if (!wlmaker_action_theme_load_from_file(server_ptr, theme_fname_ptr)) {
        bs_log(BS_WARNING, "Failed to reload the theme, keeping it.");
        rv = false;
    }

    // Root menu, after the theme: It takes the current styles.
    if (!wlmaker_root_menu_reload(
            server_ptr, server_ptr->root_menu_fname_ptr)) rv = false;
    return rv;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_server_bind_keys(
    wlmaker_server_t *server_ptr,
    bspl_dict_t *config_dict_ptr)
{
    wlmaker_action_handle_t *handle_ptr = wlmaker_action_bind_keys(
        server_ptr,
        bspl_dict_get_dict(config_dict_ptr, wlmaker_action_config_dict_key),
        server_ptr->options_ptr->bind_with_logo);
    if (NULL == handle_ptr) {
        bs_log(BS_WARNING, "Failed to bind keys, keeping the key bindings.");
        return false;
    }

    const char *profile_ptr = wlmaker_zones_key_profile(server_ptr->zones_ptr);
    if (NULL != profile_ptr) {
        bspl_object_t *object_ptr = bspl_create_object_from_plist_string(
            profile_ptr);
        bspl_dict_t *dict_ptr = bspl_dict_from_object(object_ptr);
        if (NULL == dict_ptr ||
            !wlmaker_action_bind_more_keys(handle_ptr, dict_ptr)) {
            bs_log(BS_WARNING, "Failed to bind the keys of the zones profile");
        }
        bspl_object_unref(object_ptr);
    }

    if (NULL != server_ptr->action_handle_ptr) {
        wlmaker_action_unbind_keys(server_ptr->action_handle_ptr);
    }
    server_ptr->action_handle_ptr = handle_ptr;
    return true;
}

/* ------------------------------------------------------------------------- */
void wlmaker_server_configure_desktop(
    wlmaker_server_t *server_ptr,
    bspl_dict_t *config_dict_ptr)
{
    const char *placement_ptr = bspl_dict_get_string_value(
        config_dict_ptr, "WindowPlacement");
    wlmtk_window_placement_t placement = WLMTK_WINDOW_PLACEMENT_SMART;
    if (NULL != placement_ptr) {
        if (0 == strcasecmp(placement_ptr, "Center")) {
            placement = WLMTK_WINDOW_PLACEMENT_CENTER;
        } else if (0 != strcasecmp(placement_ptr, "Smart")) {
            bs_log(BS_WARNING, "Unknown WindowPlacement \"%s\", using Smart.",
                   placement_ptr);
        }
    }
    wlmtk_desktop_set_window_placement(server_ptr->desktop_ptr, placement);

    // Window Maker's ViKeyMenus (WPrefs > Teclado).
    const char *vi_ptr = bspl_dict_get_string_value(
        config_dict_ptr, "ViKeyMenus");
    wlmtk_menu_set_vi_keys(
        NULL != vi_ptr && (0 == strcasecmp(vi_ptr, "Yes") ||
                           0 == strcasecmp(vi_ptr, "True")));

    const char *focus_ptr = bspl_dict_get_string_value(
        config_dict_ptr, "FocusMode");
    bool follows = false;
    if (NULL != focus_ptr) {
        if (0 == strcasecmp(focus_ptr, "Sloppy")) {
            follows = true;
        } else if (0 != strcasecmp(focus_ptr, "Click")) {
            bs_log(BS_WARNING, "Unknown FocusMode \"%s\", using Click.",
                   focus_ptr);
        }
    }
    wlmtk_desktop_set_focus_follows_pointer(server_ptr->desktop_ptr, follows);

    uint64_t msec = 0;
    bspl_dict_t *mouse_dict_ptr = bspl_dict_get_dict(config_dict_ptr, "Mouse");
    const char *msec_ptr = bspl_dict_get_string_value(
        mouse_dict_ptr, "DoubleClickTime");
    if (NULL != msec_ptr && !bs_strconvert_uint64(msec_ptr, &msec, 10)) {
        bs_log(BS_WARNING, "Invalid Mouse.DoubleClickTime \"%s\"", msec_ptr);
        msec = 0;
    }
    wlmtk_titlebar_set_double_click_msec(msec);
}

/* ------------------------------------------------------------------------- */
void wlmaker_server_destroy(wlmaker_server_t *server_ptr)
{
    wlmaker_context_menu_cancel(server_ptr, NULL);
    if (NULL != server_ptr->state_fname_ptr) {
        free(server_ptr->state_fname_ptr);
        server_ptr->state_fname_ptr = NULL;
    }
    if (NULL != server_ptr->root_menu_ptr) {
        wlmaker_root_menu_destroy(server_ptr->root_menu_ptr);
        server_ptr->root_menu_ptr = NULL;
    }

    // We don't destroy a few of the handlers, since wlroots will crash if
    // they are destroyed -- and apparently, wlroots cleans them up anyway.
    // These are:
    // * server_ptr->wlr_seat_ptr
    // * server_ptr->wlr_backend_ptr
    // * server_ptr->wlr_scene_ptr  (there is no "destroy" function)
    if (NULL != server_ptr->corner_ptr) {
        wlmaker_corner_destroy(server_ptr->corner_ptr);
        server_ptr->corner_ptr = NULL;
    }
    if (NULL != server_ptr->locate_pointer_ptr) {
        wlmaker_locate_pointer_destroy(server_ptr->locate_pointer_ptr);
        server_ptr->locate_pointer_ptr = NULL;
    }
    if (NULL != server_ptr->force_close_ptr) {
        wlmaker_force_close_destroy(server_ptr->force_close_ptr);
        server_ptr->force_close_ptr = NULL;
    }

    if (NULL != server_ptr->monitor_ptr) {
        wlm_util_subprocess_monitor_destroy(server_ptr->monitor_ptr);
        server_ptr->monitor_ptr =NULL;
    }

    if (NULL != server_ptr->xwl_ptr) {
        wlmaker_xwl_destroy(server_ptr->xwl_ptr);
        server_ptr->xwl_ptr = NULL;
    }

    if (NULL != server_ptr->input_observation_manager_ptr) {
        wlmaker_input_observation_manager_destroy(
            server_ptr->input_observation_manager_ptr);
        server_ptr->input_observation_manager_ptr = NULL;
    }

    if (NULL != server_ptr->icon_manager_ptr) {
        wlmaker_icon_manager_destroy(server_ptr->icon_manager_ptr);
        server_ptr->icon_manager_ptr = NULL;
    }

    if (NULL != server_ptr->layer_shell_ptr) {
        wlmaker_layer_shell_destroy(server_ptr->layer_shell_ptr);
        server_ptr->layer_shell_ptr = NULL;
    }

    // The activation manager is destroyed along with the display.
    wlmtk_util_disconnect_listener(
        &server_ptr->xdg_activation_request_activate_listener);
    wlmtk_util_disconnect_listener(&_xdg_activation_new_token_listener);

    if (NULL != server_ptr->xdg_decoration_manager_ptr) {
        wlmaker_xdg_decoration_manager_destroy(
            server_ptr->xdg_decoration_manager_ptr);
        server_ptr->xdg_decoration_manager_ptr = NULL;
    }

    if (NULL != server_ptr->xdg_shell_ptr) {
        wlmaker_xdg_shell_destroy(server_ptr->xdg_shell_ptr);
        server_ptr->xdg_shell_ptr = NULL;
    }

    if (NULL != server_ptr->protocol_logger_ptr) {
        wl_protocol_logger_destroy(server_ptr->protocol_logger_ptr);
        server_ptr->protocol_logger_ptr = NULL;
    }
    if (NULL != server_ptr->wl_display_ptr) {
        wl_display_destroy_clients(server_ptr->wl_display_ptr);
        server_ptr->wl_display_ptr = NULL;
    }

    if (NULL != server_ptr->idle_monitor_ptr) {
        wlmaker_idle_monitor_destroy(server_ptr->idle_monitor_ptr);
        server_ptr->idle_monitor_ptr = NULL;
    }

    if (NULL != server_ptr->lock_mgr_ptr) {
        wlmaker_lock_mgr_destroy(server_ptr->lock_mgr_ptr);
        server_ptr->lock_mgr_ptr = NULL;
    }

    if (NULL != server_ptr->input_manager_ptr) {
        wlmtk_util_disconnect_listener(
            &server_ptr->deactivate_task_list_listener);
        wlmtk_util_disconnect_listener(
            &server_ptr->input_activity_listener);
        wlmim_input_manager_destroy(server_ptr->input_manager_ptr);
        server_ptr->input_manager_ptr = NULL;
    }

    if (NULL != server_ptr->dock_fx_ptr) {
        wlmtk_util_disconnect_listener(
            &server_ptr->dock_fx_theme_changed_listener);
        wlmaker_dock_fx_destroy(server_ptr->dock_fx_ptr);
        server_ptr->dock_fx_ptr = NULL;
    }
    if (NULL != server_ptr->dnd_ptr) {
        wlmaker_dnd_destroy(server_ptr->dnd_ptr);
        server_ptr->dnd_ptr = NULL;
    }

    if (NULL != server_ptr->root_ptr) {
        wlmtk_util_disconnect_listener(
            &server_ptr->unclaimed_button_event_listener);
        wlmtk_util_disconnect_listener(
            &server_ptr->unclaimed_axis_event_listener);
        wlmtk_root_destroy(server_ptr->root_ptr);
        server_ptr->root_ptr = NULL;
    }

    if (NULL != server_ptr->workspace_manager_ptr) {
        wlm_workspace_manager_destroy(server_ptr->workspace_manager_ptr);
        server_ptr->workspace_manager_ptr = NULL;
    }

    if (NULL != server_ptr->desktop_ptr) {
        wlmtk_desktop_destroy(server_ptr->desktop_ptr);
        server_ptr->desktop_ptr = NULL;
    }

    if (NULL != server_ptr->backend_ptr) {
        wlmbe_backend_destroy(server_ptr->backend_ptr);
        server_ptr->backend_ptr = NULL;
    }

    if (NULL != server_ptr->wl_display_ptr) {
        wl_display_destroy(server_ptr->wl_display_ptr);
        server_ptr->wl_display_ptr = NULL;
    }

    if (NULL != server_ptr->config_dict_ptr) {
        bspl_dict_unref(server_ptr->config_dict_ptr);
        server_ptr->config_dict_ptr = NULL;
    }

    if (NULL != server_ptr->files_ptr) {
        wlm_util_files_destroy(server_ptr->files_ptr);
        server_ptr->files_ptr = NULL;
    }

    free(server_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_server_task_list_begin(wlmaker_server_t *server_ptr)
{
    if (server_ptr->task_list_enabled) return;
    server_ptr->task_list_origin_ptr = wlmtk_workspace_get_activated_window(
        wlmtk_desktop_get_current_workspace(server_ptr->desktop_ptr));
}

/* ------------------------------------------------------------------------- */
void wlmaker_server_activate_task_list(wlmaker_server_t *server_ptr)
{
    server_ptr->task_list_enabled = true;
    // The switch panel's keys (Esc, Enter, arrows, Home, End): Not for the
    // application under it.
    if (!server_ptr->task_list_grab && NULL != server_ptr->input_manager_ptr) {
        wlmim_set_key_grab(server_ptr->input_manager_ptr,
                           _wlmaker_server_task_list_key, server_ptr);
        server_ptr->task_list_grab = true;
    }
    wl_signal_emit(&server_ptr->task_list_enabled_event, NULL);
}

/* ------------------------------------------------------------------------- */
/**
 * Closes the task list. Committed (Alt released, Enter): The selected window
 * is raised (restored if minimized). Cancelled (Esc): The window active when
 * the cycle began is activated again, not raised, as on Window Maker.
 */
void _wlmaker_server_end_task_list(wlmaker_server_t *server_ptr, bool commit)
{
    if (!server_ptr->task_list_enabled) return;
    server_ptr->task_list_enabled = false;
    if (server_ptr->task_list_grab) {
        wlmim_set_key_grab(server_ptr->input_manager_ptr, NULL, NULL);
        server_ptr->task_list_grab = false;
    }
    wl_signal_emit(&server_ptr->task_list_disabled_event, NULL);

    wlmtk_workspace_t *workspace_ptr =
        wlmtk_desktop_get_current_workspace(server_ptr->desktop_ptr);
    wlmtk_window_t *origin_ptr = server_ptr->task_list_origin_ptr;
    server_ptr->task_list_origin_ptr = NULL;
    if (NULL == workspace_ptr) return;
    if (!commit) {
        // Only if it is still a window of this workspace.
        for (bs_dllist_node_t *d =
                 wlmtk_workspace_get_windows_dllist(workspace_ptr)->head_ptr;
             NULL != d; d = d->next_ptr) {
            if (wlmtk_window_from_dlnode(d) == origin_ptr) {
                wlmtk_workspace_activate_window(workspace_ptr, origin_ptr);
                break;
            }
        }
        return;
    }
    wlmtk_window_t *window_ptr =
        wlmtk_workspace_get_activated_window(workspace_ptr);
    if (NULL != window_ptr) {
        wlmtk_workspace_raise_window(workspace_ptr, window_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Keys while the task list is shown, as in Window Maker's switch panel: Esc
 * cancels, Enter confirms, the arrows move, Home and End go to the first and
 * last window. Other keys (Tab with the bindings) go on as usual.
 */
bool _wlmaker_server_task_list_key(xkb_keysym_t keysym,
                                   __UNUSED__ uint32_t modifiers,
                                   void *ud_ptr)
{
    wlmaker_server_t *server_ptr = ud_ptr;
    if (!server_ptr->task_list_enabled) return false;
    wlmtk_workspace_t *workspace_ptr =
        wlmtk_desktop_get_current_workspace(server_ptr->desktop_ptr);
    if (NULL == workspace_ptr) return false;
    const bs_dllist_t *windows_ptr =
        wlmtk_workspace_get_windows_dllist(workspace_ptr);
    switch (keysym) {
    case XKB_KEY_Escape:
        _wlmaker_server_end_task_list(server_ptr, false);
        return true;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
        _wlmaker_server_end_task_list(server_ptr, true);
        return true;
    case XKB_KEY_Right:
        wlmtk_workspace_activate_next_window(workspace_ptr);
        break;
    case XKB_KEY_Left:
        wlmtk_workspace_activate_previous_window(workspace_ptr);
        break;
    case XKB_KEY_Home:
    case XKB_KEY_End:
        if (bs_dllist_empty(windows_ptr)) return true;
        wlmtk_workspace_activate_window(
            workspace_ptr, wlmtk_window_from_dlnode(
                XKB_KEY_Home == keysym ?
                windows_ptr->head_ptr : windows_ptr->tail_ptr));
        break;
    default:
        return false;
    }
    wl_signal_emit(&server_ptr->task_list_enabled_event, NULL);
    return true;
}

/* ------------------------------------------------------------------------- */
struct wlr_output *wlmaker_server_get_output_at_cursor(
    wlmaker_server_t *server_ptr)
{
    return wlr_output_layout_output_at(
        server_ptr->wlr_output_layout_ptr,
        wlmim_wlr_cursor(server_ptr->input_manager_ptr)->x,
        wlmim_wlr_cursor(server_ptr->input_manager_ptr)->y);
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/** Handles unclaimed button events: Right 'down' opens root menu. */
void _wlmaker_server_unclaimed_button_event_handler(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmaker_server_t *server_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_server_t, unclaimed_button_event_listener);
    wlmtk_button_event_t *button_event_ptr = data_ptr;

    // A client's popup holds a grab (eg. a menu of a panel): A press on
    // the desktop is outside of the client, so it dismisses the popups. As
    // clicking elsewhere closes menus on X11. Passed to the seat's grab,
    // without a surface in focus: The xdg-shell popup grab ends.
    struct wlr_seat *wlr_seat_ptr = server_ptr->wlr_seat_ptr;
    if (WLMTK_BUTTON_DOWN == button_event_ptr->type &&
        NULL != wlr_seat_ptr &&
        wlr_seat_ptr->pointer_state.grab !=
        wlr_seat_ptr->pointer_state.default_grab) {
        wlr_seat_pointer_notify_clear_focus(wlr_seat_ptr);
        wlr_seat_pointer_notify_button(
            wlr_seat_ptr, button_event_ptr->time_msec,
            button_event_ptr->button, WL_POINTER_BUTTON_STATE_PRESSED);
        wlr_seat_pointer_notify_button(
            wlr_seat_ptr, button_event_ptr->time_msec,
            button_event_ptr->button, WL_POINTER_BUTTON_STATE_RELEASED);
    }

    // WPrefs > Mouse: The button's action on the root window.
    if (WLMTK_BUTTON_DOWN == button_event_ptr->type &&
        NULL != server_ptr->root_menu_ptr &&
        0 == strcasecmp("ApplicationsMenu", wlmaker_server_root_button_action(
                            server_ptr, button_event_ptr->button))) {
        wlmaker_root_menu_summon(server_ptr->root_menu_ptr,
                                 WLMTK_MENU_MODE_RIGHTCLICK,
                                 button_event_ptr->button);
    }
}

/* ------------------------------------------------------------------------- */
const char *wlmaker_server_root_mouse_action(
    wlmaker_server_t *server_ptr,
    const char *key_ptr)
{
    // Window Maker's defaults (WindowMaker domain).
    static const struct { const char *key_ptr; const char *value_ptr; }
    defaults[] = {
        { "LeftButton", "SelectWindows" },
        { "MiddleButton", "WindowListMenu" },
        { "RightButton", "ApplicationsMenu" },
        { "BackwardButton", "None" },
        { "ForwardButton", "None" },
        { "Wheel", "None" },
        { "WheelTilt", "None" },
    };
    bspl_dict_t *dict_ptr = bspl_dict_get_dict(
        server_ptr->config_dict_ptr, "RootMouse");
    if (NULL != dict_ptr) {
        const char *d_ptr = bspl_dict_get_string_value(
            dict_ptr, "DisableActions");
        if (NULL != d_ptr && (0 == strcasecmp(d_ptr, "Yes") ||
                              0 == strcasecmp(d_ptr, "True"))) {
            return "None";
        }
        const char *v_ptr = bspl_dict_get_string_value(dict_ptr, key_ptr);
        if (NULL != v_ptr) return v_ptr;
    }
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); ++i) {
        if (0 == strcmp(defaults[i].key_ptr, key_ptr)) {
            return defaults[i].value_ptr;
        }
    }
    return "None";
}

/* ------------------------------------------------------------------------- */
const char *wlmaker_server_root_button_action(
    wlmaker_server_t *server_ptr,
    uint32_t button)
{
    switch (button) {
    case BTN_LEFT: return wlmaker_server_root_mouse_action(
            server_ptr, "LeftButton");
    case BTN_MIDDLE: return wlmaker_server_root_mouse_action(
            server_ptr, "MiddleButton");
    case BTN_RIGHT: return wlmaker_server_root_mouse_action(
            server_ptr, "RightButton");
    case BTN_SIDE: return wlmaker_server_root_mouse_action(
            server_ptr, "BackwardButton");
    case BTN_EXTRA: return wlmaker_server_root_mouse_action(
            server_ptr, "ForwardButton");
    default: return "None";
    }
}

/* ------------------------------------------------------------------------- */
/**
 * Filters axis events for the wheel bindings: "Ctrl+Alt+WheelUp" = ZoomIn
 * and alike. Before any client sees them; without a matching binding, they
 * go on to the clients as usual.
 */
bool _wlmaker_server_axis_filter(
    void *ud_ptr,
    const struct wlr_pointer_axis_event *wlr_pointer_axis_event_ptr,
    uint32_t modifiers)
{
    wlmaker_server_t *server_ptr = ud_ptr;
    return wlmaker_action_process_axis(
        server_ptr->action_handle_ptr,
        wlr_pointer_axis_event_ptr,
        modifiers);
}

/* ------------------------------------------------------------------------- */
/**
 * Handles unclaimed axis events: The wheel on the root window, as Window
 * Maker's `MouseWheelAction` / `MouseWheelTiltAction`: Up (tilt right) to
 * the next workspace or window, down (tilt left) to the previous one.
 */
void _wlmaker_server_unclaimed_axis_event_handler(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmaker_server_t *server_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_server_t, unclaimed_axis_event_listener);
    struct wlr_pointer_axis_event *ev_ptr = data_ptr;
    bool vertical = WL_POINTER_AXIS_VERTICAL_SCROLL == ev_ptr->orientation;
    const char *action_ptr = wlmaker_server_root_mouse_action(
        server_ptr, vertical ? "Wheel" : "WheelTilt");
    bool workspaces = 0 == strcasecmp(action_ptr, "SwitchWorkspaces");
    bool windows = 0 == strcasecmp(action_ptr, "SwitchWindows");
    if (!workspaces && !windows) return;

    // One step per notch; without notches (touchpad), per 15 units.
    double *acc_ptr = &server_ptr->root_axis_accumulated[vertical ? 0 : 1];
    int steps = 0;
    if (0 != ev_ptr->delta_discrete) {
        *acc_ptr = 0;
        steps = ev_ptr->delta_discrete > 0 ? 1 : -1;
    } else {
        *acc_ptr += ev_ptr->delta;
        if (*acc_ptr >= 15.0 || *acc_ptr <= -15.0) {
            steps = *acc_ptr > 0 ? 1 : -1;
            *acc_ptr = 0;
        }
    }
    if (0 == steps) return;
    // Up (negative) is Window Maker's Button4: next. Tilt right is next.
    bool next = vertical ? steps < 0 : steps > 0;

    if (workspaces) {
        if (next) {
            wlmtk_desktop_switch_to_next_workspace(server_ptr->desktop_ptr);
        } else {
            wlmtk_desktop_switch_to_previous_workspace(server_ptr->desktop_ptr);
        }
        return;
    }
    wlmtk_workspace_t *workspace_ptr =
        wlmtk_desktop_get_current_workspace(server_ptr->desktop_ptr);
    if (next) {
        wlmtk_workspace_activate_next_window(workspace_ptr);
    } else {
        wlmtk_workspace_activate_previous_window(workspace_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** Applies the new theme's balloon colors. */
void _wlmaker_server_handle_dock_fx_theme_changed(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmaker_server_t *server_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_server_t, dock_fx_theme_changed_listener);
    wlmaker_config_style_t *style_ptr = data_ptr;
    wlmaker_dock_fx_set_balloon_style(
        server_ptr->dock_fx_ptr, &style_ptr->balloon);
}

/* ------------------------------------------------------------------------- */
/** Handles input activity: Resets the idle timer. */
void _wlmaker_server_handle_input_activity(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_server_t *server_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_server_t, input_activity_listener);
     wlmaker_idle_monitor_reset(server_ptr->idle_monitor_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles suggestions to deactivate the task list. */
static void _wlmaker_server_handle_deactivate_task_list(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_server_t *server_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_server_t, deactivate_task_list_listener);

    _wlmaker_server_end_task_list(server_ptr, true);
}

/* ------------------------------------------------------------------------- */
/**
 * Approves a client's request to set the clipboard selection.
 *
 * @param listener_ptr
 * @param data_ptr            Points to a struct wlr_seat_request_set_selection_event.
 */
void handle_request_set_selection(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmaker_server_t *server_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_server_t, request_set_selection_listener);
    struct wlr_seat_request_set_selection_event *event_ptr = data_ptr;

    wlr_seat_set_selection(
        server_ptr->wlr_seat_ptr, event_ptr->source, event_ptr->serial);
}

/* ------------------------------------------------------------------------- */
/**
 * Approves a client's request to set the primary selection.
 *
 * @param listener_ptr
 * @param data_ptr        Points to a struct
 *                        wlr_seat_request_set_primary_selection_event.
 */
void handle_request_set_primary_selection(
    struct wl_listener *listener_ptr,    void *data_ptr)
{
    wlmaker_server_t *server_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_server_t, request_set_primary_selection_listener);
    struct wlr_seat_request_set_primary_selection_event *event_ptr = data_ptr;

    wlr_seat_set_primary_selection(
        server_ptr->wlr_seat_ptr, event_ptr->source, event_ptr->serial);
}

/* ------------------------------------------------------------------------- */
/**
 * Handles `request_activate` of `wlr_xdg_activation_v1`: Activates & raises.
 *
 * Only a token that stems from user input is accepted (see
 * @ref _wlmaker_server_handle_xdg_activation_new_token): a click on a
 * notification's action, or on a launcher. Any other request is an
 * application presenting itself on its own (a message arrived): That would
 * take the keyboard from the window in use, mid-word, and close its open
 * menu. Such a request is ignored; the window stays where it is.
 * Windows that are not on the current workspace are left untouched.
 *
 * @param listener_ptr
 * @param data_ptr            Points to a struct
 *                            wlr_xdg_activation_v1_request_activate_event.
 */
void _wlmaker_server_handle_xdg_activation_request_activate(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmaker_server_t *server_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_server_t,
        xdg_activation_request_activate_listener);
    struct wlr_xdg_activation_v1_request_activate_event *event_ptr = data_ptr;

    if (wlmtk_desktop_locked(server_ptr->desktop_ptr)) return;

    wlmtk_window_t *window_ptr = wlmaker_xdg_toplevel_window_from_wlr_surface(
        event_ptr->surface);
    if (NULL == window_ptr) return;

    if (NULL == event_ptr->token ||
        event_ptr->token->data != &_xdg_activation_from_input) {
        bs_log(BS_INFO, "Activation request for window %p without user "
               "input, ignored (focus stealing prevention).", window_ptr);
        return;
    }

    wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(window_ptr);
    if (NULL == workspace_ptr) return;
    if (workspace_ptr != wlmtk_desktop_get_current_workspace(
            server_ptr->desktop_ptr)) {
        bs_log(BS_INFO, "Activation request for window %p on another "
               "workspace, ignored.", window_ptr);
        return;
    }

    wlmtk_workspace_raise_window(workspace_ptr, window_ptr);
    wlmtk_workspace_activate_window(workspace_ptr, window_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Handles `new_token` of `wlr_xdg_activation_v1`: Marks the token as coming
 * from user input when it has both a seat and a surface. wlroots emits
 * `new_token` only after checking, at commit, that the serial was given to
 * the client and that this surface held the keyboard or pointer focus. A
 * seat alone is not enough: Without a surface, wlroots does not check the
 * focus, and an old serial would do. The mark is taken now, because wlroots
 * clears the token's surface when that surface goes away (a notification's
 * balloon closes right after the click on its action).
 *
 * @param listener_ptr
 * @param data_ptr            Points to a struct wlr_xdg_activation_token_v1.
 */
void _wlmaker_server_handle_xdg_activation_new_token(
    __UNUSED__ struct wl_listener *listener_ptr,
    void *data_ptr)
{
    struct wlr_xdg_activation_token_v1 *token_ptr = data_ptr;
    if (NULL != token_ptr->seat && NULL != token_ptr->surface) {
        token_ptr->data = &_xdg_activation_from_input;
    }
}

/* ------------------------------------------------------------------------- */
/** Logs the `wl_display.error` events: The protocol errors sent to clients. */
void _wlmaker_server_log_protocol_error(
    __UNUSED__ void *ud_ptr,
    enum wl_protocol_logger_type direction,
    const struct wl_protocol_logger_message *message_ptr)
{
    if (WL_PROTOCOL_LOGGER_EVENT != direction ||
        0 != strcmp(message_ptr->message->name, "error") ||
        0 != strcmp(wl_resource_get_class(message_ptr->resource),
                    "wl_display") ||
        3 > message_ptr->arguments_count) return;
    pid_t pid = 0;
    wl_client_get_credentials(
        wl_resource_get_client(message_ptr->resource), &pid, NULL, NULL);
    // The object argument of an event is the resource's object.
    struct wl_resource *object_ptr =
        (struct wl_resource *)message_ptr->arguments[0].o;
    const char *text_ptr = message_ptr->arguments[2].s;
    bs_log(BS_WARNING, "Protocol error %"PRIu32" for client (pid %"PRIdMAX
           ") on %s#%"PRIu32": %s",
           message_ptr->arguments[1].u, (intmax_t)pid,
           NULL != object_ptr ? wl_resource_get_class(object_ptr) : "?",
           NULL != object_ptr ? wl_resource_get_id(object_ptr) : 0,
           NULL != text_ptr ? text_ptr : "");
}

/* == End of server.c ====================================================== */
