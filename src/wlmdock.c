/* ========================================================================= */
/**
 * @file wlmdock.c
 *
 * @copyright
 * Copyright (c) 2026 Philipp Kaeser (kaeser@gubbe.ch)
 * Copyright 2026 Google LLC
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

// For `struct ucred`, to find the compositor's process.
#define _GNU_SOURCE

#include <basedir.h>
#include <libbase/libbase.h>
#include <libbase/plist.h>
#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-server-core.h>
#define WLR_USE_UNSTABLE
#include <wlr/backend.h>
#include <wlr/backend/wayland.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/box.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>
#undef WLR_USE_UNSTABLE

#include "config.h"
#include "clip_grid.h"
#include "dock_launchers.h"
#include "dock_position.h"

#include "toolkit/toolkit.h"
#include "util/backtrace.h"
#include "util/files.h"
#include "util/subprocess_monitor.h"
#include "util/version.h"
#include "util/wlr_log.h"
#include "wlclient/layer_shell.h"
#include "wlclient/wlclient.h"

#include "dock/launcher.h"
#include "dock/maintile.h"
#include "i18n.h"
#include "dock/subcompositor.h"
#include "dock/tilebox.h"
#include "dock/toplevel.h"

// TODO(kaeser@gubbe.ch): Move into a shared directory.
#include "../config.h"

/* == Declarations ========================================================= */

/** State of the nested client-backed dock. */
typedef struct {
    /** For tracking toplevels. */
    struct wlmdock_toplevel_tracker *tracker_ptr;

    /** Client wrapper connecting to parent compositor. */
    wlmcl_client_t            *client_ptr;

    /** Layer shell interface. */
    struct zwlr_layer_shell_v1 *layer_shell_ptr;
    /** Parent's display connection. */
    struct wl_display         *remote_display_ptr;

    /** Local Wayland server display. */
    struct wl_display         *local_display_ptr;
    /** The subcompositor. */
    wlmdock_subcompositor_t   *subcompositor_ptr;

    /** Local wlroots backend. */
    struct wlr_backend        *wlr_backend_ptr;
    /** Local renderer. */
    struct wlr_renderer       *wlr_renderer_ptr;
    /** Local allocator. */
    struct wlr_allocator      *wlr_allocator_ptr;
    /** Box holding the tiles. */
    wlmdock_tilebox_t         *tilebox_ptr;

    /** Monitoring for subprocesses. */
    wlm_util_subprocess_monitor_t *subprocess_monitor_ptr;

    /** Event source for monitoring signals via client's signal_fd. */
    struct wl_event_source    *client_signal_event_source_ptr;
    /** Listener for `destroy` of @ref wlmdock_t::wlr_backend_ptr. */
    struct wl_listener        backend_destroy_listener;

    /** Files handle, for (re-)loading and storing the state. */
    wlm_util_files_t          *files_ptr;
    /** The `--state_file` argument, or NULL. */
    const char                *state_fname_ptr;
    /** Whether showing the Clip's launchers (`--clip`). */
    bool                      clip;
    /** Section of the state: "Dock" or "Clip". */
    const char                *section_ptr;
    /** The style. */
    wlmaker_config_style_t    *style_ptr;
    /** Current position. */
    wlmtk_dock_positioning_t  positioning;

    /** What is shown on the surface: The tile box, and the menu if open. */
    wlmtk_container_t         root_container;
    /** The launcher's menu, when open. Otherwise NULL. */
    wlmtk_menu_t              *menu_ptr;
    /** The launcher the menu is for. NULL for the main tile's menu. */
    wlmdock_launcher_t        *menu_launcher_ptr;
    /** The tile the menu is for. */
    wlmtk_tile_t              *menu_tile_ptr;
    /** The Dock's main tile. NULL for the Clip's launchers (`--clip`). */
    wlmdock_maintile_t        *maintile_ptr;
    /** The `--default_state_file` argument, or NULL. */
    const char                *default_state_fname_ptr;
    /** Destroys the closed menu, from the event loop. */
    struct wl_event_source    *menu_close_event_source_ptr;
    /** Listener for @ref wlmtk_menu_events_t::request_close. */
    struct wl_listener        menu_request_close_listener;
    /** Corners to flip to, once the menu is gone. 0 for none. */
    uint32_t                  pending_flip;
    /** Whether to restore the default launchers, once the menu is gone. */
    bool                      pending_restore;
    /** The menu element's original virtual method table. */
    wlmtk_element_vmt_t       menu_orig_vmt;
    /** Listener for @ref wlmcl_client_events::pointer_leave. */
    struct wl_listener        pointer_leave_listener;
    /**
     * Empty tiles: The room left for the dock-apps among the launchers, as
     * the compositor places them (see @ref wlmaker_dock_layout_fname).
     */
    wlmtk_tile_t              *gap_tiles_ptr;
    /** Number of tiles in @ref wlmdock_t::gap_tiles_ptr. */
    size_t                    gap_tiles;
    /** For each launcher: The number of dock-apps right before it. */
    size_t                    *gaps_ptr;
    /** Number of elements in @ref wlmdock_t::gaps_ptr. */
    size_t                    gaps_len;
    /**
     * The Clip's launchers: Their cells on the Clip's grid, as the
     * compositor places them (see @ref wlmaker_dock_layout_fname). NULL
     * if none are published (the launchers are then a column).
     */
    wlmdock_tilebox_cell_t    *cells_ptr;
    /** Number of elements in @ref wlmdock_t::cells_ptr. */
    size_t                    cells_len;
    /**
     * The slot the surface starts at: 1, right after the Clip; 0 with a
     * launcher beside the Clip.
     */
    int                       origin;
} wlmdock_t;

/** Actions of the launcher's menu. */
typedef enum {
    WLMDOCK_MENU_LAUNCH,
    WLMDOCK_MENU_KILL,
    WLMDOCK_MENU_REMOVE,
    WLMDOCK_MENU_FLIP_SIDE,
    WLMDOCK_MENU_FLIP_END,
    WLMDOCK_MENU_RESTORE,
} wlmdock_menu_action_t;

/** An item of the launcher's menu. */
typedef struct {
    /** The menu item. */
    wlmtk_menu_item_t         *menu_item_ptr;
    /** Back-link to the dock. */
    wlmdock_t                 *dock_ptr;
    /** What it does. */
    wlmdock_menu_action_t     action;
    /** Listener for @ref wlmtk_menu_item_events_t::triggered. */
    struct wl_listener        triggered_listener;
    /** Listener for @ref wlmtk_menu_item_events_t::destroy. */
    struct wl_listener        destroy_listener;
} wlmdock_menu_item_t;

/** TODO: Replace this. */
struct wlmdock_state {
    /** Positioning data. */
    wlmtk_dock_positioning_t  positioning;
    /** Launchers. */
    bspl_array_t            *launchers_array_ptr;
    /** Distance from the anchor, in pixels. */
    int64_t                   margin;
    /** Whether `Margin` was given. */
    bool                      has_margin;
    /** Icon of the Dock's main tile. */
    char                      *icon_ptr;
    /** Whether `Icon` was given. */
    bool                      has_icon;
    /**
     * Command for a double-click on the main tile: Window Maker shows its
     * Info Panel ("About") there.
     */
    char                      *info_command_ptr;
    /** Whether `InfoCommand` was given. */
    bool                      has_info_command;
};

static wlmdock_t *_wlmdock_create(
    const wlmtk_dock_positioning_t positioning,
    wlmaker_config_style_t *style_ptr);
static void _wlmdock_destroy(wlmdock_t *dock_ptr);
static void _wlmdock_clear_gap_tiles(wlmdock_t *dock_ptr);
static wlmdock_tilebox_cell_t *_wlmdock_load_cells(
    wlmdock_t *dock_ptr,
    size_t *len_ptr,
    int *origin_ptr);
static int handle_client_signal(int fd, uint32_t mask, void *data_ptr);
/** The program's arguments, for starting over (SIGHUP). */
static char **_wlmdock_argv;
static void _wlmdock_handle_backend_destroy(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static bool _wlmdock_decode_launchers(
    bspl_object_t *object_ptr,
    const union bspl_desc_value *desc_value_ptr,
    void *value_ptr);
static bool _wlmdock_load_positioning(
    wlmdock_t *dock_ptr,
    bspl_dict_t *state_dict_ptr,
    wlmtk_dock_positioning_t *positioning_ptr);
static void _wlmdock_set_positioning(
    wlmdock_t *dock_ptr,
    const wlmtk_dock_positioning_t *positioning_ptr);
static void _wlmdock_open_menu(
    wlmdock_launcher_t *launcher_ptr,
    void *ud_ptr);
static void _wlmdock_destroy_menu(wlmdock_t *dock_ptr);
static void _wlmdock_close_menu(wlmdock_t *dock_ptr);
static void _wlmdock_idle_destroy_menu(void *data_ptr);
static void _wlmdock_flip(wlmdock_t *dock_ptr, uint32_t flip);
static void _wlmdock_layout(wlmdock_t *dock_ptr);
static void _wlmdock_handle_menu_request_close(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmdock_handle_pointer_leave(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static bool _wlmdock_menu_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr);
static void _wlmdock_open_main_menu(
    wlmdock_maintile_t *maintile_ptr,
    void *ud_ptr);
static void _wlmdock_set_launchers(
    wlmdock_t *dock_ptr,
    bspl_array_t *launchers_array_ptr);

/* == Data ================================================================= */

/** Will hold the value of --config_file. */
static char *wlmdock_arg_config_file_ptr = NULL;
/** Will hold the value of --state_file. */
static char *wlmdock_arg_state_file_ptr = NULL;
/** Will hold the value of --theme_file. */
static char *wlmdock_arg_theme_file_ptr = NULL;
/** Will hold the value of --clip. */
static bool wlmdock_arg_clip = false;
/** Will hold the value of --default_state_file. */
static char *wlmdock_arg_default_state_file_ptr = NULL;

/** Definition of commandline arguments. */
static const bs_arg_t wlmdock_args[] = {
    BS_ARG_STRING(
        "config_file",
        "Optional: Path to a configuration file. If not provided, wlmaker "
        "will scan default paths for a configuration file, or fall back to "
        "a built-in configuration.",
        NULL,
        &wlmdock_arg_config_file_ptr),
    BS_ARG_STRING(
        "state_file",
        "Optional: Path to a state file, with state of workspaces, dock and "
        "clips configured. If not provided, wlmaker will scan default paths "
        "for a state file, or fall back to a built-in default.",
        NULL,
        &wlmdock_arg_state_file_ptr),
    BS_ARG_STRING(
        "theme_file",
        "Optional: Path to a \"theme\" file, configuring the visual style for "
        "elements. If not provided, wlmaker will use a built-in default theme.",
        NULL,
        &wlmdock_arg_theme_file_ptr),
    BS_ARG_BOOL(
        "clip",
        "Optional: Shows the `Launchers` of the state file's `Clip` section "
        "(instead of the `Dock` section), placed next to the Clip. Disabled "
        "by default.",
        false,
        &wlmdock_arg_clip),
    BS_ARG_STRING(
        "default_state_file",
        "Optional: State file with the default launchers, for the menu item "
        "'Restore Default Launchers'. If not provided: The file configured "
        "at build time, ${XDG_CONFIG_DIRS}/wlmaker/State.plist, or the "
        "built-in default.",
        NULL,
        &wlmdock_arg_default_state_file_ptr),
    bs_arg_log_level,
    bs_arg_log_to_stderr,
    BS_ARG_SENTINEL()
};

/** Enum descriptor for `enum wlr_edges`. */
static const bspl_enum_desc_t _wlmdock_edges[] = {
    BSPL_ENUM("TOP", WLR_EDGE_TOP),
    BSPL_ENUM("BOTTOM", WLR_EDGE_BOTTOM),
    BSPL_ENUM("LEFT", WLR_EDGE_LEFT),
    BSPL_ENUM("RIGHT", WLR_EDGE_RIGHT),
    BSPL_ENUM_SENTINEL(),
};

/** Descriptor for the dock's plist. */
const bspl_desc_t _wlmdock_plist_desc[] = {
    BSPL_DESC_ENUM("Edge", true, struct wlmdock_state,
                   positioning.edge, positioning.edge,
                   WLR_EDGE_NONE, _wlmdock_edges),
    BSPL_DESC_ENUM("Anchor", true, struct wlmdock_state,
                   positioning.anchor, positioning.anchor,
                   WLR_EDGE_NONE, _wlmdock_edges),
    BSPL_DESC_CUSTOM("Launchers", true, struct wlmdock_state,
                     launchers_array_ptr, launchers_array_ptr,
                     _wlmdock_decode_launchers,
                     NULL,
                     NULL,
                     NULL),
    BSPL_DESC_INT64("Margin", false, struct wlmdock_state,
                    margin, has_margin, 0),
    BSPL_DESC_STRING("Icon", false, struct wlmdock_state,
                     icon_ptr, has_icon, ""),
    BSPL_DESC_STRING("InfoCommand", false, struct wlmdock_state,
                     info_command_ptr, has_info_command, ""),
    BSPL_DESC_SENTINEL(),
};

/* ------------------------------------------------------------------------- */
/**
 * Renames `<dir>/<name>.log` to `<dir>/<name>.log.old`, unless another
 * running wlmdock has it locked. Starting over for a new theme keeps the
 * process (and its lock): Its log becomes the old one, too.
 */
static void _wlmdock_keep_previous_log(const char *dir_ptr, const char *name_ptr)
{
    if (NULL == dir_ptr) return;
    char path[PATH_MAX], old_path[PATH_MAX];
    if ((int)sizeof(path) <= snprintf(
            path, sizeof(path), "%s/%s.log", dir_ptr, name_ptr) ||
        (int)sizeof(old_path) <= snprintf(
            old_path, sizeof(old_path), "%s.old", path)) return;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (0 > fd) return;
    struct flock file_lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    struct stat locked, current;
    // The lock holds the file, not the name: Another wlmdock starting at
    // the same time may have renamed it, and logs to a new one by now.
    if (0 == fcntl(fd, F_SETLK, &file_lock) &&
        0 == fstat(fd, &locked) && 0 == stat(path, &current) &&
        locked.st_dev == current.st_dev && locked.st_ino == current.st_ino) {
        rename(path, old_path);
    }
    close(fd);
}

/* == Main program ========================================================= */
/** The dock's main program. */
int main(int argc, const char **argv)
{
    // The compositor finds its docks by the process name (to send them
    // SIGHUP for a new theme, SIGUSR1 for new launchers). Starting over with
    // execv("/proc/self/exe") renames the process to "exe": Keep the name.
    prctl(PR_SET_NAME, "wlmdock", 0, 0, 0);

    // For starting over with a new theme (SIGHUP): The arguments as given.
    _wlmdock_argv = calloc(argc + 1, sizeof(char *));
    for (int i = 0; NULL != _wlmdock_argv && i < argc; ++i) {
        _wlmdock_argv[i] = strdup(argv[i]);
    }
    wlmaker_i18n_init();
    // The Dock and the Clip's launchers each have their log; the previous
    // one is kept as *.log.old. (Both wrote wlmdock.log: the second one
    // started fell back to wlmdock.<pid>.log, and a restart truncated the
    // log of the wlmdock that had gone away.)
    const char *log_name_ptr = "wlmdock";
    for (int i = 1; i < argc; ++i) {
        if (0 == strcmp(argv[i], "--clip")) log_name_ptr = "wlmdock-clip";
    }
    _wlmdock_keep_previous_log(xdgCacheHome(NULL), log_name_ptr);
    if (!wlm_util_backtrace_setup(argv[0]) ||
        // Ideally: xdgStateHome. But: libxdg-basedir is using FreeDesktop
        // specification v0.7, and XDG_STATE_HOME was added with v0.8 only.
        !bs_log_init(xdgCacheHome(NULL), log_name_ptr)) {
        return EXIT_FAILURE;
    }

    if (!bs_arg_parse(wlmdock_args, BS_ARG_MODE_EXTRA_ARGS, &argc, argv)) {
        fprintf(stderr, "Failed to parse commandline arguments.\n");
        bs_arg_print_usage(stderr, wlmdock_args);
        return EXIT_FAILURE;
    }

    for (int i = 1; i < argc; ++i) {
        if (0 == strcmp(argv[i], "--help")) {
            bs_arg_print_usage(stdout, wlmdock_args);
            return EXIT_SUCCESS;
        } else if (0 == strcmp(argv[i], "--version")) {
            fprintf(stdout, "wlmdock version %s (%s)\n",
                    wlm_util_version, wlm_util_version_full);
            return EXIT_SUCCESS;
        } else {
            bs_log(BS_ERROR, "Unhandled extra argument \"%s\"", argv[i]);
            return EXIT_FAILURE;
        }
    }

    if (!wlm_util_wlr_log_init(WLR_DEBUG)) return EXIT_FAILURE;

    bs_log(BS_INFO, "Starting wlmdock %s (%s)",
           wlm_util_version, wlm_util_version_full);

    wlm_util_files_t *files_ptr = wlm_util_files_create("wlmaker");
    if (NULL == files_ptr) {
        bs_log(BS_ERROR, "Failed wlm_util_files_create(\"wlmaker\")");
        return EXIT_FAILURE;
    }

    bspl_dict_t *config_dict_ptr = wlmaker_config_load(
        files_ptr, wlmdock_arg_config_file_ptr);
    if (NULL != wlmdock_arg_config_file_ptr) free(wlmdock_arg_config_file_ptr);
    if (NULL == config_dict_ptr) {
        fprintf(stderr, "Failed to load & initialize configuration.\n");
        return EXIT_FAILURE;
    }

    const char *theme_file_ptr = wlmdock_arg_theme_file_ptr;
    if (NULL == theme_file_ptr) {
        theme_file_ptr = bspl_dict_get_string_value(
            config_dict_ptr, "ThemeFile");
    }
    wlmaker_config_style_t style = {};
    bool theme_loaded = wlmaker_theme_load(files_ptr, theme_file_ptr, &style);
    // As Window Maker's SingleClickLaunch: Launch on a double-click, unless.
    const char *single_ptr = bspl_dict_get_string_value(
        config_dict_ptr, "SingleClickLaunch");
    uint64_t msec = 0;
    const char *msec_ptr = bspl_dict_get_string_value(
        bspl_dict_get_dict(config_dict_ptr, "Mouse"), "DoubleClickTime");
    if (NULL != msec_ptr && !bs_strconvert_uint64(msec_ptr, &msec, 10)) {
        msec = 0;
    }
    wlmdock_launcher_set_click_mode(
        NULL != single_ptr &&
        (0 == strcasecmp(single_ptr, "Yes") ||
         0 == strcasecmp(single_ptr, "True")),
        msec);
    bspl_dict_unref(config_dict_ptr);
    if (!theme_loaded) {
        fprintf(stderr, "Failed to load & initialize theme.\n");
        return EXIT_FAILURE;
    }

    bspl_dict_t *state_dict_ptr = wlmaker_state_load(
        files_ptr, wlmdock_arg_state_file_ptr);
    if (NULL == state_dict_ptr) {
        fprintf(stderr, "Failed to load & initialize state.\n");
        return EXIT_FAILURE;
    }
    const char *section_ptr = wlmdock_arg_clip ? "Clip" : "Dock";
    bspl_dict_t *dock_dict_ptr = bspl_dict_get_dict(state_dict_ptr, section_ptr);
    struct wlmdock_state state = {};
    if (!bspl_decode_dict(dock_dict_ptr, _wlmdock_plist_desc, &state)) {
        bs_log(BS_ERROR, "Failed to parse the State's '%s' section.",
               section_ptr);
        return EXIT_FAILURE;
    }
    state.positioning.margin = state.margin;
    if (wlmdock_arg_clip) {
        // Placed over the room the Clip leaves for `Launchers`: Relative to
        // the full output, and by default one Clip tile from the anchor.
        state.positioning.overlay = true;
        if (!state.has_margin) {
            state.positioning.margin =
                style.tile.size + style.dock.margin.width;
        }
    }

    // Drawers stick out of the Dock, away from its edge.
    wlmdock_launcher_set_drawer_side(WLR_EDGE_LEFT != state.positioning.edge);
    wlmdock_t *dock_ptr = _wlmdock_create(state.positioning, &style);
    if (NULL == dock_ptr) {
        bs_log(BS_ERROR, "Failed to create wlmdock.");
        return EXIT_FAILURE;
    }
    dock_ptr->files_ptr = files_ptr;
    dock_ptr->state_fname_ptr = wlmdock_arg_state_file_ptr;
    dock_ptr->default_state_fname_ptr = wlmdock_arg_default_state_file_ptr;
    dock_ptr->clip = wlmdock_arg_clip;
    dock_ptr->section_ptr = section_ptr;

    // Like on Window Maker: The Dock's main tile is always there, nearest the
    // anchor. It carries the Dock's menu, and launchers can't all be gone.
    // The Clip's launchers have the Clip for that.
    if (!wlmdock_arg_clip) {
        dock_ptr->maintile_ptr = wlmdock_maintile_create(
            &style.tile, state.has_icon ? state.icon_ptr : NULL, files_ptr);
        if (NULL == dock_ptr->maintile_ptr) return EXIT_FAILURE;
        wlmdock_maintile_set_menu_handler(
            dock_ptr->maintile_ptr, _wlmdock_open_main_menu, dock_ptr);
        if (state.has_info_command && NULL != state.info_command_ptr &&
            '\0' != *state.info_command_ptr) {
            wlmdock_maintile_set_info_command(
                dock_ptr->maintile_ptr, state.info_command_ptr,
                dock_ptr->subprocess_monitor_ptr);
        }
        wlmdock_tilebox_add_tile(
            dock_ptr->tilebox_ptr,
            wlmdock_maintile_tile(dock_ptr->maintile_ptr));
    }
    if (NULL != state.icon_ptr) free(state.icon_ptr);
    if (NULL != state.info_command_ptr) free(state.info_command_ptr);

    _wlmdock_set_launchers(dock_ptr, state.launchers_array_ptr);
    if (state.launchers_array_ptr) bspl_array_unref(state.launchers_array_ptr);
    // Window Maker's "Start when Window Maker is started": Once, at start.
    if (0 > wl_display_roundtrip(dock_ptr->remote_display_ptr)) {
        bs_log(BS_WARNING, "Failed parent wl_display_roundtrip.");
    }
    size_t n = wlmdock_tilebox_tiles(dock_ptr->tilebox_ptr, NULL, 0);
    wlmtk_tile_t **tiles_ptr = 0 < n ? logged_calloc(n, sizeof(*tiles_ptr)) : NULL;
    if (NULL != tiles_ptr) {
        wlmdock_tilebox_tiles(dock_ptr->tilebox_ptr, tiles_ptr, n);
        for (size_t i = 0; i < n; ++i) {
            wlmdock_launcher_t *l_ptr = wlmdock_launcher_from_tile(tiles_ptr[i]);
            if (NULL != l_ptr) wlmdock_launcher_autolaunch(l_ptr);
        }
        free(tiles_ptr);
    }

    if (0 > wl_display_roundtrip(dock_ptr->remote_display_ptr)) {
        bs_log(BS_ERROR, "Failed parent wl_display_roundtrip.");
        _wlmdock_destroy(dock_ptr);
        return EXIT_FAILURE;
    }

    bs_log(BS_INFO, "wlmdock: entering event loop.");
    wl_display_run(dock_ptr->local_display_ptr);
    bs_log(BS_INFO, "wlmdock: event loop exited.");

    _wlmdock_destroy(dock_ptr);
    bspl_decoded_destroy(wlmaker_config_style_desc, &style);
    if (NULL != wlmdock_arg_state_file_ptr) free(wlmdock_arg_state_file_ptr);
    if (NULL != wlmdock_arg_default_state_file_ptr) {
        free(wlmdock_arg_default_state_file_ptr);
    }

    if (NULL != files_ptr) wlm_util_files_destroy(files_ptr);

    bspl_dict_unref(state_dict_ptr);
    return EXIT_SUCCESS;
}

/* ------------------------------------------------------------------------- */
/** Creates and initializes wlmdock_t. */
wlmdock_t *_wlmdock_create(
    const wlmtk_dock_positioning_t positioning,
    wlmaker_config_style_t *style_ptr)
{
    wlmdock_t *dock_ptr = logged_calloc(1, sizeof(wlmdock_t));
    if (NULL == dock_ptr) return NULL;
    // The Clip's launchers start right after the Clip.
    dock_ptr->origin = 1;
    dock_ptr->style_ptr = style_ptr;
    dock_ptr->positioning = positioning;
    if (!wlmtk_container_init(&dock_ptr->root_container)) {
        free(dock_ptr);
        return NULL;
    }
    wlmtk_element_set_visible(&dock_ptr->root_container.super_element, true);

    // 1. Initialize client wrapper and connect to parent compositor.
    dock_ptr->client_ptr = wlmcl_client_create("wlmaker.wlmdock");
    if (NULL == dock_ptr->client_ptr) {
        bs_log(BS_ERROR, "Failed to connect to parent compositor.");
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }
    const struct wlmcl_client_attributes *attrs =
        wlmcl_client_attributes(dock_ptr->client_ptr);
    dock_ptr->remote_display_ptr = attrs->wl_display_ptr;
    // SIGUSR1: The compositor moved the Dock (or Clip). Re-read the state.
    if (!wlmcl_client_add_signal(dock_ptr->client_ptr, SIGUSR1)) {
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }
    // SIGHUP: The compositor loaded another theme (eg. the dark mode).
    if (!wlmcl_client_add_signal(dock_ptr->client_ptr, SIGHUP)) {
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }
    wlmtk_util_connect_listener_signal(
        &wlmcl_client_events(dock_ptr->client_ptr)->pointer_leave,
        &dock_ptr->pointer_leave_listener,
        _wlmdock_handle_pointer_leave);

    // Register extra Wayland interfaces.
    if (!wlmcl_layer_shell_register(
            dock_ptr->client_ptr,
            &dock_ptr->layer_shell_ptr)) {
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }
    dock_ptr->tracker_ptr = wlmdock_toplevel_tracker_create();
    if (NULL == dock_ptr->tracker_ptr) {
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }
    if (!wlmdock_toplevel_register_ext_foreign_toplevel_list(
            dock_ptr->client_ptr,
            dock_ptr->tracker_ptr)) {
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }

    if (!wlmcl_client_initialize(dock_ptr->client_ptr)) {
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }

    // 3. Setup local Wayland server display and event loops.
    dock_ptr->local_display_ptr = wl_display_create();
    if (NULL == dock_ptr->local_display_ptr) {
        bs_log(BS_ERROR, "Failed to create local server wl_display.");
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }

    // 4. Initialize wlroots backend, renderer, allocator and nested output.
    dock_ptr->wlr_backend_ptr = wlr_wl_backend_create(
        wl_display_get_event_loop(dock_ptr->local_display_ptr),
        dock_ptr->remote_display_ptr);
    if (NULL == dock_ptr->wlr_backend_ptr) {
        bs_log(BS_ERROR, "Failed to create nested Wayland backend.");
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }
    wlmtk_util_connect_listener_signal(
        &dock_ptr->wlr_backend_ptr->events.destroy,
        &dock_ptr->backend_destroy_listener,
        _wlmdock_handle_backend_destroy);

    // 5. Setup dock contents.
    wlmtk_box_orientation_t orientation = WLMTK_BOX_VERTICAL;
    if (positioning.edge == WLR_EDGE_TOP ||
        positioning.edge == WLR_EDGE_BOTTOM) {
        orientation = WLMTK_BOX_HORIZONTAL;
    }
    dock_ptr->tilebox_ptr = wlmdock_tilebox_create(
        orientation,
        (positioning.anchor == WLR_EDGE_BOTTOM ||
         positioning.anchor == WLR_EDGE_RIGHT),
        &style_ptr->dock);
    if (NULL == dock_ptr->tilebox_ptr) {
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }
    wlmtk_container_add_element(
        &dock_ptr->root_container,
        wlmdock_tilebox_element(dock_ptr->tilebox_ptr));

    // 6. Prepare renderer and allocator. The dock is small and drawn in
    // software anyway: Default to the pixman renderer, which makes the
    // allocator use shared memory. An automatically chosen GPU renderer
    // and allocator may pick the DRM primary node, where a client cannot
    // allocate buffers (eg. "DRM_IOCTL_MODE_CREATE_DUMB failed: Permission
    // denied"), leaving the dock invisible. WLR_RENDERER still overrides.
    if (NULL != getenv("WLR_RENDERER")) {
        dock_ptr->wlr_renderer_ptr = wlr_renderer_autocreate(
            dock_ptr->wlr_backend_ptr);
    } else {
        dock_ptr->wlr_renderer_ptr = wlr_pixman_renderer_create();
    }
    if (NULL == dock_ptr->wlr_renderer_ptr) {
        bs_log(BS_ERROR, "Failed to create renderer.");
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }
    wlr_renderer_init_wl_display(
        dock_ptr->wlr_renderer_ptr,
        dock_ptr->local_display_ptr);

    dock_ptr->wlr_allocator_ptr = wlr_allocator_autocreate(
        dock_ptr->wlr_backend_ptr, dock_ptr->wlr_renderer_ptr);
    if (NULL == dock_ptr->wlr_allocator_ptr) {
        bs_log(BS_ERROR, "Failed to create allocator.");
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }

    // 8. Start it all.
    if (!wlr_backend_start(dock_ptr->wlr_backend_ptr)) {
        bs_log(BS_ERROR, "Failed to start wlroots backend.");
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }

    dock_ptr->subcompositor_ptr = wlmdock_subcompositor_create(
        dock_ptr->local_display_ptr,
        dock_ptr->wlr_backend_ptr,
        dock_ptr->client_ptr,
        dock_ptr->layer_shell_ptr,
        // TODO(kaeser@gubbe.ch): Find a way to not provide a cursor style,
        // when using the cursor shape extension.
        &style_ptr->cursor,
        &dock_ptr->root_container,
        &positioning,
        positioning.overlay ? "wlmdock-clip" : "wlmdock");
    if (NULL == dock_ptr->subcompositor_ptr) {
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }
    wlmdock_subcompositor_prepare(
        dock_ptr->subcompositor_ptr,
        dock_ptr->wlr_backend_ptr,
        dock_ptr->wlr_allocator_ptr,
        dock_ptr->wlr_renderer_ptr);

    // 9. Monitor the client's signal_fd for signals (like SIGINT).
    struct wl_event_loop *event_loop_ptr = wl_display_get_event_loop(
        dock_ptr->local_display_ptr);
    dock_ptr->client_signal_event_source_ptr = wl_event_loop_add_fd(
        event_loop_ptr,
        wlmcl_client_signal_fd(dock_ptr->client_ptr),
        WL_EVENT_READABLE,
        handle_client_signal,
        dock_ptr);
    if (NULL == dock_ptr->client_signal_event_source_ptr) {
        bs_log(BS_ERROR, "Failed to register client signal fd to event loop.");
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }

    dock_ptr->subprocess_monitor_ptr = wlm_util_subprocess_monitor_create(
        event_loop_ptr);
    if (NULL == dock_ptr->subprocess_monitor_ptr) {
        bs_log(BS_ERROR, "Failed wlm_util_subprocess_monitor_create(%p)",
               event_loop_ptr);
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }

    struct wlr_compositor *wlr_compositor_ptr = wlr_compositor_create(
        dock_ptr->local_display_ptr, 5, dock_ptr->wlr_renderer_ptr);
    if (NULL == wlr_compositor_ptr) {
        bs_log(BS_ERROR, "Failed to create compositor.");
        _wlmdock_destroy(dock_ptr);
        return NULL;
    }

    return dock_ptr;
}

/* ------------------------------------------------------------------------- */
/** Destroys wlmdock_t and frees all resources. */
void _wlmdock_destroy(wlmdock_t *dock_ptr)
{
    if (NULL == dock_ptr) return;
    wlmtk_util_disconnect_listener(&dock_ptr->backend_destroy_listener);
    wlmtk_util_disconnect_listener(&dock_ptr->pointer_leave_listener);
    _wlmdock_destroy_menu(dock_ptr);

    if (NULL != dock_ptr->subprocess_monitor_ptr) {
        wlm_util_subprocess_monitor_destroy(dock_ptr->subprocess_monitor_ptr);
        dock_ptr->subprocess_monitor_ptr = NULL;
    }

    if (NULL != dock_ptr->client_signal_event_source_ptr) {
        wl_event_source_remove(dock_ptr->client_signal_event_source_ptr);
        dock_ptr->client_signal_event_source_ptr = NULL;
    }

    if (NULL != dock_ptr->subcompositor_ptr) {
        wlmdock_subcompositor_destroy(dock_ptr->subcompositor_ptr);
        dock_ptr->subcompositor_ptr = NULL;
    }
    if (NULL != dock_ptr->wlr_renderer_ptr) {
        wlr_renderer_destroy(dock_ptr->wlr_renderer_ptr);
        dock_ptr->wlr_renderer_ptr = NULL;
    }
    if (NULL != dock_ptr->wlr_allocator_ptr) {
        wlr_allocator_destroy(dock_ptr->wlr_allocator_ptr);
        dock_ptr->wlr_allocator_ptr = NULL;
    }
    if (NULL != dock_ptr->tilebox_ptr) _wlmdock_clear_gap_tiles(dock_ptr);
    if (NULL != dock_ptr->cells_ptr) {
        free(dock_ptr->cells_ptr);
        dock_ptr->cells_ptr = NULL;
    }
    if (NULL != dock_ptr->gaps_ptr) {
        free(dock_ptr->gaps_ptr);
        dock_ptr->gaps_ptr = NULL;
    }
    if (NULL != dock_ptr->tilebox_ptr) {
        wlmtk_element_t *e = wlmdock_tilebox_element(dock_ptr->tilebox_ptr);
        if (e->parent_container_ptr == &dock_ptr->root_container) {
            wlmtk_container_remove_element(&dock_ptr->root_container, e);
        }
        wlmdock_tilebox_destroy(dock_ptr->tilebox_ptr);
        dock_ptr->tilebox_ptr = NULL;
    }
    wlmtk_container_fini(&dock_ptr->root_container);

    if (NULL != dock_ptr->local_display_ptr) {
        wl_display_destroy(dock_ptr->local_display_ptr);
        dock_ptr->local_display_ptr = NULL;
    }

    if (NULL != dock_ptr->tracker_ptr) {
        wlmdock_toplevel_tracker_destroy(dock_ptr->tracker_ptr);
        dock_ptr->tracker_ptr = NULL;
    }

    if (NULL != dock_ptr->client_ptr) {
        wlmcl_client_destroy(dock_ptr->client_ptr);
        dock_ptr->client_ptr = NULL;
    }

    free(dock_ptr);
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/** Decoder for the "Launchers" array. Currently just stores a reference. */
bool _wlmdock_decode_launchers(
    bspl_object_t *object_ptr,
    __UNUSED__ const union bspl_desc_value *desc_value_ptr,
    void *value_ptr)
{
    bspl_array_t **array_ptr_ptr = value_ptr;

    *array_ptr_ptr = bspl_array_from_object(object_ptr);
    if (NULL == *array_ptr_ptr) return false;

    bspl_object_ref(bspl_object_from_array(*array_ptr_ptr));
    return true;
}

/* ------------------------------------------------------------------------- */
/** Handles client's signal fd events. */
int handle_client_signal(int fd, uint32_t mask, void *data_ptr)
{
    wlmdock_t *dock_ptr = data_ptr;
    struct signalfd_siginfo siginfo;

    if (mask & WL_EVENT_READABLE) {
        ssize_t rd = read(fd, &siginfo, sizeof(siginfo));
        if (rd == sizeof(siginfo) && SIGUSR1 == siginfo.ssi_signo) {
            // The compositor moved us: Re-read the position.
            bspl_dict_t *state_dict_ptr = wlmaker_state_load(
                dock_ptr->files_ptr, dock_ptr->state_fname_ptr);
            wlmtk_dock_positioning_t positioning;
            if (_wlmdock_load_positioning(
                    dock_ptr, state_dict_ptr, &positioning)) {
                _wlmdock_set_positioning(dock_ptr, &positioning);
            }
            // And the launchers: Eg. restored from the Clip's menu.
            bspl_array_t *a = bspl_dict_get_array(
                bspl_dict_get_dict(state_dict_ptr, dock_ptr->section_ptr),
                "Launchers");
            if (NULL != a) _wlmdock_set_launchers(dock_ptr, a);
            bspl_dict_unref(state_dict_ptr);
        } else if (rd == sizeof(siginfo) && SIGHUP == siginfo.ssi_signo &&
                   NULL != _wlmdock_argv) {
            // A new theme: Start over with it (the same arguments). Every
            // tile, the menus and the balloons take it.
            bs_log(BS_INFO, "wlmdock: New theme, restarting.");
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGHUP);
            sigaddset(&set, SIGUSR1);
            sigprocmask(SIG_UNBLOCK, &set, NULL);
            execv("/proc/self/exe", _wlmdock_argv);
            // Failed: Carry on with the old theme, still taking the signals
            // through the signalfd.
            bs_log(BS_ERROR | BS_ERRNO, "Failed execv(/proc/self/exe)");
            sigprocmask(SIG_BLOCK, &set, NULL);
        } else if (rd == sizeof(siginfo)) {
            bs_log(BS_INFO, "wlmdock: Signal %d caught, exiting loop.",
                   siginfo.ssi_signo);
            wl_display_terminate(dock_ptr->local_display_ptr);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/**
 * Handles destruction of the nested Wayland backend: It happens when the
 * connection to the parent compositor is lost (eg. at the session's end).
 * Exits the event loop, for a clean shutdown.
 */
void _wlmdock_handle_backend_destroy(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmdock_t *dock_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmdock_t, backend_destroy_listener);
    bs_log(BS_INFO, "wlmdock: Backend destroyed, exiting loop.");
    wlmtk_util_disconnect_listener(&dock_ptr->backend_destroy_listener);
    dock_ptr->wlr_backend_ptr = NULL;
    wl_display_terminate(dock_ptr->local_display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Reads the position from the dock's section of the state. */
bool _wlmdock_load_positioning(
    wlmdock_t *dock_ptr,
    bspl_dict_t *state_dict_ptr,
    wlmtk_dock_positioning_t *positioning_ptr)
{
    bspl_dict_t *dict_ptr = bspl_dict_get_dict(
        state_dict_ptr, dock_ptr->section_ptr);
    struct wlmdock_state state = {};
    if (!bspl_decode_dict(dict_ptr, _wlmdock_plist_desc, &state)) {
        bs_log(BS_WARNING, "Failed to parse the State's '%s' section.",
               dock_ptr->section_ptr);
        return false;
    }
    if (NULL != state.launchers_array_ptr) {
        bspl_array_unref(state.launchers_array_ptr);
    }
    if (NULL != state.icon_ptr) free(state.icon_ptr);
    if (NULL != state.info_command_ptr) free(state.info_command_ptr);
    *positioning_ptr = state.positioning;
    positioning_ptr->margin = state.margin;
    positioning_ptr->overlay = dock_ptr->positioning.overlay;
    if (dock_ptr->clip && !state.has_margin) {
        // From the slot the grid's surface starts at: After the Clip.
        positioning_ptr->margin = dock_ptr->origin *
            (dock_ptr->style_ptr->tile.size +
             dock_ptr->style_ptr->dock.margin.width);
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/** Moves the dock: Eg. to another corner. Keeps the orientation. */
void _wlmdock_set_positioning(
    wlmdock_t *dock_ptr,
    const wlmtk_dock_positioning_t *positioning_ptr)
{
    wlmaker_dock_place_t from = {
        .edge = dock_ptr->positioning.edge,
        .anchor = dock_ptr->positioning.anchor };
    wlmaker_dock_place_t to = {
        .edge = positioning_ptr->edge,
        .anchor = positioning_ptr->anchor };
    if (wlmaker_dock_place_vertical(from) != wlmaker_dock_place_vertical(to)) {
        bs_log(BS_WARNING, "wlmdock: Cannot change orientation, ignoring "
               "edge 0x%"PRIx32, to.edge);
        return;
    }
    _wlmdock_destroy_menu(dock_ptr);
    wlmdock_launcher_set_drawer_side(WLR_EDGE_LEFT != positioning_ptr->edge);

    dock_ptr->positioning = *positioning_ptr;
    wlmdock_tilebox_set_edge(dock_ptr->tilebox_ptr, positioning_ptr->edge);
    wlmdock_tilebox_set_reverse(
        dock_ptr->tilebox_ptr,
        positioning_ptr->anchor == WLR_EDGE_BOTTOM ||
        positioning_ptr->anchor == WLR_EDGE_RIGHT);
    if (NULL != dock_ptr->subcompositor_ptr) {
        wlmdock_subcompositor_set_positioning(
            dock_ptr->subcompositor_ptr, positioning_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** Stores `array_ptr` as the dock's launchers in the state. */
static void _wlmdock_store_launchers_array(
    wlmdock_t *dock_ptr,
    bspl_array_t *array_ptr)
{
    bspl_dict_t *values_ptr = bspl_dict_create();
    bool rv = NULL != values_ptr &&
        bspl_dict_add(values_ptr, "Launchers",
                      bspl_object_from_array(array_ptr)) &&
        wlmaker_state_store_section(
            dock_ptr->files_ptr, dock_ptr->state_fname_ptr,
            dock_ptr->section_ptr, values_ptr);
    if (!rv) bs_log(BS_WARNING, "wlmdock: Failed to store the launchers.");
    if (NULL != values_ptr) bspl_dict_unref(values_ptr);

    // The Clip leaves room for its launchers: Tell the compositor (signals
    // SIGUSR1) to update it.
    struct ucred ucred;
    socklen_t len = sizeof(ucred);
    if (rv && dock_ptr->clip &&
        0 == getsockopt(wl_display_get_fd(dock_ptr->remote_display_ptr),
                        SOL_SOCKET, SO_PEERCRED, &ucred, &len) &&
        1 < ucred.pid && getpid() != ucred.pid) {
        if (0 != kill(ucred.pid, SIGUSR1)) {
            bs_log(BS_WARNING | BS_ERRNO, "Failed kill(%d, SIGUSR1)",
                   (int)ucred.pid);
        }
    }
}

/* ------------------------------------------------------------------------- */
/** Stores the launchers, in their order from the anchor, in the state. */
static void _wlmdock_store_launchers(wlmdock_t *dock_ptr)
{
    size_t n = wlmdock_tilebox_tiles(dock_ptr->tilebox_ptr, NULL, 0);
    wlmtk_tile_t **tiles_ptr = NULL;
    if (0 < n) {
        tiles_ptr = logged_calloc(n, sizeof(wlmtk_tile_t*));
        if (NULL == tiles_ptr) return;
        wlmdock_tilebox_tiles(dock_ptr->tilebox_ptr, tiles_ptr, n);
    }
    bspl_array_t *array_ptr = bspl_array_create();
    bool rv = NULL != array_ptr;
    for (size_t i = 0; rv && i < n; ++i) {
        wlmdock_launcher_t *l_ptr = wlmdock_launcher_from_tile(tiles_ptr[i]);
        if (NULL == l_ptr) continue;
        rv = bspl_array_push_back(
            array_ptr, bspl_object_from_dict(wlmdock_launcher_dict(l_ptr)));
    }
    if (rv) {
        _wlmdock_store_launchers_array(dock_ptr, array_ptr);
    } else {
        bs_log(BS_WARNING, "wlmdock: Failed to store the launchers.");
    }
    if (NULL != array_ptr) bspl_array_unref(array_ptr);
    if (NULL != tiles_ptr) free(tiles_ptr);
}

/* ------------------------------------------------------------------------- */
/** Corner reached by flipping `flip`, or 0 if the Clip is there. */
static uint32_t _wlmdock_flipped_corner(wlmdock_t *dock_ptr, uint32_t flip)
{
    wlmaker_dock_place_t place = {
        .edge = dock_ptr->positioning.edge,
        .anchor = dock_ptr->positioning.anchor };
    uint32_t corner = wlmaker_dock_place_corner(place) ^ flip;

    bspl_dict_t *state_dict_ptr = wlmaker_state_load(
        dock_ptr->files_ptr, dock_ptr->state_fname_ptr);
    wlmaker_dock_place_t clip;
    if (wlmaker_dock_place_decode(
            bspl_dict_get_dict(state_dict_ptr, "Clip"), &clip) &&
        wlmaker_dock_place_corner(clip) == corner) corner = 0;
    bspl_dict_unref(state_dict_ptr);
    return corner;
}

/* ------------------------------------------------------------------------- */
/** Moves the dock by flipping `flip`, and stores the position. */
static void _wlmdock_flip(wlmdock_t *dock_ptr, uint32_t flip)
{
    uint32_t corner = _wlmdock_flipped_corner(dock_ptr, flip);
    if (0 == corner) return;
    wlmaker_dock_place_t place = wlmaker_dock_place_from_corner(
        corner, wlmaker_dock_place_vertical(
            (wlmaker_dock_place_t){
                .edge = dock_ptr->positioning.edge,
                .anchor = dock_ptr->positioning.anchor }));
    bspl_dict_t *d = wlmaker_dock_place_encode(place);
    if (NULL != d) {
        wlmaker_state_store_section(dock_ptr->files_ptr,
                                    dock_ptr->state_fname_ptr,
                                    dock_ptr->section_ptr, d);
        bspl_dict_unref(d);
    }
    wlmtk_dock_positioning_t positioning = dock_ptr->positioning;
    positioning.edge = place.edge;
    positioning.anchor = place.anchor;
    _wlmdock_set_positioning(dock_ptr, &positioning);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_menu_item_events_t::triggered: Does the action. */
static void _wlmdock_handle_menu_item_triggered(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmdock_menu_item_t *item_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmdock_menu_item_t, triggered_listener);
    wlmdock_t *dock_ptr = item_ptr->dock_ptr;
    wlmdock_launcher_t *launcher_ptr = dock_ptr->menu_launcher_ptr;

    switch (item_ptr->action) {
    case WLMDOCK_MENU_LAUNCH:
        if (NULL != launcher_ptr) wlmdock_launcher_launch(launcher_ptr);
        break;
    case WLMDOCK_MENU_KILL:
        if (NULL != launcher_ptr) wlmdock_launcher_kill(launcher_ptr);
        break;
    case WLMDOCK_MENU_REMOVE:
        if (NULL != launcher_ptr) {
            dock_ptr->menu_launcher_ptr = NULL;
            dock_ptr->menu_tile_ptr = NULL;
            wlmdock_tilebox_remove_tile(dock_ptr->tilebox_ptr,
                                        wlmdock_launcher_tile(launcher_ptr));
            wlmdock_launcher_destroy(launcher_ptr);
            _wlmdock_store_launchers(dock_ptr);
        }
        break;
    case WLMDOCK_MENU_FLIP_SIDE:
        // Moving destroys the menu: Not while it's dispatching this event.
        dock_ptr->pending_flip = WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
        break;
    case WLMDOCK_MENU_FLIP_END:
        dock_ptr->pending_flip = WLR_EDGE_TOP | WLR_EDGE_BOTTOM;
        break;
    case WLMDOCK_MENU_RESTORE:
        // Replaces the launchers, and destroys the menu: Not from here.
        dock_ptr->pending_restore = true;
        break;
    }
    _wlmdock_close_menu(dock_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_menu_item_events_t::destroy: Frees the item. */
static void _wlmdock_handle_menu_item_destroy(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmdock_menu_item_t *item_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmdock_menu_item_t, destroy_listener);
    wlmtk_util_disconnect_listener(&item_ptr->triggered_listener);
    wlmtk_util_disconnect_listener(&item_ptr->destroy_listener);
    free(item_ptr);
}

/* ------------------------------------------------------------------------- */
/** Adds an item to the menu. */
static bool _wlmdock_menu_add(
    wlmdock_t *dock_ptr,
    const char *text_ptr,
    wlmdock_menu_action_t action)
{
    wlmdock_menu_item_t *item_ptr = logged_calloc(1, sizeof(*item_ptr));
    if (NULL == item_ptr) return false;
    item_ptr->dock_ptr = dock_ptr;
    item_ptr->action = action;
    item_ptr->menu_item_ptr = wlmtk_menu_item_create(
        wlmtk_menu_style_to_ref(dock_ptr->style_ptr->menu_style_ptr));
    if (NULL == item_ptr->menu_item_ptr ||
        !wlmtk_menu_item_set_text(item_ptr->menu_item_ptr, text_ptr)) {
        if (NULL != item_ptr->menu_item_ptr) {
            wlmtk_menu_item_destroy(item_ptr->menu_item_ptr);
        }
        free(item_ptr);
        return false;
    }
    wlmtk_util_connect_listener_signal(
        &wlmtk_menu_item_events(item_ptr->menu_item_ptr)->triggered,
        &item_ptr->triggered_listener,
        _wlmdock_handle_menu_item_triggered);
    wlmtk_util_connect_listener_signal(
        &wlmtk_menu_item_events(item_ptr->menu_item_ptr)->destroy,
        &item_ptr->destroy_listener,
        _wlmdock_handle_menu_item_destroy);
    wlmtk_menu_add_item(dock_ptr->menu_ptr, item_ptr->menu_item_ptr);
    return true;
}

/** Extension of the menu element's virtual method table. */
static const wlmtk_element_vmt_t _wlmdock_menu_vmt = {
    .pointer_button = _wlmdock_menu_pointer_button,
};

/* ------------------------------------------------------------------------- */
/**
 * Implements @ref wlmtk_element_vmt_t::pointer_button for the menu: Releasing
 * the right button over an item triggers it; elsewhere, the menu stays open
 * (it was a click). Pressing a button outside the menu closes it.
 */
bool _wlmdock_menu_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    wlmdock_t *dock_ptr = NULL;
    // The menu element is a child of the root container.
    if (NULL != element_ptr->parent_container_ptr) {
        dock_ptr = BS_CONTAINER_OF(
            element_ptr->parent_container_ptr, wlmdock_t, root_container);
    }
    if (NULL == dock_ptr || NULL == dock_ptr->menu_ptr) return true;

    if (WLMTK_BUTTON_DOWN == button_event_ptr->type &&
        !element_ptr->pointer_inside) {
        _wlmdock_close_menu(dock_ptr);
        return true;
    }
    if (BTN_RIGHT == button_event_ptr->button) {
        if (WLMTK_BUTTON_UP != button_event_ptr->type ||
            !element_ptr->pointer_inside) return true;
        for (size_t i = 0; i < wlmtk_menu_items_size(dock_ptr->menu_ptr); ++i) {
            wlmtk_menu_item_t *item_ptr = wlmtk_menu_item_at(
                dock_ptr->menu_ptr, i);
            if (wlmtk_menu_item_element(item_ptr)->pointer_inside &&
                WLMTK_MENU_ITEM_DISABLED != wlmtk_menu_item_get_state(
                    item_ptr)) {
                wlmtk_menu_item_trigger(item_ptr);
                break;
            }
        }
        return true;
    }
    return dock_ptr->menu_orig_vmt.pointer_button(
        element_ptr, button_event_ptr);
}

/* ------------------------------------------------------------------------- */
/** Starts a menu for `tile_ptr`: Closes the current one, creates a new one. */
static bool _wlmdock_menu_begin(wlmdock_t *dock_ptr, wlmtk_tile_t *tile_ptr)
{
    _wlmdock_destroy_menu(dock_ptr);
    if (NULL == dock_ptr->style_ptr->menu_style_ptr) return false;
    dock_ptr->menu_ptr = wlmtk_menu_create(
        wlmtk_menu_style_to_ref(dock_ptr->style_ptr->menu_style_ptr));
    if (NULL == dock_ptr->menu_ptr) return false;
    dock_ptr->menu_tile_ptr = tile_ptr;
    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * Shows the menu started by @ref _wlmdock_menu_begin: Next to its tile, on
 * the dock's surface, which grows for it while open.
 */
static void _wlmdock_menu_show(wlmdock_t *dock_ptr)
{
    wlmtk_util_connect_listener_signal(
        &wlmtk_menu_events(dock_ptr->menu_ptr)->request_close,
        &dock_ptr->menu_request_close_listener,
        _wlmdock_handle_menu_request_close);
    wlmtk_element_t *e = wlmtk_menu_element(dock_ptr->menu_ptr);
    wlmtk_container_add_element(&dock_ptr->root_container, e);

    // Not the toolkit's right-click mode: It tells a click from a drag by
    // the pointer's position in the menu, but the menu moves on the surface
    // when the surface grows for it at the left or top. Instead: Items are
    // triggered by a left click, or by releasing the right button over them.
    dock_ptr->menu_orig_vmt = wlmtk_element_extend(e, &_wlmdock_menu_vmt);
    wlmtk_menu_set_open(dock_ptr->menu_ptr, false);
    wlmtk_menu_set_open(dock_ptr->menu_ptr, true);
    _wlmdock_layout(dock_ptr);
    // Like the root menu: Gets all pointer events, to see the right button
    // released over an item, or a click elsewhere.
    wlmtk_container_pointer_grab(&dock_ptr->root_container, e);
}

/* ------------------------------------------------------------------------- */
/**
 * Opens a launcher's right-click menu, like on Window Maker: Launch, Kill
 * (when it launched processes), and Remove (stored in the state). The Dock
 * keeps its main tile, so it can't become unreachable.
 */
void _wlmdock_open_menu(
    wlmdock_launcher_t *launcher_ptr,
    void *ud_ptr)
{
    wlmdock_t *dock_ptr = ud_ptr;
    if (!_wlmdock_menu_begin(dock_ptr, wlmdock_launcher_tile(launcher_ptr))) {
        return;
    }
    dock_ptr->menu_launcher_ptr = launcher_ptr;

    bool rv = _wlmdock_menu_add(
        dock_ptr, wlmaker_i18n("Launch"), WLMDOCK_MENU_LAUNCH);
    if (wlmdock_launcher_has_processes(launcher_ptr)) {
        rv = rv && _wlmdock_menu_add(
            dock_ptr, wlmaker_i18n("Kill"), WLMDOCK_MENU_KILL);
    }
    rv = rv && _wlmdock_menu_add(
        dock_ptr, wlmaker_i18n("Remove"), WLMDOCK_MENU_REMOVE);
    if (!rv) {
        _wlmdock_destroy_menu(dock_ptr);
        return;
    }
    _wlmdock_menu_show(dock_ptr);
}

/* ------------------------------------------------------------------------- */
/** @return The default launchers of the dock's section. NULL if none. */
static bspl_array_t *_wlmdock_default_launchers(wlmdock_t *dock_ptr)
{
    bspl_dict_t *d = wlmaker_state_load_defaults(
        dock_ptr->files_ptr, dock_ptr->default_state_fname_ptr);
    bspl_array_t *a = bspl_dict_get_array(
        bspl_dict_get_dict(d, dock_ptr->section_ptr), "Launchers");
    if (NULL != a) a = bspl_array_ref(a);
    if (NULL != d) bspl_dict_unref(d);
    if (NULL != a && 0 == bspl_array_size(a)) {
        bspl_array_unref(a);
        a = NULL;
    }
    return a;
}

/* ------------------------------------------------------------------------- */
/**
 * Opens the Dock's menu, from its main tile: Moving the Dock to the other
 * side or end (not into the Clip's corner), and restoring the default
 * launchers.
 */
void _wlmdock_open_main_menu(
    wlmdock_maintile_t *maintile_ptr,
    void *ud_ptr)
{
    wlmdock_t *dock_ptr = ud_ptr;
    if (!_wlmdock_menu_begin(dock_ptr, wlmdock_maintile_tile(maintile_ptr))) {
        return;
    }

    bool rv = true;
    uint32_t corner = dock_ptr->positioning.edge | dock_ptr->positioning.anchor;
    if (0 != _wlmdock_flipped_corner(
            dock_ptr, WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) {
        rv = rv && _wlmdock_menu_add(
            dock_ptr,
            (corner & WLR_EDGE_LEFT) ?
            wlmaker_i18n("Move to Right Side") :
            wlmaker_i18n("Move to Left Side"),
            WLMDOCK_MENU_FLIP_SIDE);
    }
    if (0 != _wlmdock_flipped_corner(
            dock_ptr, WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) {
        rv = rv && _wlmdock_menu_add(
            dock_ptr,
            (corner & WLR_EDGE_TOP) ?
            wlmaker_i18n("Move to Bottom") : wlmaker_i18n("Move to Top"),
            WLMDOCK_MENU_FLIP_END);
    }
    bspl_array_t *a = _wlmdock_default_launchers(dock_ptr);
    if (NULL != a) {
        rv = rv && _wlmdock_menu_add(
            dock_ptr, wlmaker_i18n("Restore Default Launchers"),
            WLMDOCK_MENU_RESTORE);
        bspl_array_unref(a);
    }
    if (!rv || 0 == wlmtk_menu_items_size(dock_ptr->menu_ptr)) {
        _wlmdock_destroy_menu(dock_ptr);
        return;
    }
    _wlmdock_menu_show(dock_ptr);
}

/* ------------------------------------------------------------------------- */
/** Restores the default launchers: In the state, and on the dock. */
static void _wlmdock_restore_launchers(wlmdock_t *dock_ptr)
{
    bspl_array_t *defaults_ptr = _wlmdock_default_launchers(dock_ptr);
    if (NULL == defaults_ptr) return;
    bspl_dict_t *state_dict_ptr = wlmaker_state_load(
        dock_ptr->files_ptr, dock_ptr->state_fname_ptr);
    bspl_array_t *a = NULL;
    if (NULL != state_dict_ptr) {
        a = wlmaker_dock_launchers_with_defaults(
            bspl_dict_get_array(
                bspl_dict_get_dict(state_dict_ptr, dock_ptr->section_ptr),
                "Launchers"),
            defaults_ptr);
        bspl_dict_unref(state_dict_ptr);
    }
    bspl_array_unref(defaults_ptr);
    if (NULL == a) return;
    _wlmdock_set_launchers(dock_ptr, a);
    // Not those on the dock: It leaves out launchers without icon.
    _wlmdock_store_launchers_array(dock_ptr, a);
    bspl_array_unref(a);
}

/* ------------------------------------------------------------------------- */
/** @return Whether `dict_ptr` and `other_dict_ptr` write the same plist. */
static bool _wlmdock_dicts_equal(bspl_dict_t *dict_ptr,
                                 bspl_dict_t *other_dict_ptr)
{
    bs_dynbuf_t a = {}, b = {};
    bool rv = false;
    if (bs_dynbuf_init(&a, 1024, SIZE_MAX) &&
        bs_dynbuf_init(&b, 1024, SIZE_MAX) &&
        bspl_object_write(bspl_object_from_dict(dict_ptr), &a) &&
        bspl_object_write(bspl_object_from_dict(other_dict_ptr), &b)) {
        rv = a.length == b.length &&
            0 == memcmp(a.data_ptr, b.data_ptr, a.length);
    }
    bs_dynbuf_fini(&a);
    bs_dynbuf_fini(&b);
    return rv;
}

/* ------------------------------------------------------------------------- */
/**
 * Loads where the compositor places dock-apps among this dock's launchers:
 * For each launcher, the number of dock-apps right before it.
 *
 * @return An array of `*len_ptr` elements, to free(); NULL if there are
 *     none (or no layout is published: launchers come first, then).
 */
static size_t *_wlmdock_load_gaps(wlmdock_t *dock_ptr, size_t *len_ptr)
{
    *len_ptr = 0;
    char *fname_ptr = wlmaker_dock_layout_fname(getenv("WAYLAND_DISPLAY"));
    if (NULL == fname_ptr) return NULL;
    bspl_object_t *o = NULL;
    if (bs_file_realpath_is(fname_ptr, S_IFREG)) {
        o = bspl_create_object_from_plist_file(fname_ptr);
    }
    free(fname_ptr);
    bspl_array_t *a = bspl_dict_get_array(
        bspl_dict_get_dict(bspl_dict_from_object(o), dock_ptr->section_ptr),
        "Gaps");
    size_t n = NULL != a ? bspl_array_size(a) : 0;
    size_t *gaps_ptr = 0 < n ? logged_calloc(n, sizeof(size_t)) : NULL;
    bool any = false;
    for (size_t i = 0; NULL != gaps_ptr && i < n; ++i) {
        uint64_t v;
        const char *s_ptr = bspl_array_string_value_at(a, i);
        // At most a screen full: No runaway from a broken file.
        if (NULL != s_ptr && bs_strconvert_uint64(s_ptr, &v, 10) && 64 > v) {
            gaps_ptr[i] = v;
            any |= 0 < v;
        }
    }
    if (NULL != o) bspl_object_unref(o);
    if (!any) {
        if (NULL != gaps_ptr) free(gaps_ptr);
        return NULL;
    }
    *len_ptr = n;
    return gaps_ptr;
}

/* ------------------------------------------------------------------------- */
/**
 * Loads the cells the compositor gives the Clip's launchers on its grid, and
 * the slot the surface starts at (`Cells`, `Origin` of the "Clip" section).
 *
 * @return An array of `*len_ptr` elements, to free(); NULL if none are
 *     published (the launchers are then a column, as before the grid).
 */
static wlmdock_tilebox_cell_t *_wlmdock_load_cells(
    wlmdock_t *dock_ptr,
    size_t *len_ptr,
    int *origin_ptr)
{
    *len_ptr = 0;
    *origin_ptr = 1;
    char *fname_ptr = wlmaker_dock_layout_fname(getenv("WAYLAND_DISPLAY"));
    if (NULL == fname_ptr) return NULL;
    bspl_object_t *o = NULL;
    if (bs_file_realpath_is(fname_ptr, S_IFREG)) {
        o = bspl_create_object_from_plist_file(fname_ptr);
    }
    free(fname_ptr);
    bspl_dict_t *section_ptr = bspl_dict_get_dict(
        bspl_dict_from_object(o), dock_ptr->section_ptr);
    bspl_array_t *a = bspl_dict_get_array(section_ptr, "Cells");
    if (NULL == a) {
        if (NULL != o) bspl_object_unref(o);
        return NULL;
    }
    const char *origin_str_ptr = bspl_dict_get_string_value(
        section_ptr, "Origin");
    if (NULL != origin_str_ptr && 0 == strcmp(origin_str_ptr, "0")) {
        *origin_ptr = 0;
    }
    size_t n = bspl_array_size(a);
    // One more: Never NULL when published, also without launchers.
    wlmdock_tilebox_cell_t *cells_ptr = logged_calloc(
        n + 1, sizeof(wlmdock_tilebox_cell_t));
    for (size_t i = 0; NULL != cells_ptr && i < n; ++i) {
        wlmaker_clip_cell_t c = { .lane = 0, .slot = *origin_ptr + (int)i };
        if (!wlmaker_clip_cell_parse(bspl_array_string_value_at(a, i), &c)) {
            bs_log(BS_WARNING, "wlmdock: Bad cell %zu of the Clip.", i);
        }
        cells_ptr[i] = (wlmdock_tilebox_cell_t){ .lane = c.lane,
                                                 .slot = c.slot };
    }
    if (NULL != o) bspl_object_unref(o);
    if (NULL != cells_ptr) *len_ptr = n;
    return cells_ptr;
}

/* ------------------------------------------------------------------------- */
/** Removes the empty tiles left for dock-apps. */
static void _wlmdock_clear_gap_tiles(wlmdock_t *dock_ptr)
{
    for (size_t i = 0; i < dock_ptr->gap_tiles; ++i) {
        wlmtk_tile_t *t_ptr = &dock_ptr->gap_tiles_ptr[i];
        if (NULL != wlmtk_tile_element(t_ptr)->parent_container_ptr) {
            wlmdock_tilebox_remove_tile(dock_ptr->tilebox_ptr, t_ptr);
        }
        wlmtk_tile_fini(t_ptr);
    }
    if (NULL != dock_ptr->gap_tiles_ptr) free(dock_ptr->gap_tiles_ptr);
    dock_ptr->gap_tiles_ptr = NULL;
    dock_ptr->gap_tiles = 0;
}

/* ------------------------------------------------------------------------- */
/**
 * Creates `n` empty, transparent tiles: Room for the dock-apps the
 * compositor places there, over this surface.
 */
static bool _wlmdock_create_gap_tiles(wlmdock_t *dock_ptr, size_t n)
{
    if (0 == n) return true;
    dock_ptr->gap_tiles_ptr = logged_calloc(n, sizeof(wlmtk_tile_t));
    if (NULL == dock_ptr->gap_tiles_ptr) return false;
    const struct wlmtk_tile_style *ts_ptr = &dock_ptr->style_ptr->tile;
    // A freshly created buffer is all zero, ie. fully transparent.
    struct wlr_buffer *wlr_buffer_ptr = bs_gfxbuf_create_wlr_buffer(
        ts_ptr->size, ts_ptr->size);
    if (NULL == wlr_buffer_ptr) return false;
    for (size_t i = 0; i < n; ++i) {
        wlmtk_tile_t *t_ptr = &dock_ptr->gap_tiles_ptr[i];
        if (!wlmtk_tile_init(t_ptr, ts_ptr)) break;
        dock_ptr->gap_tiles = i + 1;
        wlmtk_tile_set_background_buffer(t_ptr, wlr_buffer_ptr);
        wlmtk_element_set_visible(wlmtk_tile_element(t_ptr), true);
    }
    wlr_buffer_drop(wlr_buffer_ptr);
    return dock_ptr->gap_tiles == n;
}

/* ------------------------------------------------------------------------- */
/**
 * Sets the dock's launchers to those of `launchers_array_ptr`, after the main
 * tile. Keeps the dock as it is when they are the same. Launchers that can't
 * be created (eg. a missing icon) are left out.
 */
void _wlmdock_set_launchers(
    wlmdock_t *dock_ptr,
    bspl_array_t *launchers_array_ptr)
{
    if (NULL == launchers_array_ptr) return;
    size_t cells_len = 0;
    int origin = 1;
    wlmdock_tilebox_cell_t *cells_ptr = dock_ptr->clip ?
        _wlmdock_load_cells(dock_ptr, &cells_len, &origin) : NULL;
    bool cells_equal = cells_len == dock_ptr->cells_len &&
        origin == dock_ptr->origin &&
        (NULL == cells_ptr) == (NULL == dock_ptr->cells_ptr) &&
        (0 == cells_len ||
         0 == memcmp(cells_ptr, dock_ptr->cells_ptr,
                     cells_len * sizeof(wlmdock_tilebox_cell_t)));
    if (NULL != dock_ptr->cells_ptr) free(dock_ptr->cells_ptr);
    dock_ptr->cells_ptr = cells_ptr;
    dock_ptr->cells_len = cells_len;
    if (origin != dock_ptr->origin) {
        // The surface starts at another slot: Its distance from the anchor.
        dock_ptr->origin = origin;
        bspl_dict_t *state_dict_ptr = wlmaker_state_load(
            dock_ptr->files_ptr, dock_ptr->state_fname_ptr);
        wlmtk_dock_positioning_t positioning;
        if (NULL != state_dict_ptr &&
            _wlmdock_load_positioning(dock_ptr, state_dict_ptr, &positioning)) {
            _wlmdock_set_positioning(dock_ptr, &positioning);
        }
        if (NULL != state_dict_ptr) bspl_dict_unref(state_dict_ptr);
    }
    size_t gaps_len;
    size_t *gaps_ptr = _wlmdock_load_gaps(dock_ptr, &gaps_len);
    bool gaps_equal = gaps_len == dock_ptr->gaps_len &&
        (0 == gaps_len ||
         0 == memcmp(gaps_ptr, dock_ptr->gaps_ptr, gaps_len * sizeof(size_t)));
    if (NULL != dock_ptr->gaps_ptr) free(dock_ptr->gaps_ptr);
    dock_ptr->gaps_ptr = gaps_ptr;
    dock_ptr->gaps_len = gaps_len;
    size_t n = wlmdock_tilebox_tiles(dock_ptr->tilebox_ptr, NULL, 0);
    wlmtk_tile_t **tiles_ptr = NULL;
    if (0 < n) {
        tiles_ptr = logged_calloc(n, sizeof(wlmtk_tile_t*));
        if (NULL == tiles_ptr) return;
        wlmdock_tilebox_tiles(dock_ptr->tilebox_ptr, tiles_ptr, n);
    }

    // Unchanged?
    size_t launchers = 0;
    bool equal = true;
    for (size_t i = 0; i < n; ++i) {
        wlmdock_launcher_t *l_ptr = wlmdock_launcher_from_tile(tiles_ptr[i]);
        if (NULL == l_ptr) continue;
        bspl_dict_t *d = bspl_dict_from_object(
            bspl_array_at(launchers_array_ptr, launchers));
        if (NULL == d ||
            !_wlmdock_dicts_equal(d, wlmdock_launcher_dict(l_ptr))) {
            equal = false;
        }
        ++launchers;
    }
    if (equal && gaps_equal && cells_equal &&
        launchers == bspl_array_size(launchers_array_ptr)) {
        if (NULL != tiles_ptr) free(tiles_ptr);
        return;
    }

    _wlmdock_destroy_menu(dock_ptr);
    for (size_t i = 0; i < n; ++i) {
        wlmdock_launcher_t *l_ptr = wlmdock_launcher_from_tile(tiles_ptr[i]);
        if (NULL == l_ptr) continue;
        wlmdock_tilebox_remove_tile(dock_ptr->tilebox_ptr, tiles_ptr[i]);
        wlmdock_launcher_destroy(l_ptr);
    }
    if (NULL != tiles_ptr) free(tiles_ptr);
    _wlmdock_clear_gap_tiles(dock_ptr);
    size_t gap_tiles = 0;
    for (size_t i = 0; i < dock_ptr->gaps_len; ++i) {
        gap_tiles += dock_ptr->gaps_ptr[i];
    }
    if (NULL != dock_ptr->cells_ptr) {
        // The Clip's grid: Each launcher in its cell. The dock-apps' cells
        // and the empty ones stay transparent.
        size_t n = bspl_array_size(launchers_array_ptr), k = 0;
        wlmtk_tile_t **tiles_ptr = 0 < n ?
            logged_calloc(n, sizeof(wlmtk_tile_t*)) : NULL;
        wlmdock_tilebox_cell_t *c_ptr = 0 < n ?
            logged_calloc(n, sizeof(wlmdock_tilebox_cell_t)) : NULL;
        int last = dock_ptr->origin;
        for (size_t i = 0; i < dock_ptr->cells_len; ++i) {
            if (0 == dock_ptr->cells_ptr[i].lane) {
                last = BS_MAX(last, dock_ptr->cells_ptr[i].slot);
            }
        }
        for (size_t i = 0; NULL != tiles_ptr && NULL != c_ptr && i < n; ++i) {
            bspl_dict_t *dict_ptr = bspl_dict_from_object(
                bspl_array_at(launchers_array_ptr, i));
            if (NULL == dict_ptr) continue;
            wlmdock_launcher_t *launcher_ptr =
                wlmdock_launcher_create_from_plist(
                    &dock_ptr->style_ptr->tile, dict_ptr,
                    dock_ptr->tracker_ptr, dock_ptr->subprocess_monitor_ptr,
                    dock_ptr->files_ptr);
            if (NULL == launcher_ptr) {
                bs_log(BS_WARNING, "wlmdock: Leaving out launcher %zu.", i);
                continue;
            }
            wlmdock_launcher_set_menu_handler(
                launcher_ptr, _wlmdock_open_menu, dock_ptr);
            tiles_ptr[k] = wlmdock_launcher_tile(launcher_ptr);
            // Without a published cell (not expected): After the column.
            c_ptr[k] = (k < dock_ptr->cells_len) ? dock_ptr->cells_ptr[k] :
                (wlmdock_tilebox_cell_t){ .lane = 0, .slot = ++last };
            ++k;
        }
        if (!wlmdock_tilebox_set_grid(
                dock_ptr->tilebox_ptr, tiles_ptr, c_ptr, k, dock_ptr->origin,
                dock_ptr->positioning.edge, &dock_ptr->style_ptr->tile)) {
            bs_log(BS_WARNING, "wlmdock: Failed to lay out the Clip's grid.");
        }
        if (NULL != c_ptr) free(c_ptr);
        if (NULL != tiles_ptr) free(tiles_ptr);
        return;
    }
    if (wlmdock_tilebox_is_grid(dock_ptr->tilebox_ptr)) {
        wlmdock_tilebox_set_grid(dock_ptr->tilebox_ptr, NULL, NULL, 0, 0,
                                 dock_ptr->positioning.edge,
                                 &dock_ptr->style_ptr->tile);
    }
    if (!_wlmdock_create_gap_tiles(dock_ptr, gap_tiles)) {
        bs_log(BS_WARNING, "wlmdock: Failed to leave room for dock-apps.");
    }

    size_t shown = 0, gap = 0;
    for (size_t i = 0; i < bspl_array_size(launchers_array_ptr); ++i) {
        bspl_dict_t *dict_ptr = bspl_dict_from_object(
            bspl_array_at(launchers_array_ptr, i));
        if (NULL == dict_ptr) {
            bs_log(BS_WARNING, "Elements of 'Launchers' must be dicts.");
            continue;
        }
        wlmdock_launcher_t *launcher_ptr = wlmdock_launcher_create_from_plist(
            &dock_ptr->style_ptr->tile,
            dict_ptr,
            dock_ptr->tracker_ptr,
            dock_ptr->subprocess_monitor_ptr,
            dock_ptr->files_ptr);
        if (NULL == launcher_ptr) {
            bs_log(BS_WARNING, "wlmdock: Leaving out launcher %zu.", i);
            continue;
        }
        wlmdock_launcher_set_menu_handler(
            launcher_ptr, _wlmdock_open_menu, dock_ptr);
        // Room for the dock-apps the compositor places before it.
        for (size_t g = 0;
             shown < dock_ptr->gaps_len && g < dock_ptr->gaps_ptr[shown] &&
                 gap < dock_ptr->gap_tiles;
             ++g) {
            wlmdock_tilebox_add_tile(dock_ptr->tilebox_ptr,
                                     &dock_ptr->gap_tiles_ptr[gap++]);
        }
        ++shown;
        wlmdock_tilebox_add_tile(
            dock_ptr->tilebox_ptr,
            wlmdock_launcher_tile(launcher_ptr));
    }
}

/* ------------------------------------------------------------------------- */
/** Closes the menu: Hides it now, destroys it from the event loop. */
void _wlmdock_close_menu(wlmdock_t *dock_ptr)
{
    if (NULL == dock_ptr->menu_ptr ||
        NULL != dock_ptr->menu_close_event_source_ptr) return;
    dock_ptr->menu_close_event_source_ptr = wl_event_loop_add_idle(
        wl_display_get_event_loop(dock_ptr->local_display_ptr),
        _wlmdock_idle_destroy_menu,
        dock_ptr);
}

/* ------------------------------------------------------------------------- */
/** Destroys the closed menu, from the event loop. */
void _wlmdock_idle_destroy_menu(void *data_ptr)
{
    wlmdock_t *dock_ptr = data_ptr;
    // The idle source is gone, once dispatched.
    dock_ptr->menu_close_event_source_ptr = NULL;
    _wlmdock_destroy_menu(dock_ptr);
    if (0 != dock_ptr->pending_flip) {
        uint32_t flip = dock_ptr->pending_flip;
        dock_ptr->pending_flip = 0;
        _wlmdock_flip(dock_ptr, flip);
    }
    if (dock_ptr->pending_restore) {
        dock_ptr->pending_restore = false;
        _wlmdock_restore_launchers(dock_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** Destroys the menu, if open. Shrinks the surface back to the tiles. */
void _wlmdock_destroy_menu(wlmdock_t *dock_ptr)
{
    if (NULL != dock_ptr->menu_close_event_source_ptr) {
        wl_event_source_remove(dock_ptr->menu_close_event_source_ptr);
        dock_ptr->menu_close_event_source_ptr = NULL;
    }
    if (NULL == dock_ptr->menu_ptr) return;

    wlmtk_element_t *e = wlmtk_menu_element(dock_ptr->menu_ptr);
    wlmtk_util_disconnect_listener(&dock_ptr->menu_request_close_listener);
    if (e->parent_container_ptr == &dock_ptr->root_container) {
        wlmtk_container_pointer_grab_release(&dock_ptr->root_container, e);
        wlmtk_container_remove_element(&dock_ptr->root_container, e);
    }
    wlmtk_menu_destroy(dock_ptr->menu_ptr);
    dock_ptr->menu_ptr = NULL;
    dock_ptr->menu_launcher_ptr = NULL;
    dock_ptr->menu_tile_ptr = NULL;
    _wlmdock_layout(dock_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Places the tiles and the menu on the surface: The menu beside the
 * launcher's tile, away from the edge; the tiles where they were on screen.
 */
void _wlmdock_layout(wlmdock_t *dock_ptr)
{
    wlmtk_element_t *tb_ptr = wlmdock_tilebox_element(dock_ptr->tilebox_ptr);
    if (NULL == dock_ptr->menu_ptr || NULL == dock_ptr->menu_tile_ptr) {
        wlmtk_element_set_position(tb_ptr, 0, 0);
        wlmtk_container_invalidate_layout(&dock_ptr->root_container);
        return;
    }
    wlmtk_element_t *m_ptr = wlmtk_menu_element(dock_ptr->menu_ptr);

    struct wlr_box tb = wlmtk_element_get_dimensions_box(tb_ptr);
    struct wlr_box m = wlmtk_element_get_dimensions_box(m_ptr);
    struct wlr_box t = wlmdock_tilebox_tile_box(
        dock_ptr->tilebox_ptr,
        dock_ptr->menu_tile_ptr);
    uint32_t edge = dock_ptr->positioning.edge;
    uint32_t anchor = dock_ptr->positioning.anchor;

    int tb_x = 0, tb_y = 0, m_x = 0, m_y = 0;
    if (WLR_EDGE_LEFT == edge || WLR_EDGE_RIGHT == edge) {
        if (WLR_EDGE_RIGHT == edge) {
            tb_x = m.width;
        } else {
            m_x = tb.width;
        }
        // Along the tile; growing away from the anchor.
        m_y = (WLR_EDGE_BOTTOM == anchor) ? t.y + t.height - m.height : t.y;
        if (0 > m_y) {
            tb_y = -m_y;
            m_y = 0;
        }
    } else {
        if (WLR_EDGE_BOTTOM == edge) {
            tb_y = m.height;
        } else {
            m_y = tb.height;
        }
        m_x = (WLR_EDGE_RIGHT == anchor) ? t.x + t.width - m.width : t.x;
        if (0 > m_x) {
            tb_x = -m_x;
            m_x = 0;
        }
    }
    wlmtk_element_set_position(tb_ptr, tb_x - tb.x, tb_y - tb.y);
    wlmtk_element_set_position(m_ptr, m_x - m.x, m_y - m.y);
    wlmtk_container_invalidate_layout(&dock_ptr->root_container);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_menu_events_t::request_close: Closes the menu. */
void _wlmdock_handle_menu_request_close(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmdock_t *dock_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmdock_t, menu_request_close_listener);
    _wlmdock_close_menu(dock_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmcl_client_events::pointer_leave: Closes the menu. */
void _wlmdock_handle_pointer_leave(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmdock_t *dock_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmdock_t, pointer_leave_listener);
    _wlmdock_close_menu(dock_ptr);
}

/* == End of wlmdock.c ===================================================== */
