/* ========================================================================= */
/**
 * @file zones.c
 *
 * Copyright (c) 2026 Big WindowMaker
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define _GNU_SOURCE
#include "zones.h"

#include <libbase/libbase.h>
#include <stdlib.h>

#ifndef WLMAKER_HAVE_ZONES

wlmaker_zones_t *wlmaker_zones_create(
    __UNUSED__ struct _wlmaker_server_t *server_ptr) { return NULL; }
void wlmaker_zones_destroy(__UNUSED__ wlmaker_zones_t *zones_ptr) {}
void wlmaker_zones_reload(__UNUSED__ wlmaker_zones_t *zones_ptr) {}
const char *wlmaker_zones_key_profile(
    __UNUSED__ const wlmaker_zones_t *zones_ptr) { return NULL; }
void wlmaker_zones_command(__UNUSED__ wlmaker_zones_t *zones_ptr,
                           __UNUSED__ const char *cmd_ptr,
                           char *out_ptr, size_t out_len)
{
    if (NULL != out_ptr && 0 < out_len) out_ptr[0] = '\0';
}

#else  // WLMAKER_HAVE_ZONES

#include <cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <libintl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define WLR_USE_UNSTABLE
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/edges.h>
#undef WLR_USE_UNSTABLE

#include "dynamic_workspaces.h"
#include "i18n.h"
#include "input/manager.h"
#include "scroll.h"
#include "server.h"
#include "overview.h"
#include "swipe.h"
#include "toolkit/toolkit.h"

#include "wz-config.h"
#include "wz-history.h"
#include "wz-ipc.h"
#include "wz-layout.h"
#include "wz-theme.h"
#include "wz-tile.h"

/**
 * Translates a text of wmake-zones (names of its built-in layouts and their
 * zones) through wmake-zones' own catalog, as its X11 overlay does.
 */
#define WZ_I18N(text) dgettext(WMAKE_ZONES_I18N_DOMAIN, (text))
/** The gettext domain of wmake-zones. */
#define WMAKE_ZONES_I18N_DOMAIN "wmake-zones"

/* == Declarations ========================================================= */

/** Maximum number of zones shown. */
#define ZONES_MAX 128
/** Windows remembered (restore geometry, tiling). */
#define WINDOWS_MAX 256
/** Tiling sets (output and workspace), each with a BSP tree and a ratio. */
#define TSETS_MAX 32
/** Layouts in the panel shown while dragging. */
#define STRIP_MAX 12

/** What the zones remember about a window. */
typedef struct {
    /** The window. NULL if the slot is free. */
    wlmtk_window_t            *window_ptr;
    /** Bounding box before it was snapped or tiled. */
    struct wlr_box            restore;
    /** Whether `restore` holds a box. */
    bool                      has_restore;
    /** Zone it was snapped to, -1 if none. */
    int                       zone;
    /** Whether the window is tiled. */
    bool                      tiled;
    /** The user took it out of the tiling. */
    bool                      user_float;
    /** Tiling order: Lower is the main window. */
    long                      order;
    /** Last box requested by the tiling. */
    struct wlr_box            expect;
    /** Per-application rules were looked up. */
    bool                      rule_done;
    /** Attempts to find the app ID before applying the rules anyway. */
    int                       rule_tries;
    /** Rule: Floats (no tiling). */
    bool                      rule_float;
    /** Rule: Left alone by zones and tiling. */
    bool                      rule_ignore;
    /** Did not fit its cell in the last tiling run: floats meanwhile. */
    bool                      fit_float;
    /** Same, in the run before (the log line comes once). */
    bool                      fit_prev;
    /** Minimum box that did not fit (for "windows -d"). */
    int                       fit_min_w;
    /** See @ref zones_window_t::fit_min_w. */
    int                       fit_min_h;
    /** The cell it did not fit. */
    int                       fit_cell_w;
    /** See @ref zones_window_t::fit_cell_w. */
    int                       fit_cell_h;
    /** The window takes part in the scrolling. */
    bool                      scrolled;
    /** Free mode (Zones or off) memory: Whether it holds a box. */
    bool                      has_free;
    /** Its box (with decorations) when the free mode was left. */
    struct wlr_box            free_box;
    /** Its zone then, -1 if none. */
    int                       free_zone;
    /** Whether it was maximized then. */
    bool                      free_max;
} zones_window_t;

/** Tiling set: One output on one workspace. */
typedef struct {
    /** Whether the slot is in use. */
    bool                      used;
    /** Output name. */
    char                      output[64];
    /** Workspace, from 1. */
    int                       workspace;
    /** Persistent BSP tree; leaf IDs are window pointers. */
    wz_bsp                    bsp;
    /** Ratio of the main area. */
    double                    ratio;
} zones_tset_t;

/** What the overlay shows. */
enum { OV_ZONES = 0, OV_TILE, OV_PICKER, OV_PREVIEW, OV_DROP };

/** Digests of what the `events` subscribers are told about. */
typedef struct {
    /** The mode. */
    uint64_t                  mode;
    /** Outputs: Their places and sizes. */
    uint64_t                  outputs;
    /** Workspaces: Order, names, outputs, the shown and the current ones. */
    uint64_t                  workspaces;
    /** Columns of the strips shown, and which of them are in view. */
    uint64_t                  layout;
    /** The surface with the keyboard. */
    uint64_t                  focus;
} zones_digest_t;

/** State of the zones. */
struct zones_conn;

struct _wlmaker_zones_t {
    /** Derived from a panel: The overlay, on the overlay layer. */
    wlmtk_panel_t             super_panel;
    /** Buffer showing the zones. */
    wlmtk_buffer_t            buffer;
    /** Original vmt of the buffer's element (pointer passthrough). */
    wlmtk_element_vmt_t       orig_buffer_vmt;
    /** Back-link. */
    wlmaker_server_t          *server_ptr;

    /** Configuration, shared with wmake-zones on X11. */
    wz_config                 cfg;
    /** Path of the configuration file. */
    char                      *cfg_path_ptr;
    /** Colors of the Window Maker theme. */
    wz_theme                  theme;

    /** Output the overlay is on, NULL if hidden. */
    struct wlr_output         *overlay_output_ptr;
    /** What the overlay shows, see OV_ZONES... */
    int                       ov_mode;
    /** Layout box of that output. */
    struct wlr_box            output_box;
    /** Zones shown, in layout coordinates. */
    wz_rect                   zones[ZONES_MAX];
    /** Optional names of the zones. */
    char                      *names[ZONES_MAX];
    /** Number of zones shown. */
    int                       nzones;
    /** Highlighted zones (-1 = none). */
    int                       hl_a;
    /** Second highlighted zone, when spanning two. */
    int                       hl_b;
    /** Target box for the window. */
    wz_rect                   target;
    /** Size the panel was given. */
    int                       width;
    /** Size the panel was given. */
    int                       height;

    /** Layout panel of the drag: shown. */
    bool                      strip;
    /** Number of layouts in the panel. */
    int                       strip_n;
    /** Their IDs. */
    char                      *strip_id[STRIP_MAX];
    /** Their trees. */
    char                      *strip_tree[STRIP_MAX];
    /** Their names, as shown. */
    char                      *strip_label[STRIP_MAX];
    /** Panel box, layout coordinates. */
    wz_rect                   strip_box;
    /** Cells of the panel. */
    wz_rect                   strip_cell[STRIP_MAX];
    /** Thumbnails in the cells. */
    wz_rect                   strip_thumb[STRIP_MAX];
    /** Height of the panel's title bar. */
    int                       strip_title_h;
    /** Thumbnail under the pointer, -1 if none. */
    int                       strip_hover;
    /** Zone of that thumbnail under the pointer, -1 if none. */
    int                       strip_mini;
    /** Chosen layout, -1 if none yet. */
    int                       strip_sel;
    /** The panel appeared under the pointer: counts once it left. */
    bool                      strip_wait_leave;
    /** Panel by the top edge: Stays until the drag ends. */
    bool                      strip_latched;
    /** Layout chosen in the panel (ID), NULL if none. */
    char                      *drag_layout_ptr;
    /** Its tree. */
    char                      *drag_tree_ptr;
    /** Tree of the zones shown, to tell when they change. */
    char                      *shown_tree_ptr;
    /** Timer: Picks the thumbnail under the pointer after a while. */
    struct wl_event_source    *dwell_timer_ptr;

    /** Window being dragged. */
    wlmtk_window_t            *drag_window_ptr;
    /** Its bounding box when the drag started. */
    struct wlr_box            drag_start;
    /** Last pointer position of the drag, layout coordinates. */
    double                    drag_x;
    /** Last pointer position of the drag, layout coordinates. */
    double                    drag_y;
    /** Escape was pressed during the drag. */
    bool                      cancelled;
    /** Temporary binding of Escape while dragging. */
    wlmim_keybinding_t        *esc_binding_ptr;
    /** Combo of that binding. */
    struct wlmim_keybinding_combo esc_combo;

    /** The zone picker (Super+Z) is open. */
    bool                      picker;
    /** Window the picker places. */
    wlmtk_window_t            *picker_window_ptr;
    /** Selected zone of the picker. */
    int                       picker_sel;

    /** Remembered windows. */
    zones_window_t            windows[WINDOWS_MAX];
    /** Counter for the tiling order. */
    long                      order_seq;
    /** Tiling sets. */
    zones_tset_t              tsets[TSETS_MAX];
    /** The scrolling. */
    wlmaker_scroll_t          *scroll_ptr;
    /** The workspaces that come and go, in the scrolling. */
    wlmaker_dynamic_workspaces_t *dynamic_ptr;
    /** The overview of the scrolling. */
    wlmaker_overview_t        *overview_ptr;
    /** Swipes on a touchpad, in the scrolling. */
    wlmaker_swipe_t           *swipe_ptr;
    /** The scrolling was entered, and did not find its strips yet. */
    bool                      scroll_entering;
    /** What was wrong in the configuration file, NULL if nothing was. */
    char                      *cfg_problem_ptr;
    /** Undo and redo. */
    wz_history                history;
    /** Window whose interactive resize ended, read when the timer fires. */
    wlmtk_window_t            *resized_window_ptr;

    /** Listening socket. */
    int                       listen_fd;
    /** Its event source. */
    struct wl_event_source    *listen_source_ptr;
    /** Path of the socket. */
    char                      *sock_path_ptr;
    /** The socket file this instance created (unlink only that one). */
    struct stat               sock_stat;
    /** Clients being read, without ever blocking the compositor. */
    struct zones_conn         *conn_ptr[8];
    /** Idle source: Tells the subscribers what changed. NULL if none due. */
    struct wl_event_source    *events_source_ptr;
    /** What the subscribers were last told. */
    zones_digest_t            digest;
    /** Idle source: Binds the keys of another profile. NULL if none due. */
    struct wl_event_source    *keys_source_ptr;
    /** Timer: Relayout of the tiling, coalesced. */
    struct wl_event_source    *tile_timer_ptr;
    /** Timer: Hides a preview. */
    struct wl_event_source    *preview_timer_ptr;
    /** Timer: Reads the size of a window after an interactive resize. */
    struct wl_event_source    *resize_timer_ptr;

    /** Listener for @ref wlmtk_desktop_events_t::window_move_begin. */
    struct wl_listener        move_begin_listener;
    /** Listener for @ref wlmtk_desktop_events_t::window_move_motion. */
    struct wl_listener        move_motion_listener;
    /** Listener for @ref wlmtk_desktop_events_t::window_move_end. */
    struct wl_listener        move_end_listener;
    /** Listener for @ref wlmtk_desktop_events_t::window_resize_end. */
    struct wl_listener        resize_end_listener;
    /** Listener for @ref wlmtk_desktop_events_t::window_mapped. */
    struct wl_listener        window_mapped_listener;
    /** Listener for @ref wlmtk_desktop_events_t::window_unmapped. */
    struct wl_listener        window_unmapped_listener;
    /** Listener for @ref wlmtk_desktop_events_t::window_transferred. */
    struct wl_listener        window_transferred_listener;
    /** Listener for @ref wlmtk_desktop_events_t::workspace_changed. */
    struct wl_listener        workspace_changed_listener;
    /** Listener for @ref wlmtk_desktop_events_t::usable_area_changed. */
    struct wl_listener        usable_area_listener;
    /** Listener for wlr_output_layout::events.change (hotplug, mode, scale). */
    struct wl_listener        output_layout_change_listener;
    /** Listener for the seat's `keyboard_state.events.focus_change`. */
    struct wl_listener        focus_change_listener;
};

static void _wlmaker_zones_overlay_hide(wlmaker_zones_t *zones_ptr);
static void _wlmaker_zones_redraw(wlmaker_zones_t *zones_ptr);
static void _wlmaker_zones_tile_mark(wlmaker_zones_t *zones_ptr);
static int _wlmaker_zones_tile_run(void *data_ptr);
static void _events_mark(wlmaker_zones_t *zones_ptr);
static void _picker_close(wlmaker_zones_t *zones_ptr);
static void _drag_update(wlmaker_zones_t *zones_ptr);
static void _wlmaker_zones_apply_drag_modifier(wlmaker_zones_t *zones_ptr,
                                               wlmtk_window_t *window_ptr);
static bool _free_restore(zones_window_t *w);
static void _free_save(zones_window_t *w);

/* == Helpers ============================================================== */

/** Appends to a reply buffer. */
static void _out(char *out_ptr, size_t len, const char *fmt_ptr, ...)
{
    if (NULL == out_ptr || 0 == len) return;
    size_t used = strlen(out_ptr);
    if (used + 1 >= len) return;
    va_list ap;
    va_start(ap, fmt_ptr);
    vsnprintf(out_ptr + used, len - used, fmt_ptr, ap);
    va_end(ap);
}

/** Replaces `*dest_ptr_ptr` by a copy of `src_ptr` (may be NULL). */
static void _set_str(char **dest_ptr_ptr, const char *src_ptr)
{
    free(*dest_ptr_ptr);
    *dest_ptr_ptr = NULL != src_ptr ? strdup(src_ptr) : NULL;
}

/** @return The remembered state of the window, creating it if asked. */
static zones_window_t *_win(wlmaker_zones_t *zones_ptr,
                            wlmtk_window_t *window_ptr,
                            bool create)
{
    if (NULL == window_ptr) return NULL;
    zones_window_t *free_ptr = NULL;
    for (int i = 0; i < WINDOWS_MAX; ++i) {
        if (zones_ptr->windows[i].window_ptr == window_ptr) {
            return &zones_ptr->windows[i];
        }
        if (NULL == free_ptr && NULL == zones_ptr->windows[i].window_ptr) {
            free_ptr = &zones_ptr->windows[i];
        }
    }
    if (!create || NULL == free_ptr) return NULL;
    *free_ptr = (zones_window_t){
        .window_ptr = window_ptr, .zone = -1, .free_zone = -1,
        .order = ++zones_ptr->order_seq };
    return free_ptr;
}

/** @return The output at the layout position, or the one of the cursor. */
static struct wlr_output *_output_at(wlmaker_zones_t *zones_ptr,
                                     double x, double y)
{
    struct wlr_output *o = wlr_output_layout_output_at(
        zones_ptr->server_ptr->wlr_output_layout_ptr, x, y);
    return NULL != o ? o : wlmaker_server_get_output_at_cursor(
        zones_ptr->server_ptr);
}

/** @return Layout box of the output. */
static struct wlr_box _output_box(wlmaker_zones_t *zones_ptr,
                                  struct wlr_output *output_ptr)
{
    struct wlr_box b = {};
    wlr_output_layout_get_box(zones_ptr->server_ptr->wlr_output_layout_ptr,
                              output_ptr, &b);
    return b;
}

/**
 * @return 1-based index of the workspace, as in the configuration's
 * [Workspace N]. The toolkit already numbers workspaces from 1 (the index is
 * the list size once the workspace is added).
 */
static int _workspace_index(wlmtk_workspace_t *workspace_ptr)
{
    const char *name_ptr;
    int index = 1;
    wlmtk_workspace_get_details(workspace_ptr, &name_ptr, &index);
    return index < 1 ? 1 : index;
}

/** @return 1-based index of the current workspace. */
static int _workspace_number(wlmaker_zones_t *zones_ptr)
{
    return _workspace_index(wlmtk_desktop_get_current_workspace(
                                zones_ptr->server_ptr->desktop_ptr));
}

/** @return The layout in effect on the output and workspace `number`. */
static const wz_layout_def *_layout_for(wlmaker_zones_t *zones_ptr,
                                        struct wlr_output *output_ptr,
                                        int number)
{
    if (NULL == output_ptr) return NULL;
    struct wlr_box b = _output_box(zones_ptr, output_ptr);
    return wz_config_layout_for_size(&zones_ptr->cfg, output_ptr->name,
                                     number, b.width, b.height);
}

/** @return The layout in effect on the output (or picked by its shape). */
static const wz_layout_def *_layout_of(wlmaker_zones_t *zones_ptr,
                                       struct wlr_output *output_ptr)
{
    return _layout_for(zones_ptr, output_ptr, _workspace_number(zones_ptr));
}

/** @return Whether automatic tiling is on for the output. */
static bool _autotile_on(wlmaker_zones_t *zones_ptr,
                         struct wlr_output *output_ptr)
{
    return NULL != output_ptr && wz_config_autotile_for(
        &zones_ptr->cfg, output_ptr->name, _workspace_number(zones_ptr));
}

/** Computes the zones of `tree_ptr` in the usable area of `output_ptr`. */
static int _zones_of_tree(wlmaker_zones_t *zones_ptr,
                          struct wlr_output *output_ptr,
                          const char *tree_ptr,
                          wz_rect *out_ptr,
                          char **names_ptr)
{
    if (NULL == output_ptr || NULL == tree_ptr) return 0;
    wz_node *t = wz_parse(tree_ptr, NULL);
    if (NULL == t) return 0;
    struct wlr_box u = wlmtk_desktop_get_usable_area(
        zones_ptr->server_ptr->desktop_ptr, output_ptr);
    int n = wz_compute(t, (wz_rect){ u.x, u.y, u.width, u.height },
                       zones_ptr->cfg.gap_in, zones_ptr->cfg.gap_out,
                       out_ptr, ZONES_MAX);
    if (n > ZONES_MAX) n = ZONES_MAX;
    if (NULL != names_ptr) {
        for (int i = 0; i < n; ++i) {
            wz_node *leaf = wz_leaf_nth(t, i);
            names_ptr[i] = (NULL != leaf && NULL != leaf->name) ?
                strdup(leaf->name) : NULL;
        }
    }
    wz_free(t);
    return n;
}

/** Computes the zones of the layout effective on `output_ptr`. */
static int _zones_for(wlmaker_zones_t *zones_ptr,
                      struct wlr_output *output_ptr,
                      wz_rect *out_ptr,
                      char **names_ptr)
{
    const wz_layout_def *l = _layout_of(zones_ptr, output_ptr);
    return NULL != l ? _zones_of_tree(zones_ptr, output_ptr, l->tree,
                                      out_ptr, names_ptr) : 0;
}

/** @return Whether zones may place the window (no dialog, rule or strip). */
static bool _snappable(wlmaker_zones_t *zones_ptr, wlmtk_window_t *window_ptr)
{
    if (NULL == window_ptr || wlmtk_window_is_fullscreen(window_ptr) ||
        wlmtk_window_is_dialog(window_ptr)) return false;
    zones_window_t *w = _win(zones_ptr, window_ptr, false);
    return NULL == w || (!w->rule_ignore && !w->scrolled);
}

/** Snaps the window to a box (layout coordinates, with decorations). */
/**
 * Tells the window (and its client) whether it is snapped or tiled: GTK and
 * Chrome then drop their shadows and rounded corners, as in a zone on X11.
 */
static void _sync_tiled(zones_window_t *w)
{
    if (NULL == w || NULL == w->window_ptr) return;
    wlmtk_window_set_tiled_edges(
        w->window_ptr,
        (w->tiled || w->scrolled || 0 <= w->zone) ?
        (WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT) : 0);
}

static void _snap(wlmaker_zones_t *zones_ptr,
                  wlmtk_window_t *window_ptr,
                  wz_rect target,
                  int zone)
{
    if (!_snappable(zones_ptr, window_ptr)) return;
    zones_window_t *w = _win(zones_ptr, window_ptr, true);
    if (NULL != w && !w->has_restore) {
        w->restore = wlmtk_window_get_bounding_box(window_ptr);
        w->has_restore = true;
    }
    if (NULL != w) w->zone = zone;
    _sync_tiled(w);
    struct wlr_box box = {
        .x = target.x, .y = target.y,
        .width = target.w, .height = target.h };
    wlmtk_window_request_bounding_box(window_ptr, &box);
}

/** Remembers and logs what is wrong in the configuration (NULL: Nothing). */
static void _config_problem(wlmaker_zones_t *zones_ptr, const char *problem_ptr)
{
    _set_str(&zones_ptr->cfg_problem_ptr, problem_ptr);
    if (NULL != problem_ptr) {
        bs_log(BS_ERROR, "zones: %s: %s", zones_ptr->cfg_path_ptr, problem_ptr);
    }
}

/** Saves a key of the shared configuration file. */
static void _save(wlmaker_zones_t *zones_ptr, const char *sec_ptr,
                  const char *key_ptr, const char *value_ptr)
{
    if (0 != wz_ini_set(zones_ptr->cfg_path_ptr, sec_ptr, key_ptr, value_ptr)) {
        bs_log(BS_WARNING, "zones: Failed to write %s", zones_ptr->cfg_path_ptr);
    }
}

/** Argument for @ref _cfg_get_cb. */
struct _cfg_get {
    /** Section looked for. */
    const char                *section_ptr;
    /** Key looked for. */
    const char                *key_ptr;
    /** Its value (malloc), NULL if absent. */
    char                      *value_ptr;
};

/** Callback of @ref _cfg_get. */
static void _cfg_get_cb(const char *section_ptr, const char *key_ptr,
                        const char *value_ptr, void *ud_ptr)
{
    struct _cfg_get *g = ud_ptr;
    if (0 == strcmp(section_ptr, g->section_ptr) &&
        0 == strcmp(key_ptr, g->key_ptr)) {
        _set_str(&g->value_ptr, value_ptr);
    }
}

/** @return The value of a key in the file (malloc), NULL if absent. */
static char *_cfg_get(wlmaker_zones_t *zones_ptr, const char *section_ptr,
                      const char *key_ptr)
{
    struct _cfg_get g = { section_ptr, key_ptr, NULL };
    wz_ini_parse_file(zones_ptr->cfg_path_ptr, _cfg_get_cb, &g);
    return g.value_ptr;
}

/* == Tiling sets ========================================================== */

/** @return The tiling set of the output on the current workspace. */
static zones_tset_t *_tset(wlmaker_zones_t *zones_ptr,
                           struct wlr_output *output_ptr,
                           bool create)
{
    if (NULL == output_ptr) return NULL;
    int ws = _workspace_number(zones_ptr);
    for (int i = 0; i < TSETS_MAX; ++i) {
        zones_tset_t *s = &zones_ptr->tsets[i];
        if (s->used && s->workspace == ws &&
            0 == strcmp(s->output, output_ptr->name)) return s;
    }
    if (!create) return NULL;
    for (int i = 0; i < TSETS_MAX; ++i) {
        zones_tset_t *s = &zones_ptr->tsets[i];
        if (s->used) continue;
        memset(s, 0, sizeof(*s));
        s->used = true;
        snprintf(s->output, sizeof(s->output), "%s", output_ptr->name);
        s->workspace = ws;
        s->ratio = zones_ptr->cfg.tile.master_ratio;
        return s;
    }
    return NULL;
}

/** Removes the window from every BSP tree. */
static void _tsets_forget(wlmaker_zones_t *zones_ptr, wlmtk_window_t *window_ptr)
{
    for (int i = 0; i < TSETS_MAX; ++i) {
        if (zones_ptr->tsets[i].used) {
            wz_bsp_remove(&zones_ptr->tsets[i].bsp, (long)(uintptr_t)window_ptr);
        }
    }
}

/* == History ============================================================== */

/** Describes the window for the history. `box_ptr` overrides its box. */
static void _hist_item(wlmaker_zones_t *zones_ptr,
                       wlmtk_window_t *window_ptr,
                       const struct wlr_box *box_ptr,
                       wz_hist_item *it)
{
    memset(it, 0, sizeof(*it));
    struct wlr_box b = NULL != box_ptr ? *box_ptr :
        wlmtk_window_get_bounding_box(window_ptr);
    zones_window_t *w = _win(zones_ptr, window_ptr, false);
    it->win = (uintptr_t)window_ptr;
    it->r = (wz_rect){ b.x, b.y, b.width, b.height };
    it->zone = -1;
    if (NULL == w) return;
    it->zone = w->zone;
    it->order = w->order;
    it->flags = (w->tiled ? WZ_HIST_TILED : 0) |
        (w->user_float ? WZ_HIST_USER_FLOAT : 0);
    if (w->has_restore) {
        it->flags |= WZ_HIST_HAS_RESTORE;
        it->restore = (wz_rect){ w->restore.x, w->restore.y,
                                 w->restore.width, w->restore.height };
    }
}

/** Opens a history step. */
static wz_hist_entry *_hist_begin(wlmaker_zones_t *zones_ptr)
{
    wz_history_set_depth(&zones_ptr->history, zones_ptr->cfg.history_depth);
    return wz_history_begin(&zones_ptr->history);
}

/** Adds the window, as it is now (or with `box_ptr`), to the step. */
static void _hist_add(wlmaker_zones_t *zones_ptr, wz_hist_entry *e,
                      wlmtk_window_t *window_ptr,
                      const struct wlr_box *box_ptr)
{
    if (NULL == e || NULL == window_ptr) return;
    wz_hist_item it;
    _hist_item(zones_ptr, window_ptr, box_ptr, &it);
    wz_hist_add(e, &it);
}

/** Adds the current value of a configuration key to the step. */
static void _hist_add_cfg(wlmaker_zones_t *zones_ptr, wz_hist_entry *e,
                          const char *section_ptr, const char *key_ptr)
{
    char *before_ptr = _cfg_get(zones_ptr, section_ptr, key_ptr);
    wz_hist_add_cfg(e, section_ptr, key_ptr, before_ptr);
    free(before_ptr);
}

/** One step with these windows. */
static void _hist_push(wlmaker_zones_t *zones_ptr,
                       wlmtk_window_t **windows_ptr, int n)
{
    wz_hist_entry *e = _hist_begin(zones_ptr);
    for (int i = 0; i < n; ++i) _hist_add(zones_ptr, e, windows_ptr[i], NULL);
    wz_history_commit(&zones_ptr->history);
}

/** A step with every remembered window, plus up to three keys. */
static void _hist_push_all(wlmaker_zones_t *zones_ptr,
                           const char *s1, const char *k1,
                           const char *s2, const char *k2,
                           const char *s3, const char *k3,
                           const char *s4, const char *k4)
{
    wz_hist_entry *e = _hist_begin(zones_ptr);
    if (NULL != s1) _hist_add_cfg(zones_ptr, e, s1, k1);
    if (NULL != s2) _hist_add_cfg(zones_ptr, e, s2, k2);
    if (NULL != s3) _hist_add_cfg(zones_ptr, e, s3, k3);
    if (NULL != s4) _hist_add_cfg(zones_ptr, e, s4, k4);
    for (int i = 0; i < WINDOWS_MAX; ++i) {
        if (NULL != zones_ptr->windows[i].window_ptr) {
            _hist_add(zones_ptr, e, zones_ptr->windows[i].window_ptr, NULL);
        }
    }
    wz_history_commit(&zones_ptr->history);
}

/** @return `r`, moved into an output if it lies on none (output removed). */
static struct wlr_box _reachable(wlmaker_zones_t *zones_ptr, wz_rect r)
{
    struct wlr_box b = { r.x, r.y, r.w, r.h };
    struct wlr_output_layout *l = zones_ptr->server_ptr->wlr_output_layout_ptr;
    if (NULL != wlr_output_layout_output_at(l, r.x + r.w / 2.0, r.y + r.h / 2.0)) {
        return b;
    }
    double cx, cy;
    wlr_output_layout_closest_point(l, NULL, r.x + r.w / 2.0, r.y + r.h / 2.0,
                                    &cx, &cy);
    struct wlr_output *o = wlr_output_layout_output_at(l, cx, cy);
    if (NULL == o) return b;
    struct wlr_box u = wlmtk_desktop_get_usable_area(
        zones_ptr->server_ptr->desktop_ptr, o);
    b.width = BS_MIN(b.width, u.width);
    b.height = BS_MIN(b.height, u.height);
    b.x = BS_MAX(u.x, BS_MIN(b.x, u.x + u.width - b.width));
    b.y = BS_MAX(u.y, BS_MIN(b.y, u.y + u.height - b.height));
    return b;
}

/** Undoes (redo = false) or redoes the last step. @return false if none. */
static bool _hist_step(wlmaker_zones_t *zones_ptr, bool redo)
{
    wz_hist_entry e;
    if (!wz_history_pop(&zones_ptr->history, redo, &e)) return false;
    wz_hist_entry *inv = wz_history_push_inverse(&zones_ptr->history, !redo);
    for (int i = 0; i < e.ncfg; ++i) {
        _hist_add_cfg(zones_ptr, inv, e.cfg[i].section, e.cfg[i].key);
        _save(zones_ptr, e.cfg[i].section, e.cfg[i].key, e.cfg[i].value);
    }
    if (0 < e.ncfg) wlmaker_zones_reload(zones_ptr);
    if (e.has_aux && 0 < e.n) {
        zones_window_t *w = _win(
            zones_ptr, (wlmtk_window_t*)e.items[0].win, false);
        zones_tset_t *s = NULL != w ? _tset(
            zones_ptr, wlmtk_window_get_wlr_output(w->window_ptr), true) : NULL;
        if (NULL != s) {
            wz_hist_set_aux(inv, lround(s->ratio * 10000));
            s->ratio = e.aux / 10000.0;
        }
    }
    for (int i = 0; i < e.n; ++i) {
        const wz_hist_item *it = &e.items[i];
        // Only windows still known: closed ones were forgotten.
        zones_window_t *w = _win(zones_ptr, (wlmtk_window_t*)it->win, false);
        if (NULL == w) continue;
        _hist_add(zones_ptr, inv, w->window_ptr, NULL);
        w->order = it->order;
        memset(&w->expect, 0, sizeof(w->expect));
        if (it->flags & WZ_HIST_TILED) {
            w->user_float = false;
            w->rule_float = false;
            continue;
        }
        struct wlr_box b = _reachable(zones_ptr, it->r);
        struct wlr_output *o = _output_at(zones_ptr, b.x + b.width / 2.0,
                                          b.y + b.height / 2.0);
        w->user_float = (it->flags & WZ_HIST_USER_FLOAT) ||
            (_autotile_on(zones_ptr, o) && !w->rule_float);
        if (w->tiled) {
            w->tiled = false;
            _sync_tiled(w);
            _tsets_forget(zones_ptr, w->window_ptr);
        }
        wlmtk_window_request_bounding_box(w->window_ptr, &b);
        w->zone = it->zone;
        _sync_tiled(w);
        w->has_restore = it->flags & WZ_HIST_HAS_RESTORE;
        w->restore = (struct wlr_box){ it->restore.x, it->restore.y,
                                       it->restore.w, it->restore.h };
    }
    wz_history_commit(&zones_ptr->history);
    wz_hist_entry_free(&e);
    _wlmaker_zones_tile_mark(zones_ptr);
    return true;
}

/* == Overlay ============================================================== */

/**
 * The overlay takes the pointer only while the picker is open (a click
 * picks a zone); during a drag, the drag continues below it.
 */
static bool _wlmaker_zones_buffer_accepts_motion(
    wlmtk_element_t *element_ptr,
    __UNUSED__ wlmtk_pointer_motion_event_t *motion_event_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_zones_t, buffer.super_element);
    return zones_ptr->picker;
}

static void _picker_apply(wlmaker_zones_t *zones_ptr, int idx);

/** A click on the picker: The zone under the pointer, or closes it. */
static bool _wlmaker_zones_buffer_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        element_ptr, wlmaker_zones_t, buffer.super_element);
    if (!zones_ptr->picker) return false;
    if (WLMTK_BUTTON_DOWN != button_event_ptr->type) return true;
    struct wlr_cursor *c = wlmim_wlr_cursor(zones_ptr->server_ptr->input_manager_ptr);
    for (int i = 0; i < zones_ptr->nzones; ++i) {
        if (wz_rect_contains(zones_ptr->zones[i], (int)c->x, (int)c->y)) {
            _picker_apply(zones_ptr, i);
            return true;
        }
    }
    _picker_close(zones_ptr);
    return true;
}

/**
 * Overlay: Spans the whole output. The drawing and the pointer go by the
 * output's box: With exclusive zone 0 the layout put the overlay in the
 * usable area instead, ie. right of the Clip, and everything drawn was off
 * by the Clip's width from where it is hit (the panel of layouts, the zones,
 * the picker). -1: Not moved by other panels.
 */
static const wlmtk_panel_positioning_t _wlmaker_zones_positioning = {
    .desired_width = 0,
    .desired_height = 0,
    .anchor = WLR_EDGE_BOTTOM | WLR_EDGE_TOP | WLR_EDGE_LEFT | WLR_EDGE_RIGHT,
    .exclusive_zone = -1
};

/** Panel's request_size: Remembers the size and redraws. */
static uint32_t _wlmaker_zones_request_size(
    wlmtk_panel_t *panel_ptr, int width, int height)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        panel_ptr, wlmaker_zones_t, super_panel);
    zones_ptr->width = width;
    zones_ptr->height = height;
    _wlmaker_zones_redraw(zones_ptr);
    return 0;
}

/** Virtual method table of the overlay panel. */
static const wlmtk_panel_vmt_t _wlmaker_zones_panel_vmt = {
    .request_size = _wlmaker_zones_request_size
};

/** Sets the cairo color from 0xRRGGBB and an alpha. */
static void _rgb(cairo_t *cr, unsigned rgb, double alpha)
{
    cairo_set_source_rgba(cr, (rgb >> 16 & 0xff) / 255.0,
                          (rgb >> 8 & 0xff) / 255.0,
                          (rgb & 0xff) / 255.0, alpha);
}

/** OpenStep bevel: light top/left, dark bottom/right. */
static void _bevel(cairo_t *cr, double x, double y, double w, double h,
                   int thick, double alpha)
{
    for (int t = 0; t < thick; ++t) {
        _rgb(cr, 0xffffff, alpha);
        cairo_rectangle(cr, x + t, y + t, w - 2 * t, 1);
        cairo_rectangle(cr, x + t, y + t, 1, h - 2 * t);
        cairo_fill(cr);
        _rgb(cr, 0x000000, alpha);
        cairo_rectangle(cr, x + t, y + h - 1 - t, w - 2 * t, 1);
        cairo_rectangle(cr, x + w - 1 - t, y + t, 1, h - 2 * t);
        cairo_fill(cr);
    }
}

/** Bevel of a pressed (sunken) button. */
static void _sunken(cairo_t *cr, double x, double y, double w, double h)
{
    _rgb(cr, 0x000000, 1);
    cairo_rectangle(cr, x, y, w, 1);
    cairo_rectangle(cr, x, y, 1, h);
    cairo_fill(cr);
    _rgb(cr, 0x555555, 1);
    cairo_rectangle(cr, x + 1, y + 1, w - 2, 1);
    cairo_rectangle(cr, x + 1, y + 1, 1, h - 2);
    cairo_fill(cr);
    _rgb(cr, 0xffffff, 1);
    cairo_rectangle(cr, x, y + h - 1, w, 1);
    cairo_rectangle(cr, x + w - 1, y, 1, h);
    cairo_fill(cr);
}

/** Horizontal gradient. */
static void _hgrad(cairo_t *cr, double x, double y, double w, double h,
                   unsigned c1, unsigned c2)
{
    cairo_pattern_t *p = cairo_pattern_create_linear(x, y, x + w, y);
    cairo_pattern_add_color_stop_rgb(p, 0, (c1 >> 16 & 0xff) / 255.0,
                                     (c1 >> 8 & 0xff) / 255.0, (c1 & 0xff) / 255.0);
    cairo_pattern_add_color_stop_rgb(p, 1, (c2 >> 16 & 0xff) / 255.0,
                                     (c2 >> 8 & 0xff) / 255.0, (c2 & 0xff) / 255.0);
    cairo_rectangle(cr, x, y, w, h);
    cairo_set_source(cr, p);
    cairo_fill(cr);
    cairo_pattern_destroy(p);
}

/** @return The highlight color: The configured one, or the title bar's. */
static unsigned _hl(wlmaker_zones_t *zones_ptr, bool second)
{
    if (WZ_COLOR_AUTO != zones_ptr->cfg.highlight) {
        return second ? wz_rgb_mix(zones_ptr->cfg.highlight, 0, 90) :
            zones_ptr->cfg.highlight;
    }
    return second ? zones_ptr->theme.ftitle2 : zones_ptr->theme.ftitle1;
}

/** Draws one zone: Panel, bevel, numbered tile, name. */
static void _draw_zone(wlmaker_zones_t *zones_ptr, cairo_t *cr,
                       int i, bool hl)
{
    wz_rect r = zones_ptr->zones[i];
    double x = r.x - zones_ptr->output_box.x, y = r.y - zones_ptr->output_box.y;
    int op = zones_ptr->cfg.opacity;
    _rgb(cr, hl ? _hl(zones_ptr, false) : zones_ptr->theme.menu_bg1,
         hl ? BS_MIN(235, 90 + op * 13 / 10) / 255.0 : (30 + op) / 255.0);
    cairo_rectangle(cr, x, y, r.w, r.h);
    cairo_fill(cr);
    _bevel(cr, x, y, r.w, r.h, hl ? 3 : 2, 0.85);
    if (OV_DROP == zones_ptr->ov_mode) return;

    int m = BS_MIN(r.w, r.h);
    int s = BS_MAX(28, BS_MIN(64, m / 4));
    double bx = x + r.w / 2 - s / 2, by = y + r.h / 2 - s / 2;
    cairo_pattern_t *p = cairo_pattern_create_linear(bx, by, bx + s, by + s);
    unsigned c1 = hl ? _hl(zones_ptr, false) : zones_ptr->theme.icon1;
    unsigned c2 = hl ? _hl(zones_ptr, true) : zones_ptr->theme.icon2;
    cairo_pattern_add_color_stop_rgb(p, 0, (c1 >> 16 & 0xff) / 255.0,
                                     (c1 >> 8 & 0xff) / 255.0, (c1 & 0xff) / 255.0);
    cairo_pattern_add_color_stop_rgb(p, 1, (c2 >> 16 & 0xff) / 255.0,
                                     (c2 >> 8 & 0xff) / 255.0, (c2 & 0xff) / 255.0);
    cairo_rectangle(cr, bx, by, s, s);
    cairo_set_source(cr, p);
    cairo_fill(cr);
    cairo_pattern_destroy(p);
    _bevel(cr, bx, by, s, s, 1, 0.9);

    if (zones_ptr->cfg.show_numbers || OV_PICKER == zones_ptr->ov_mode) {
        char num[16];
        snprintf(num, sizeof(num), "%d", i + 1);
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, s * 0.5);
        cairo_text_extents_t te;
        cairo_text_extents(cr, num, &te);
        double tx = bx + s / 2.0 - te.width / 2 - te.x_bearing;
        double ty = by + s / 2.0 - te.height / 2 - te.y_bearing;
        _rgb(cr, 0x000000, 0.8);
        cairo_move_to(cr, tx + 1, ty + 1);
        cairo_show_text(cr, num);
        _rgb(cr, 0xffffff, 1);
        cairo_move_to(cr, tx, ty);
        cairo_show_text(cr, num);
    }
    // Names of the built-in layouts' zones are in wmake-zones' catalog.
    const char *name_ptr = zones_ptr->names[i];
    if (NULL != name_ptr && '\0' != *name_ptr) name_ptr = WZ_I18N(name_ptr);
    if (NULL != name_ptr && r.h > s + 40) {
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 12);
        cairo_text_extents_t te;
        cairo_text_extents(cr, name_ptr, &te);
        _rgb(cr, hl ? zones_ptr->theme.ftitle_fg : zones_ptr->theme.menu_fg, 1);
        cairo_move_to(cr, x + r.w / 2.0 - te.width / 2 - te.x_bearing,
                      by + s + 16);
        cairo_show_text(cr, name_ptr);
    }
}

/** Cuts the text (at UTF-8 characters) to fit `max_w`, with an ellipsis. */
static void _fit_text(cairo_t *cr, char *buf, size_t len, const char *src,
                      double max_w)
{
    snprintf(buf, len, "%s", src);
    cairo_text_extents_t te;
    cairo_text_extents(cr, buf, &te);
    while (strlen(buf) > 3 && te.x_advance > max_w) {
        size_t l = strlen(buf) - 1;
        while (l > 0 && (buf[l] & 0xc0) == 0x80) --l;
        buf[l] = '\0';
        if (l > 3) {
            size_t k = l - 1;
            while (k > 0 && (buf[k] & 0xc0) == 0x80) --k;
            snprintf(buf + k, len - k, "\xe2\x80\xa6");
        }
        cairo_text_extents(cr, buf, &te);
    }
}

/** Hint bar of the picker, as a Window Maker menu title. */
static void _draw_picker_hint(wlmaker_zones_t *zones_ptr, cairo_t *cr)
{
    // Words, not arrow glyphs: The cairo toy font has no fallback, and the
    // common "Sans" fonts may lack the arrows (seen as empty boxes).
    const char *msg_ptr = wlmaker_i18n(
        "1-9 or arrows to choose \xc2\xb7 Enter snaps \xc2\xb7 "
        "Tab changes the layout \xc2\xb7 Esc cancels");
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 13);
    cairo_text_extents_t te;
    cairo_text_extents(cr, msg_ptr, &te);
    double w = te.x_advance + 28, h = 24;
    double x = (zones_ptr->width - w) / 2, y = zones_ptr->height - h - 48;
    _hgrad(cr, x, y, w, h, zones_ptr->theme.title_bg1, zones_ptr->theme.title_bg2);
    _bevel(cr, x, y, w, h, 1, 0.9);
    _rgb(cr, zones_ptr->theme.title_fg, 1);
    cairo_move_to(cr, x + 14, y + h / 2 - te.height / 2 - te.y_bearing);
    cairo_show_text(cr, msg_ptr);
}

/** Zones of thumbnail `i` of the panel, layout coordinates. */
static int _strip_minis(wlmaker_zones_t *zones_ptr, int i, wz_rect *out_ptr,
                        int max)
{
    wz_node *t = wz_parse(zones_ptr->strip_tree[i], NULL);
    if (NULL == t) return 0;
    wz_rect b = zones_ptr->strip_thumb[i];
    int n = wz_compute(t, (wz_rect){ b.x + 3, b.y + 3, b.w - 6, b.h - 6 },
                       2, 0, out_ptr, max);
    wz_free(t);
    return BS_MIN(n, max);
}

/** Draws the layout panel of the drag. */
static void _draw_strip(wlmaker_zones_t *zones_ptr, cairo_t *cr)
{
    if (!zones_ptr->strip || 0 >= zones_ptr->strip_n) return;
    const wz_theme *th = &zones_ptr->theme;
    double ox = zones_ptr->output_box.x, oy = zones_ptr->output_box.y;
    wz_rect b = zones_ptr->strip_box;
    double bx = b.x - ox, by = b.y - oy;
    int tth = zones_ptr->strip_title_h;
    _hgrad(cr, bx, by, b.w, tth, th->title_bg1, th->title_bg2);
    _bevel(cr, bx, by, b.w, tth, 1, 1);
    char buf[160];
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 12);
    _fit_text(cr, buf, sizeof(buf),
              wlmaker_i18n("Window layout: choose a layout, then a zone"),
              b.w - 16);
    _rgb(cr, th->title_fg, 1);
    cairo_move_to(cr, bx + 8, by + tth / 2.0 + 4);
    cairo_show_text(cr, buf);
    _hgrad(cr, bx, by + tth, b.w, b.h - tth, th->menu_bg1, th->menu_bg2);
    _bevel(cr, bx, by + tth, b.w, b.h - tth, 1, 1);
    for (int i = 0; i < zones_ptr->strip_n; ++i) {
        wz_rect c = zones_ptr->strip_cell[i];
        double cx = c.x - ox, cy = c.y - oy;
        bool sel = i == zones_ptr->strip_sel, hov = i == zones_ptr->strip_hover;
        if (sel) {
            _rgb(cr, wz_rgb_mix(th->menu_bg1, 0x000000, 40), 1);
            cairo_rectangle(cr, cx + 2, cy + 2, c.w - 4, c.h - 4);
            cairo_fill(cr);
            _sunken(cr, cx + 2, cy + 2, c.w - 4, c.h - 4);
        } else if (hov) {
            _rgb(cr, th->hl_bg, 1);
            cairo_rectangle(cr, cx + 2, cy + 2, c.w - 4, c.h - 4);
            cairo_fill(cr);
            _bevel(cr, cx + 2, cy + 2, c.w - 4, c.h - 4, 1, 1);
        }
        wz_rect t = zones_ptr->strip_thumb[i];
        double tx = t.x - ox, ty = t.y - oy;
        _rgb(cr, 0x1c2024, 1);
        cairo_rectangle(cr, tx, ty, t.w, t.h);
        cairo_fill(cr);
        _sunken(cr, tx - 1, ty - 1, t.w + 2, t.h + 2);
        wz_rect m[64];
        int k = _strip_minis(zones_ptr, i, m, 64);
        for (int j = 0; j < k; ++j) {
            bool on = hov && j == zones_ptr->strip_mini;
            unsigned col = on ? _hl(zones_ptr, false) :
                sel ? wz_rgb_mix(_hl(zones_ptr, false), 0xffffff, 120) : 0xc2c0c5;
            _rgb(cr, col, 1);
            cairo_rectangle(cr, m[j].x - ox, m[j].y - oy, m[j].w, m[j].h);
            cairo_fill(cr);
            if (m[j].w >= 4 && m[j].h >= 4) {
                _bevel(cr, m[j].x - ox, m[j].y - oy, m[j].w, m[j].h, 1, 0.9);
            }
        }
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                               sel ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 11);
        _fit_text(cr, buf, sizeof(buf), zones_ptr->strip_label[i], c.w - 8);
        cairo_text_extents_t te;
        cairo_text_extents(cr, buf, &te);
        _rgb(cr, hov && !sel ? th->hl_fg : th->menu_fg, 1);
        cairo_move_to(cr, cx + (c.w - te.x_advance) / 2, ty + t.h + 15);
        cairo_show_text(cr, buf);
    }
}

/** Redraws the overlay into a new buffer. */
void _wlmaker_zones_redraw(wlmaker_zones_t *zones_ptr)
{
    if (NULL == zones_ptr->overlay_output_ptr ||
        0 >= zones_ptr->width || 0 >= zones_ptr->height) return;
    struct wlr_buffer *wlr_buffer_ptr = bs_gfxbuf_create_wlr_buffer(
        zones_ptr->width, zones_ptr->height);
    if (NULL == wlr_buffer_ptr) return;
    cairo_t *cr = cairo_create_from_wlr_buffer(wlr_buffer_ptr);
    if (NULL == cr) {
        wlr_buffer_drop(wlr_buffer_ptr);
        return;
    }
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    for (int i = 0; i < zones_ptr->nzones; ++i) {
        _draw_zone(zones_ptr, cr, i, false);
    }
    if (0 <= zones_ptr->hl_a && zones_ptr->hl_a < zones_ptr->nzones) {
        if (0 <= zones_ptr->hl_b) {
            wz_rect t = zones_ptr->target;
            double x = t.x - zones_ptr->output_box.x;
            double y = t.y - zones_ptr->output_box.y;
            _rgb(cr, _hl(zones_ptr, false), (120 + zones_ptr->cfg.opacity) / 255.0);
            cairo_rectangle(cr, x, y, t.w, t.h);
            cairo_fill(cr);
            _bevel(cr, x, y, t.w, t.h, 3, 0.85);
        }
        _draw_zone(zones_ptr, cr, zones_ptr->hl_a, true);
        if (0 <= zones_ptr->hl_b) _draw_zone(zones_ptr, cr, zones_ptr->hl_b, true);
    }
    if (OV_PICKER == zones_ptr->ov_mode) _draw_picker_hint(zones_ptr, cr);
    _draw_strip(zones_ptr, cr);
    cairo_destroy(cr);
    wlmtk_buffer_set(&zones_ptr->buffer, wlr_buffer_ptr);
    wlr_buffer_drop(wlr_buffer_ptr);
}

/** Forgets the layout panel. */
static void _strip_clear(wlmaker_zones_t *zones_ptr)
{
    for (int i = 0; i < zones_ptr->strip_n; ++i) {
        free(zones_ptr->strip_id[i]);
        free(zones_ptr->strip_tree[i]);
        free(zones_ptr->strip_label[i]);
        zones_ptr->strip_id[i] = NULL;
        zones_ptr->strip_tree[i] = NULL;
        zones_ptr->strip_label[i] = NULL;
    }
    zones_ptr->strip_n = 0;
    zones_ptr->strip = false;
    zones_ptr->strip_hover = zones_ptr->strip_mini = zones_ptr->strip_sel = -1;
}

/** Lays out the layout panel on the output (at the bottom if asked). */
static void _strip_build(wlmaker_zones_t *zones_ptr,
                         struct wlr_output *output_ptr,
                         bool bottom)
{
    _strip_clear(zones_ptr);
    struct wlr_box u = wlmtk_desktop_get_usable_area(
        zones_ptr->server_ptr->desktop_ptr, output_ptr);
    struct wlr_box g = _output_box(zones_ptr, output_ptr);
    const int cell_w = 100, thumb_w = 78, pad = 6, title_h = 22, label_h = 18;
    int thumb_h = g.width > 0 ? thumb_w * g.height / g.width : thumb_w * 9 / 16;
    thumb_h = BS_MAX(30, BS_MIN(66, thumb_h));
    int cell_h = pad + thumb_h + 4 + label_h + pad / 2;
    const wz_layout_def *ls[STRIP_MAX];
    int n = wz_config_drag_layouts(&zones_ptr->cfg, ls, STRIP_MAX);
    n = BS_MIN(n, (u.width - 32 - 2 * pad) / cell_w);
    if (0 >= n) return;
    int w = n * cell_w + 2 * pad, h = title_h + cell_h + 2 * pad;
    int x = u.x + (u.width - w) / 2;
    int y = bottom ? u.y + u.height - h - 16 : u.y + 16;
    zones_ptr->strip_box = (wz_rect){ x, y, w, h };
    zones_ptr->strip_title_h = title_h;
    for (int i = 0; i < n; ++i) {
        zones_ptr->strip_id[i] = strdup(ls[i]->id);
        zones_ptr->strip_tree[i] = strdup(ls[i]->tree);
        const char *lab = NULL != ls[i]->label ? ls[i]->label :
            wz_builtin_label(ls[i]->id);
        // Built-in names are translated (wmake-zones' catalog); the user's
        // are shown as written.
        zones_ptr->strip_label[i] = strdup(
            NULL != ls[i]->label ? ls[i]->label :
            NULL != lab ? WZ_I18N(lab) : ls[i]->id);
        wz_rect c = { x + pad + i * cell_w, y + title_h + pad, cell_w, cell_h };
        zones_ptr->strip_cell[i] = c;
        zones_ptr->strip_thumb[i] = (wz_rect){
            c.x + (cell_w - thumb_w) / 2, c.y + pad, thumb_w, thumb_h };
    }
    zones_ptr->strip_n = n;
    zones_ptr->strip = true;
}

/**
 * @return The thumbnail under the point: -1 outside the panel, -2 on the
 * panel but not on a thumbnail. `*mini_ptr` gets its zone under the point.
 */
static int _strip_hit(wlmaker_zones_t *zones_ptr, int x, int y, int *mini_ptr)
{
    *mini_ptr = -1;
    if (!zones_ptr->strip || !wz_rect_contains(zones_ptr->strip_box, x, y)) {
        return -1;
    }
    for (int i = 0; i < zones_ptr->strip_n; ++i) {
        if (!wz_rect_contains(zones_ptr->strip_cell[i], x, y)) continue;
        if (wz_rect_contains(zones_ptr->strip_thumb[i], x, y)) {
            wz_rect m[64];
            int k = _strip_minis(zones_ptr, i, m, 64);
            for (int j = 0; j < k; ++j) {
                if (wz_rect_contains(m[j], x, y)) *mini_ptr = j;
            }
        }
        return i;
    }
    return -2;
}

/** Shows `n` zones on the output (replacing what is shown there). */
static void _wlmaker_zones_overlay_set(
    wlmaker_zones_t *zones_ptr,
    struct wlr_output *output_ptr,
    const wz_rect *zones,
    char **names,
    int n,
    int mode)
{
    if (zones_ptr->overlay_output_ptr != output_ptr) {
        _wlmaker_zones_overlay_hide(zones_ptr);
    }
    for (int i = 0; i < zones_ptr->nzones; ++i) {
        free(zones_ptr->names[i]);
        zones_ptr->names[i] = NULL;
    }
    n = BS_MAX(0, BS_MIN(n, ZONES_MAX));
    for (int i = 0; i < n; ++i) {
        zones_ptr->zones[i] = zones[i];
        zones_ptr->names[i] = NULL != names ? names[i] : NULL;
    }
    zones_ptr->nzones = n;
    zones_ptr->ov_mode = mode;
    zones_ptr->hl_a = zones_ptr->hl_b = -1;
    zones_ptr->output_box = _output_box(zones_ptr, output_ptr);
    if (NULL == zones_ptr->overlay_output_ptr) {
        wz_theme_load(&zones_ptr->theme, NULL);
        zones_ptr->overlay_output_ptr = output_ptr;
        // Adding the panel lays it out: request_size draws it.
        wlmtk_layer_add_panel(
            wlmtk_desktop_get_layer(zones_ptr->server_ptr->desktop_ptr,
                                    WLMTK_DESKTOP_LAYER_OVERLAY),
            &zones_ptr->super_panel, output_ptr);
    } else {
        _wlmaker_zones_redraw(zones_ptr);
    }
}

/** Shows the zones of a layout tree (NULL: the effective one). */
static void _wlmaker_zones_overlay_show(
    wlmaker_zones_t *zones_ptr,
    struct wlr_output *output_ptr,
    const char *tree_override_ptr,
    int mode)
{
    wz_rect zones[ZONES_MAX];
    char *names[ZONES_MAX] = {};
    int n = NULL != tree_override_ptr ?
        _zones_of_tree(zones_ptr, output_ptr, tree_override_ptr, zones, names) :
        _zones_for(zones_ptr, output_ptr, zones, names);
    _wlmaker_zones_overlay_set(zones_ptr, output_ptr, zones, names, n, mode);
}

/** Hides the overlay and releases its buffer. */
void _wlmaker_zones_overlay_hide(wlmaker_zones_t *zones_ptr)
{
    if (NULL == zones_ptr->overlay_output_ptr) return;
    wlmtk_layer_t *layer_ptr = wlmtk_panel_get_layer(&zones_ptr->super_panel);
    if (NULL != layer_ptr) {
        wlmtk_layer_remove_panel(layer_ptr, &zones_ptr->super_panel);
    }
    wlmtk_buffer_set(&zones_ptr->buffer, NULL);
    zones_ptr->overlay_output_ptr = NULL;
    zones_ptr->hl_a = zones_ptr->hl_b = -1;
    zones_ptr->width = zones_ptr->height = 0;
    _strip_clear(zones_ptr);
    free(zones_ptr->shown_tree_ptr);
    zones_ptr->shown_tree_ptr = NULL;
}

/* == Picker (Super+Z) ===================================================== */

/** Loads the zones of the picker's window output and selects one. */
static void _picker_load(wlmaker_zones_t *zones_ptr)
{
    wlmtk_window_t *window_ptr = zones_ptr->picker_window_ptr;
    struct wlr_output *o = wlmtk_window_get_wlr_output(window_ptr);
    _wlmaker_zones_overlay_show(zones_ptr, o, NULL, OV_PICKER);
    if (0 >= zones_ptr->nzones) {
        _picker_close(zones_ptr);
        return;
    }
    zones_window_t *w = _win(zones_ptr, window_ptr, false);
    struct wlr_box b = wlmtk_window_get_bounding_box(window_ptr);
    int sel = NULL != w && 0 <= w->zone && w->zone < zones_ptr->nzones ? w->zone :
        wz_zone_at(zones_ptr->zones, zones_ptr->nzones,
                   b.x + b.width / 2, b.y + b.height / 2);
    zones_ptr->picker_sel = BS_MAX(0, sel);
    zones_ptr->hl_a = zones_ptr->picker_sel;
    _wlmaker_zones_redraw(zones_ptr);
}

/** Snaps the picker's window to zone `idx` and closes the picker. */
void _picker_apply(wlmaker_zones_t *zones_ptr, int idx)
{
    wlmtk_window_t *window_ptr = zones_ptr->picker_window_ptr;
    if (0 <= idx && idx < zones_ptr->nzones && NULL != window_ptr) {
        wz_rect target = zones_ptr->zones[idx];
        _picker_close(zones_ptr);
        _hist_push(zones_ptr, &window_ptr, 1);
        _snap(zones_ptr, window_ptr, target, idx);
        return;
    }
    _picker_close(zones_ptr);
}

/** Keys of the picker: It has the keyboard while open. */
static bool _picker_key(xkb_keysym_t keysym, uint32_t modifiers, void *ud_ptr)
{
    wlmaker_zones_t *zones_ptr = ud_ptr;
    if (!zones_ptr->picker) return false;
    // Locked meanwhile: The keys belong to the lock screen (the password).
    if (wlmtk_desktop_locked(zones_ptr->server_ptr->desktop_ptr)) {
        _picker_close(zones_ptr);
        return false;
    }
    if (XKB_KEY_1 <= keysym && keysym <= XKB_KEY_9) {
        _picker_apply(zones_ptr, (int)(keysym - XKB_KEY_1));
        return true;
    }
    if (XKB_KEY_KP_1 <= keysym && keysym <= XKB_KEY_KP_9) {
        _picker_apply(zones_ptr, (int)(keysym - XKB_KEY_KP_1));
        return true;
    }
    int dir = -1;
    switch (keysym) {
    case XKB_KEY_Escape:
        _picker_close(zones_ptr);
        return true;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
    case XKB_KEY_space:
        _picker_apply(zones_ptr, zones_ptr->picker_sel);
        return true;
    case XKB_KEY_Tab:
    case XKB_KEY_ISO_Left_Tab: {
        // The layout of the shown output changes, not the pointer's.
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "layout %s",
                 (modifiers & WLR_MODIFIER_SHIFT) ||
                 XKB_KEY_ISO_Left_Tab == keysym ? "prev" : "next");
        wlmaker_zones_command(zones_ptr, cmd, NULL, 0);
        _picker_load(zones_ptr);
        return true;
    }
    case XKB_KEY_Left: case XKB_KEY_h: dir = WZ_LEFT; break;
    case XKB_KEY_Right: case XKB_KEY_l: dir = WZ_RIGHT; break;
    case XKB_KEY_Up: case XKB_KEY_k: dir = WZ_UP; break;
    case XKB_KEY_Down: case XKB_KEY_j: dir = WZ_DOWN; break;
    default:
        return true;
    }
    int n = wz_neighbor(zones_ptr->zones, zones_ptr->nzones,
                        zones_ptr->picker_sel, dir);
    if (0 <= n) {
        zones_ptr->picker_sel = n;
        zones_ptr->hl_a = n;
        _wlmaker_zones_redraw(zones_ptr);
    }
    return true;
}

/** @return The activated window of the current workspace. */
static wlmtk_window_t *_active(wlmaker_zones_t *zones_ptr)
{
    return wlmtk_workspace_get_activated_window(
        wlmtk_desktop_get_current_workspace(zones_ptr->server_ptr->desktop_ptr));
}

/** Opens the zone picker for the active window. */
static void _picker_open(wlmaker_zones_t *zones_ptr)
{
    if (zones_ptr->picker || NULL != zones_ptr->drag_window_ptr) return;
    if (wlmtk_desktop_locked(zones_ptr->server_ptr->desktop_ptr)) return;
    wlmtk_window_t *window_ptr = _active(zones_ptr);
    if (!_snappable(zones_ptr, window_ptr)) return;
    zones_ptr->picker = true;
    zones_ptr->picker_window_ptr = window_ptr;
    wlmim_set_key_grab(zones_ptr->server_ptr->input_manager_ptr,
                       _picker_key, zones_ptr);
    _picker_load(zones_ptr);
}

/** Closes the picker: Keyboard back, overlay gone. */
void _picker_close(wlmaker_zones_t *zones_ptr)
{
    if (!zones_ptr->picker) return;
    zones_ptr->picker = false;
    zones_ptr->picker_window_ptr = NULL;
    wlmim_set_key_grab(zones_ptr->server_ptr->input_manager_ptr, NULL, NULL);
    _wlmaker_zones_overlay_hide(zones_ptr);
}

/* == Drag ================================================================= */

/** Escape during a drag: Cancels the zones; the window goes back on drop. */
static bool _wlmaker_zones_escape(const struct wlmim_keybinding_combo *kc)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        kc, wlmaker_zones_t, esc_combo);
    if (NULL == zones_ptr->drag_window_ptr) return false;
    zones_ptr->cancelled = true;
    _wlmaker_zones_overlay_hide(zones_ptr);
    return true;
}

/** @return Whether the activation modifier is held. */
static bool _modifier_down(wlmaker_zones_t *zones_ptr)
{
    struct wlr_keyboard *kb = wlr_seat_get_keyboard(
        zones_ptr->server_ptr->wlr_seat_ptr);
    if (NULL == kb) return false;
    uint32_t m = wlr_keyboard_get_modifiers(kb);
    switch (zones_ptr->cfg.modifier) {
    case WZ_MOD_ALT: return m & WLR_MODIFIER_ALT;
    case WZ_MOD_CTRL: return m & WLR_MODIFIER_CTRL;
    case WZ_MOD_SHIFT: return m & WLR_MODIFIER_SHIFT;
    default: return m & WLR_MODIFIER_LOGO;
    }
}

/** Forgets the layout chosen in the panel. */
static void _drag_layout_clear(wlmaker_zones_t *zones_ptr)
{
    free(zones_ptr->drag_layout_ptr);
    free(zones_ptr->drag_tree_ptr);
    zones_ptr->drag_layout_ptr = zones_ptr->drag_tree_ptr = NULL;
}

/** Window move begins. */
static void _wlmaker_zones_handle_move_begin(struct wl_listener *listener_ptr,
                                             void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, move_begin_listener);
    wlmtk_window_move_event_t *ev = data_ptr;
    _picker_close(zones_ptr);
    zones_window_t *w = _win(zones_ptr, ev->window_ptr, false);
    bool tiled = NULL != w && (w->tiled || w->scrolled);
    if (!zones_ptr->cfg.zones && !tiled) return;
    if (!tiled && !_snappable(zones_ptr, ev->window_ptr)) return;
    if (NULL != w && w->scrolled) {
        wlmaker_scroll_drag_begin(zones_ptr->scroll_ptr, ev->window_ptr);
    }
    zones_ptr->drag_window_ptr = ev->window_ptr;
    zones_ptr->drag_start = wlmtk_window_get_bounding_box(ev->window_ptr);
    zones_ptr->drag_x = ev->x;
    zones_ptr->drag_y = ev->y;
    zones_ptr->cancelled = false;
    zones_ptr->strip_wait_leave = false;
    zones_ptr->strip_latched = false;
    _drag_layout_clear(zones_ptr);
    if (NULL == zones_ptr->esc_binding_ptr) {
        zones_ptr->esc_binding_ptr = wlmim_bind_key(
            zones_ptr->server_ptr->input_manager_ptr,
            &zones_ptr->esc_combo, _wlmaker_zones_escape);
    }
}

/** Window moves: Shows the zones of the output under the pointer. */
static void _wlmaker_zones_handle_move_motion(struct wl_listener *listener_ptr,
                                              void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, move_motion_listener);
    wlmtk_window_move_event_t *ev = data_ptr;
    if (ev->window_ptr != zones_ptr->drag_window_ptr) return;
    zones_ptr->drag_x = ev->x;
    zones_ptr->drag_y = ev->y;
    _drag_update(zones_ptr);
}

/** Cells of the tiling on the output (the boxes the tiling asked for). */
static int _tile_cells(wlmaker_zones_t *zones_ptr,
                       struct wlr_output *output_ptr,
                       wz_rect *out_ptr)
{
    int n = 0;
    for (int i = 0; i < WINDOWS_MAX && n < ZONES_MAX; ++i) {
        zones_window_t *w = &zones_ptr->windows[i];
        if (NULL == w->window_ptr || !w->tiled || 0 >= w->expect.width) continue;
        if (wlmtk_window_get_wlr_output(w->window_ptr) != output_ptr) continue;
        out_ptr[n++] = (wz_rect){ w->expect.x, w->expect.y,
                                  w->expect.width, w->expect.height };
    }
    return n;
}

/** Follows the drag: Panel of layouts, zones, highlighted target. */
void _drag_update(wlmaker_zones_t *zones_ptr)
{
    wlmtk_window_t *window_ptr = zones_ptr->drag_window_ptr;
    if (NULL == window_ptr || zones_ptr->cancelled) return;
    double px = zones_ptr->drag_x, py = zones_ptr->drag_y;
    struct wlr_box now = wlmtk_window_get_bounding_box(window_ptr);
    int dx = now.x - zones_ptr->drag_start.x, dy = now.y - zones_ptr->drag_start.y;
    if (NULL == zones_ptr->overlay_output_ptr &&
        dx * dx + dy * dy < zones_ptr->cfg.min_drag_px * zones_ptr->cfg.min_drag_px) {
        return;
    }
    struct wlr_output *output_ptr = _output_at(zones_ptr, px, py);
    if (NULL == output_ptr) return;
    struct wlr_box g = _output_box(zones_ptr, output_ptr);
    zones_window_t *w = _win(zones_ptr, window_ptr, false);
    if (NULL != w && w->scrolled) {
        // In a strip: Shows the place it would take among the columns.
        wz_rect target;
        output_ptr = wlmaker_scroll_drag_motion(
            zones_ptr->scroll_ptr, px, py, &target);
        if (NULL == output_ptr) {
            _wlmaker_zones_overlay_hide(zones_ptr);
        } else if (output_ptr != zones_ptr->overlay_output_ptr ||
                   0 != memcmp(&target, &zones_ptr->target, sizeof(target))) {
            _wlmaker_zones_overlay_set(
                zones_ptr, output_ptr, &target, NULL, 1, OV_DROP);
            zones_ptr->target = target;
        }
        return;
    }
    bool tile_mode = NULL != w && w->tiled && _autotile_on(zones_ptr, output_ptr);
    bool active = true;
    if (tile_mode) {
        active = true;
    } else if (!zones_ptr->cfg.zones) {
        active = false;
    } else if (WZ_ACTIVATE_MODIFIER == zones_ptr->cfg.activation) {
        active = _modifier_down(zones_ptr);
    } else if (WZ_ACTIVATE_EDGE == zones_ptr->cfg.activation) {
        int e = zones_ptr->cfg.edge_px;
        active = px < g.x + e || py < g.y + e ||
            px >= g.x + g.width - e || py >= g.y + g.height - e ||
            _modifier_down(zones_ptr);
    }
    if (!active) {
        _wlmaker_zones_overlay_hide(zones_ptr);
        return;
    }
    // First the layout (panel of thumbnails), then the zone.
    bool strip = false;
    if (!tile_mode) {
        switch (zones_ptr->cfg.drag_flow) {
        case WZ_FLOW_LAYOUTS:
            strip = true;
            break;
        case WZ_FLOW_LAYOUTS_MODIFIER:
            strip = _modifier_down(zones_ptr) || NULL != zones_ptr->drag_layout_ptr;
            break;
        case WZ_FLOW_LAYOUTS_EDGE:
            if (py < g.y + zones_ptr->cfg.edge_px) zones_ptr->strip_latched = true;
            strip = zones_ptr->strip_latched;
            break;
        default:
            break;
        }
    }
    // The layout chosen in the panel holds on the output it was chosen on.
    if (NULL != zones_ptr->drag_layout_ptr &&
        NULL != zones_ptr->overlay_output_ptr &&
        zones_ptr->overlay_output_ptr != output_ptr) {
        _drag_layout_clear(zones_ptr);
    }
    const char *tree_ptr = NULL;
    if (!tile_mode) {
        if (strip) {
            tree_ptr = zones_ptr->drag_tree_ptr;  // None yet: only the panel.
        } else {
            const wz_layout_def *l = _layout_of(zones_ptr, output_ptr);
            tree_ptr = NULL != l ? l->tree : NULL;
        }
    }
    int mode = tile_mode ? OV_TILE : OV_ZONES;
    bool rebuild = zones_ptr->overlay_output_ptr != output_ptr ||
        zones_ptr->ov_mode != mode || zones_ptr->strip != strip;
    bool changed = rebuild ||
        (NULL == tree_ptr) != (NULL == zones_ptr->shown_tree_ptr) ||
        (NULL != tree_ptr && 0 != strcmp(tree_ptr, zones_ptr->shown_tree_ptr));
    if (changed) {
        wz_rect zones[ZONES_MAX];
        char *names[ZONES_MAX] = {};
        int n = tile_mode ? _tile_cells(zones_ptr, output_ptr, zones) :
            NULL != tree_ptr ? _zones_of_tree(zones_ptr, output_ptr, tree_ptr,
                                              zones, names) : 0;
        if (0 >= n && !strip) return;
        if (rebuild) {
            _wlmaker_zones_overlay_hide(zones_ptr);
            if (strip) {
                // Away from the pointer: at the bottom when it is in the
                // upper third (unless the top edge asked for the panel).
                bool bottom = WZ_FLOW_LAYOUTS_EDGE != zones_ptr->cfg.drag_flow &&
                    py < g.y + g.height / 3.0;
                _strip_build(zones_ptr, output_ptr, bottom);
                zones_ptr->strip_wait_leave = wz_rect_contains(
                    zones_ptr->strip_box, (int)px, (int)py);
                for (int i = 0; i < zones_ptr->strip_n; ++i) {
                    if (NULL != zones_ptr->drag_layout_ptr &&
                        0 == strcmp(zones_ptr->strip_id[i],
                                    zones_ptr->drag_layout_ptr)) {
                        zones_ptr->strip_sel = i;
                    }
                }
            }
        }
        _wlmaker_zones_overlay_set(zones_ptr, output_ptr, zones, names, n, mode);
        _set_str(&zones_ptr->shown_tree_ptr, tree_ptr);
    }
    if (strip) {
        int mini = -1;
        int hit = _strip_hit(zones_ptr, (int)px, (int)py, &mini);
        if (zones_ptr->strip_wait_leave) {
            if (-1 != hit) {
                hit = -2;
                mini = -1;
            } else {
                zones_ptr->strip_wait_leave = false;
            }
        }
        if (-1 != hit) {
            // Over the panel: No zone highlighted below it.
            int hover = BS_MAX(-1, hit);
            if (hover != zones_ptr->strip_hover && NULL != zones_ptr->dwell_timer_ptr) {
                wl_event_source_timer_update(
                    zones_ptr->dwell_timer_ptr,
                    0 <= hover ? BS_MAX(1, zones_ptr->cfg.dwell_ms) : 0);
            }
            bool dirty = hover != zones_ptr->strip_hover ||
                mini != zones_ptr->strip_mini || 0 <= zones_ptr->hl_a;
            zones_ptr->strip_hover = hover;
            zones_ptr->strip_mini = 0 <= hover ? mini : -1;
            zones_ptr->hl_a = zones_ptr->hl_b = -1;
            if (dirty) _wlmaker_zones_redraw(zones_ptr);
            return;
        }
        if (0 <= zones_ptr->strip_hover) {
            if (NULL != zones_ptr->dwell_timer_ptr) {
                wl_event_source_timer_update(zones_ptr->dwell_timer_ptr, 0);
            }
            zones_ptr->strip_hover = zones_ptr->strip_mini = -1;
            _wlmaker_zones_redraw(zones_ptr);
        }
    }
    wz_rect target = {};
    int b = -1;
    int a = 0 < zones_ptr->nzones ?
        wz_target(zones_ptr->zones, zones_ptr->nzones, (int)px, (int)py,
                  tile_mode ? 0 : zones_ptr->cfg.span_px, &target, &b) : -1;
    if (a != zones_ptr->hl_a || b != zones_ptr->hl_b) {
        zones_ptr->hl_a = a;
        zones_ptr->hl_b = b;
        zones_ptr->target = target;
        _wlmaker_zones_redraw(zones_ptr);
    }
}

/** The pointer rested on a thumbnail: Its layout's zones are shown. */
static int _wlmaker_zones_dwell(void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = data_ptr;
    int i = zones_ptr->strip_hover;
    if (NULL == zones_ptr->drag_window_ptr || !zones_ptr->strip ||
        0 > i || i >= zones_ptr->strip_n || i == zones_ptr->strip_sel) return 0;
    _set_str(&zones_ptr->drag_layout_ptr, zones_ptr->strip_id[i]);
    _set_str(&zones_ptr->drag_tree_ptr, zones_ptr->strip_tree[i]);
    zones_ptr->strip_sel = i;
    _drag_update(zones_ptr);
    return 0;
}

/** Section holding the layout of the output ("General" or "Monitor X"). */
static void _layout_section(wlmaker_zones_t *zones_ptr,
                            struct wlr_output *output_ptr,
                            char *sec_ptr, size_t len)
{
    snprintf(sec_ptr, len, "General");
    for (int i = 0; i < zones_ptr->cfg.nscopes; ++i) {
        wz_scope *s = &zones_ptr->cfg.scopes[i];
        if (NULL != s->monitor && 0 == s->workspace && NULL != s->layout &&
            NULL != output_ptr && 0 == strcmp(s->monitor, output_ptr->name)) {
            snprintf(sec_ptr, len, "Monitor %s", s->monitor);
        }
    }
}

/** Window move ends: Snaps, puts it back (Escape), or restores its size. */
static void _wlmaker_zones_handle_move_end(struct wl_listener *listener_ptr,
                                           void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, move_end_listener);
    wlmtk_window_move_event_t *ev = data_ptr;
    if (NULL != zones_ptr->esc_binding_ptr) {
        wlmim_unbind_key(zones_ptr->server_ptr->input_manager_ptr,
                         zones_ptr->esc_binding_ptr);
        zones_ptr->esc_binding_ptr = NULL;
    }
    if (NULL != zones_ptr->dwell_timer_ptr) {
        wl_event_source_timer_update(zones_ptr->dwell_timer_ptr, 0);
    }
    if (ev->window_ptr != zones_ptr->drag_window_ptr) return;
    wlmtk_window_t *window_ptr = zones_ptr->drag_window_ptr;
    zones_ptr->drag_window_ptr = NULL;
    zones_window_t *w = _win(zones_ptr, window_ptr, false);

    if (zones_ptr->cancelled) {
        _wlmaker_zones_overlay_hide(zones_ptr);
        if (NULL != w && (w->tiled || w->scrolled)) {
            if (w->scrolled) {
                wlmaker_scroll_drag_end(zones_ptr->scroll_ptr, 0, 0, true);
            }
            _wlmaker_zones_tile_mark(zones_ptr);
        } else {
            wlmtk_window_request_bounding_box(window_ptr, &zones_ptr->drag_start);
        }
        _drag_layout_clear(zones_ptr);
        return;
    }
    if (NULL != w && w->scrolled) {
        _wlmaker_zones_overlay_hide(zones_ptr);
        _drag_layout_clear(zones_ptr);
        wlmaker_scroll_drag_end(zones_ptr->scroll_ptr, ev->x, ev->y, false);
        return;
    }
    if (NULL != w && w->tiled) {
        // Dropped on another tiled window: swap them.
        for (int i = 0; i < WINDOWS_MAX; ++i) {
            zones_window_t *o = &zones_ptr->windows[i];
            if (NULL == o->window_ptr || o == w || !o->tiled) continue;
            struct wlr_box ob = wlmtk_window_get_bounding_box(o->window_ptr);
            if (wlr_box_contains_point(&ob, ev->x, ev->y)) {
                wlmtk_window_t *pair[2] = { w->window_ptr, o->window_ptr };
                _hist_push(zones_ptr, pair, 2);
                long t = o->order;
                o->order = w->order;
                w->order = t;
                zones_tset_t *s = _tset(zones_ptr, _output_at(zones_ptr, ev->x, ev->y), false);
                if (NULL != s) {
                    wz_bsp_swap(&s->bsp, (long)(uintptr_t)w->window_ptr,
                                (long)(uintptr_t)o->window_ptr);
                }
                break;
            }
        }
        memset(&w->expect, 0, sizeof(w->expect));
        _wlmaker_zones_overlay_hide(zones_ptr);
        _wlmaker_zones_tile_mark(zones_ptr);
        return;
    }
    struct wlr_output *output_ptr = zones_ptr->overlay_output_ptr;
    // Dropped on the panel: On a zone of a thumbnail, snaps there; on the
    // rest of the panel, the window stays where it was dropped.
    if (NULL != output_ptr && zones_ptr->strip) {
        int mini = -1;
        int i = _strip_hit(zones_ptr, (int)ev->x, (int)ev->y, &mini);
        if (0 <= i && 0 <= mini) {
            wz_rect zones[ZONES_MAX];
            int n = _zones_of_tree(zones_ptr, output_ptr, zones_ptr->strip_tree[i],
                                   zones, NULL);
            if (mini < n) {
                _set_str(&zones_ptr->drag_layout_ptr, zones_ptr->strip_id[i]);
                zones_ptr->target = zones[mini];
                zones_ptr->hl_a = mini;
                zones_ptr->hl_b = -1;
            }
        } else if (-1 != i) {
            _wlmaker_zones_overlay_hide(zones_ptr);
            _drag_layout_clear(zones_ptr);
            return;
        }
    }
    if (NULL != output_ptr && 0 <= zones_ptr->hl_a) {
        zones_window_t *s = _win(zones_ptr, window_ptr, true);
        if (NULL != s && !s->has_restore) {
            s->restore = zones_ptr->drag_start;
            s->has_restore = true;
        }
        // One undo step: The window as before the drag and, if the layout
        // came from the panel and changed, the layout from before.
        wz_hist_entry *e = _hist_begin(zones_ptr);
        _hist_add(zones_ptr, e, window_ptr, &zones_ptr->drag_start);
        const wz_layout_def *cur = _layout_of(zones_ptr, output_ptr);
        bool change = NULL != zones_ptr->drag_layout_ptr &&
            (NULL == cur || 0 != strcmp(cur->id, zones_ptr->drag_layout_ptr));
        char sec[96];
        _layout_section(zones_ptr, output_ptr, sec, sizeof(sec));
        if (change) _hist_add_cfg(zones_ptr, e, sec, "Layout");
        wz_history_commit(&zones_ptr->history);
        wz_rect target = zones_ptr->target;
        int zone = zones_ptr->hl_a;
        if (change) {
            _save(zones_ptr, sec, "Layout", zones_ptr->drag_layout_ptr);
            wlmaker_zones_reload(zones_ptr);
        }
        _snap(zones_ptr, window_ptr, target, zone);
    } else if (NULL != w && w->zone >= 0 && w->has_restore &&
               zones_ptr->cfg.restore_size_on_unsnap) {
        // Dragged out of the zones: Back to the size from before.
        struct wlr_box now = wlmtk_window_get_bounding_box(window_ptr);
        double fx = now.width > 0 ? (ev->x - now.x) / now.width : 0.5;
        struct wlr_box r = {
            .x = (int)(ev->x - fx * w->restore.width), .y = now.y,
            .width = w->restore.width, .height = w->restore.height };
        w->zone = -1;
        _sync_tiled(w);
        w->has_restore = false;
        wlmtk_window_request_bounding_box(window_ptr, &r);
    } else if (NULL != w && 0 <= w->zone) {
        // Dragged out of the zones, the size the user gave it stays.
        w->zone = -1;
        _sync_tiled(w);
    }
    _wlmaker_zones_overlay_hide(zones_ptr);
    _drag_layout_clear(zones_ptr);
}

/** Interactive resize ended: Read the new size a bit later. */
static void _wlmaker_zones_handle_resize_end(struct wl_listener *listener_ptr,
                                             void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, resize_end_listener);
    wlmtk_window_move_event_t *ev = data_ptr;
    zones_window_t *w = _win(zones_ptr, ev->window_ptr, false);
    if (NULL == w || !(w->tiled || w->scrolled) || NULL == zones_ptr->resize_timer_ptr) return;
    zones_ptr->resized_window_ptr = ev->window_ptr;
    // The client adopts the size with its next commit.
    wl_event_source_timer_update(zones_ptr->resize_timer_ptr, 150);
}

/* == Tiling =============================================================== */

/** @return Whether the window can be tiled. */
static bool _tileable(wlmaker_zones_t *zones_ptr, wlmtk_window_t *window_ptr)
{
    zones_window_t *w = _win(zones_ptr, window_ptr, false);
    if (NULL != w && (w->user_float || w->rule_float || w->rule_ignore)) return false;
    if (wlmtk_window_is_fullscreen(window_ptr) ||
        wlmtk_window_is_minimized(window_ptr) ||
        wlmtk_window_is_dialog(window_ptr)) return false;
    if (!(wlmtk_window_get_properties(window_ptr) & WLMTK_WINDOW_PROPERTY_RESIZABLE)) {
        return false;
    }
    return true;
}

/** Sorts by tiling order. */
static int _by_order(const void *a, const void *b)
{
    const zones_window_t *x = *(zones_window_t *const *)a;
    const zones_window_t *y = *(zones_window_t *const *)b;
    return x->order < y->order ? -1 : x->order > y->order;
}

/**
 * Moves the window from one output into another, at the same relative place.
 * Take `from_ptr` before transferring the window: the transfer keeps its
 * position, but a workspace bound to an output gives it that output.
 */
static void _move_to_output(wlmaker_zones_t *zones_ptr,
                            wlmtk_window_t *window_ptr,
                            struct wlr_output *from_ptr,
                            struct wlr_output *to_ptr)
{
    if (NULL == to_ptr || from_ptr == to_ptr) return;
    struct wlr_box b = wlmtk_window_get_bounding_box(window_ptr);
    struct wlr_box ua = NULL != from_ptr ? wlmtk_desktop_get_usable_area(
        zones_ptr->server_ptr->desktop_ptr, from_ptr) : b;
    struct wlr_box ub = wlmtk_desktop_get_usable_area(
        zones_ptr->server_ptr->desktop_ptr, to_ptr);
    struct wlr_box n = { .width = BS_MIN(b.width, ub.width),
                         .height = BS_MIN(b.height, ub.height) };
    double fx = ua.width > n.width ? (double)(b.x - ua.x) / (ua.width - n.width) : 0.5;
    double fy = ua.height > n.height ? (double)(b.y - ua.y) / (ua.height - n.height) : 0.5;
    fx = BS_MAX(0, BS_MIN(1, fx));
    fy = BS_MAX(0, BS_MIN(1, fy));
    n.x = ub.x + (int)(fx * (ub.width - n.width));
    n.y = ub.y + (int)(fy * (ub.height - n.height));
    wlmtk_window_request_bounding_box(window_ptr, &n);
}

/**
 * Per-application rules, once per window: From the app ID (xdg-shell) or
 * WM_CLASS (XWayland), never only from the title. First the destination
 * (workspace, output), then the action. Dialogs are left alone.
 */
static void _apply_rules(wlmaker_zones_t *zones_ptr, zones_window_t *w)
{
    wlmtk_window_t *window_ptr = w->window_ptr;
    const char *app_id_ptr = wlmtk_window_get_app_id(window_ptr);
    // The app ID usually comes before the first commit; give it a few
    // relayouts before matching on what is known.
    if (NULL == app_id_ptr && ++w->rule_tries < 5) return;
    w->rule_done = true;
    const wz_rule *r = wz_config_match_rule(
        &zones_ptr->cfg, app_id_ptr, wlmtk_window_get_instance(window_ptr),
        wlmtk_window_get_title(window_ptr));
    if (NULL == r) return;
    bs_log(BS_INFO, "zones: Rule \"%s\" for %s", r->id,
           NULL != app_id_ptr ? app_id_ptr : "?");
    if (WZ_RULE_IGNORE == r->action) {
        w->rule_ignore = true;
        return;
    }
    if (wlmtk_window_is_dialog(window_ptr)) return;
    if (0 < r->workspace) {
        wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_workspace_at(
            zones_ptr->server_ptr->desktop_ptr, (size_t)(r->workspace - 1));
        wlmtk_workspace_t *cur_ptr = wlmtk_window_get_workspace(window_ptr);
        if (NULL != ws_ptr && NULL != cur_ptr && ws_ptr != cur_ptr) {
            wlmtk_workspace_send_window(window_ptr, ws_ptr);
        }
    }
    struct wlr_output *o = wlmtk_window_get_wlr_output(window_ptr);
    if (NULL != r->monitor) {
        struct wlr_output_layout_output *lo;
        wl_list_for_each(lo, &zones_ptr->server_ptr->wlr_output_layout_ptr->outputs, link) {
            if (0 == strcmp(lo->output->name, r->monitor) && lo->output != o) {
                wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_shown_workspace(
                    zones_ptr->server_ptr->desktop_ptr, lo->output);
                if (NULL != ws_ptr &&
                    NULL != wlmtk_workspace_get_wlr_output(ws_ptr)) {
                    wlmtk_workspace_transfer_window(window_ptr, ws_ptr);
                }
                _move_to_output(zones_ptr, window_ptr, o, lo->output);
                o = lo->output;
            }
        }
    }
    switch (r->action) {
    case WZ_RULE_FLOAT:
        w->rule_float = true;
        break;
    case WZ_RULE_ZONE: {
        // The window's workspace may not be the current one.
        wlmtk_workspace_t *ws_ptr = wlmtk_window_get_workspace(window_ptr);
        if (0 >= r->zone || NULL == o || NULL == ws_ptr) break;
        int number = _workspace_index(ws_ptr);
        if (wz_config_autotile_for(&zones_ptr->cfg, o->name, number)) break;
        wz_rect zones[ZONES_MAX];
        const wz_layout_def *l = NULL != r->layout ?
            wz_config_layout(&zones_ptr->cfg, r->layout) :
            _layout_for(zones_ptr, o, number);
        int n = NULL != l ? _zones_of_tree(zones_ptr, o, l->tree, zones, NULL) : 0;
        if (r->zone <= n) _snap(zones_ptr, window_ptr, zones[r->zone - 1], r->zone - 1);
        break;
    }
    default:
        break;
    }
}

/** The window's app ID for the log, "?" when it has none. */
static const char *_app_id(wlmtk_window_t *window_ptr)
{
    const char *a = wlmtk_window_get_app_id(window_ptr);
    return NULL != a ? a : "?";
}

/** Cells for the tiling set (output and workspace): `rects` in the order
 * of `set` (reordered by the BSP leaves). @return how many. */
static int _tile_compute(zones_tset_t *ts,
                         const wz_tile_params *p_ptr,
                         wz_rect area,
                         zones_window_t **set,
                         int k,
                         wz_rect *rects,
                         wlmtk_window_t *active_ptr)
{
    if (WZ_TILE_BSP == p_ptr->algo && NULL != ts) {
        // Persistent tree: Leaves of windows gone leave; new windows
        // split the leaf of the active one.
        long ids[WINDOWS_MAX];
        wz_rect tmp[WINDOWS_MAX];
        int m = wz_bsp_compute(&ts->bsp, area, 0, 0, tmp, ids, WINDOWS_MAX);
        for (int a = 0; a < m; ++a) {
            bool found = false;
            for (int j = 0; j < k; ++j) {
                found |= (long)(uintptr_t)set[j]->window_ptr == ids[a];
            }
            if (!found) wz_bsp_remove(&ts->bsp, ids[a]);
        }
        for (int j = 0; j < k; ++j) {
            if (!wz_bsp_has(&ts->bsp, (long)(uintptr_t)set[j]->window_ptr)) {
                wz_bsp_insert(&ts->bsp, (long)(uintptr_t)set[j]->window_ptr,
                              (long)(uintptr_t)active_ptr, area);
            }
        }
        int gi = p_ptr->gap_in, go = p_ptr->gap_out;
        if (p_ptr->smart_gaps && 1 == k) gi = go = 0;
        m = wz_bsp_compute(&ts->bsp, area, gi, go, tmp, ids, WINDOWS_MAX);
        zones_window_t *ord[WINDOWS_MAX];
        int c = 0;
        for (int a = 0; a < m && c < k; ++a) {
            for (int j = 0; j < k; ++j) {
                if ((long)(uintptr_t)set[j]->window_ptr == ids[a]) {
                    ord[c] = set[j];
                    rects[c++] = tmp[a];
                }
            }
        }
        memcpy(set, ord, sizeof(set[0]) * (size_t)c);
        k = c;
    } else {
        int m = wz_tile(p_ptr, area, k, rects, WINDOWS_MAX);
        k = BS_MAX(0, BS_MIN(k, m));
    }
    return k;
}

/** Tiles the windows of the current workspace, per output. */


/** @return the WLR_MODIFIER_* bits of "Ctrl+Alt"; 0 if empty or unknown. */
static uint32_t _drag_mods(const char *spec_ptr)
{
    if (NULL == spec_ptr) return 0;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", spec_ptr);
    uint32_t m = 0;
    char *save = NULL;
    for (char *tok = strtok_r(buf, "+ ", &save); NULL != tok;
         tok = strtok_r(NULL, "+ ", &save)) {
        if (0 == strcasecmp(tok, "Ctrl") || 0 == strcasecmp(tok, "Control")) {
            m |= WLR_MODIFIER_CTRL;
        } else if (0 == strcasecmp(tok, "Alt") || 0 == strcasecmp(tok, "Mod1")) {
            m |= WLR_MODIFIER_ALT;
        } else if (0 == strcasecmp(tok, "Super") || 0 == strcasecmp(tok, "Logo") ||
                   0 == strcasecmp(tok, "Mod4")) {
            m |= WLR_MODIFIER_LOGO;
        } else if (0 == strcasecmp(tok, "Shift")) {
            m |= WLR_MODIFIER_SHIFT;
        } else {
            return 0;  // Unknown: Grab nothing by mistake.
        }
    }
    return m;
}

/** Gives the window the drag modifier of the configuration (Ctrl+Alt). */
static void _wlmaker_zones_apply_drag_modifier(wlmaker_zones_t *zones_ptr,
                                               wlmtk_window_t *window_ptr)
{
    if (NULL == window_ptr) return;
    wlmtk_window_set_drag_modifier(window_ptr, _drag_mods(zones_ptr->cfg.drag_modifier));
}

/**
 * Implements @ref wlmim_swipe_filter_t: The middle button swipes with the
 * modifiers that move and resize a window with the other two.
 */
static bool _swipe_filter(void *ud_ptr, const wlmim_swipe_t *swipe_ptr)
{
    wlmaker_zones_t *zones_ptr = ud_ptr;
    uint32_t mods = _drag_mods(zones_ptr->cfg.drag_modifier);
    if (WLMIM_SWIPE_BEGIN == swipe_ptr->phase && 0 == swipe_ptr->fingers &&
        (0 == mods || mods != (mods & swipe_ptr->modifiers))) return false;
    return wlmaker_swipe_handle(zones_ptr->swipe_ptr, swipe_ptr);
}

/* == Scrolling and the memory of the free mode ============================ */

/** Remembers how the window is in the free mode (Zones or off). */
static void _free_save(zones_window_t *w)
{
    w->free_box = wlmtk_window_get_bounding_box(w->window_ptr);
    w->free_zone = w->zone;
    w->free_max = wlmtk_window_is_maximized(w->window_ptr);
    w->has_free = true;
}

/** Puts the window back as it was in the free mode. @return false if none. */
static bool _free_restore(zones_window_t *w)
{
    if (!w->has_free) return false;
    w->has_free = false;
    if (w->free_max) {
        wlmtk_window_request_maximized(w->window_ptr, true);
    } else {
        wlmtk_window_request_bounding_box(w->window_ptr, &w->free_box);
    }
    w->zone = w->free_zone;
    // Snapped: The box from before the snap stays (for "restore");
    // floating: That box was the one from before the tiling.
    if (0 > w->zone) w->has_restore = false;
    _sync_tiled(w);
    return true;
}

/** Implements @ref wlmaker_scroll_owner_t::accepts. */
static bool _scroll_accepts(void *ud_ptr, wlmtk_window_t *window_ptr)
{
    return _tileable(ud_ptr, window_ptr);
}

/** Implements @ref wlmaker_scroll_owner_t::entered. */
static void _scroll_entered(void *ud_ptr, wlmtk_window_t *window_ptr)
{
    wlmaker_zones_t *zones_ptr = ud_ptr;
    zones_window_t *w = _win(zones_ptr, window_ptr, true);
    if (NULL == w) return;
    if (w->tiled) {
        // From the tiling: The free memory was kept when it began.
        w->tiled = false;
        memset(&w->expect, 0, sizeof(w->expect));
        _tsets_forget(zones_ptr, window_ptr);
    } else {
        _free_save(w);
    }
    w->zone = -1;
    w->scrolled = true;
    _sync_tiled(w);
}

/** Implements @ref wlmaker_scroll_owner_t::left. */
static void _scroll_left(
    void *ud_ptr, wlmtk_window_t *window_ptr, bool restore)
{
    zones_window_t *w = _win(ud_ptr, window_ptr, false);
    if (NULL == w) return;
    w->scrolled = false;
    if (restore && !_free_restore(w)) {
        wlmtk_workspace_confine_within(
            wlmtk_window_get_workspace(window_ptr), window_ptr);
    }
    _sync_tiled(w);
}

/**
 * Runs a command on the strip of the active window.
 *
 * @return false if there is no such strip or command.
 */
static bool _scroll_cmd(wlmaker_zones_t *zones_ptr, const char *op, const char *arg,
                        char *out_ptr, size_t out_len)
{
    switch (wlmaker_scroll_command(zones_ptr->scroll_ptr, op, arg)) {
    case WLMAKER_SCROLL_OK:
        _out(out_ptr, out_len, "scroll=ok\n");
        return true;
    case WLMAKER_SCROLL_UNCHANGED:
        _out(out_ptr, out_len, "scroll=unchanged\n");
        return true;
    default:
        return false;
    }
}

/** Applies the rules to the windows of the workspace that had none yet. */
static void _rules_run_workspace(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    wlmaker_zones_t *zones_ptr = ud_ptr;
    bs_dllist_node_t *d = wlmtk_workspace_get_windows_dllist(
        wlmtk_workspace_from_dlnode(dlnode_ptr))->head_ptr;
    while (NULL != d) {
        zones_window_t *w = _win(zones_ptr, wlmtk_window_from_dlnode(d), true);
        d = d->next_ptr;
        if (NULL != w && !w->rule_done) _apply_rules(zones_ptr, w);
    }
}

/**
 * Applies the rules to the windows of every workspace. The scrolling arranges
 * them all, after the rules: A rule can move a window to another workspace.
 */
static void _rules_run(wlmaker_zones_t *zones_ptr)
{
    if (!zones_ptr->cfg.rules_enabled || 0 >= zones_ptr->cfg.nrules) return;
    wlmtk_desktop_for_each_workspace(
        zones_ptr->server_ptr->desktop_ptr, _rules_run_workspace, zones_ptr);
}

/** Implements @ref wlmaker_scroll_owner_t::prepare. */
static void _scroll_prepare(void *ud_ptr)
{
    wlmaker_zones_t *zones_ptr = ud_ptr;
    _rules_run(zones_ptr);
    if (zones_ptr->scroll_entering) {
        // The strips know their workspaces by number: None goes before that.
        zones_ptr->scroll_entering = false;
        wlmaker_scroll_mark(zones_ptr->scroll_ptr);
    } else {
        wlmaker_dynamic_workspaces_refresh(zones_ptr->dynamic_ptr);
    }
}

/** Implements @ref wlmaker_scroll_owner_t::arranged. */
static void _scroll_arranged(void *ud_ptr)
{
    wlmaker_zones_t *zones_ptr = ud_ptr;
    wlmaker_overview_mark(zones_ptr->overview_ptr);
    _events_mark(zones_ptr);
}

/** Implements the `keep` argument of @ref wlmaker_scroll_leave. */
static bool _keep_for_tiling(void *ud_ptr, struct wlr_output *wlr_output_ptr)
{
    return _autotile_on(ud_ptr, wlr_output_ptr);
}

/** Implements the `keep` argument of @ref wlmaker_scroll_leave. */
static bool _keep_all(
    __UNUSED__ void *ud_ptr,
    __UNUSED__ struct wlr_output *wlr_output_ptr)
{
    return true;
}

/** Has the scrolling, and its workspaces, as the configuration wants them. */
static void _scroll_enter(wlmaker_zones_t *zones_ptr)
{
    if (!wlmaker_dynamic_workspaces_as_configured(zones_ptr->dynamic_ptr)) {
        // The strips find their windows again, in the other workspaces.
        wlmaker_scroll_leave(zones_ptr->scroll_ptr, _keep_all);
        wlmaker_dynamic_workspaces_leave(zones_ptr->dynamic_ptr);
        if (zones_ptr->cfg.live.dynamic) {
            wlmaker_dynamic_workspaces_enter(zones_ptr->dynamic_ptr);
        }
    }
    if (!wlmaker_scroll_active(zones_ptr->scroll_ptr)) {
        zones_ptr->scroll_entering = true;
        wlmaker_scroll_enter(zones_ptr->scroll_ptr);
    }
    wlmaker_scroll_mark(zones_ptr->scroll_ptr);
}

int _wlmaker_zones_tile_run(void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = data_ptr;
    _events_mark(zones_ptr);
    wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_current_workspace(
        zones_ptr->server_ptr->desktop_ptr);
    if (NULL == ws_ptr) return 0;
    int wsn = _workspace_number(zones_ptr);

    if (zones_ptr->cfg.scroll) {
        _scroll_enter(zones_ptr);
        return 0;
    }
    // To the tiling, the windows stay for it. To Zones or off, they go back
    // to how they were there.
    wlmaker_overview_close(zones_ptr->overview_ptr);
    wlmaker_scroll_leave(zones_ptr->scroll_ptr, _keep_for_tiling);
    wlmaker_dynamic_workspaces_leave(zones_ptr->dynamic_ptr);
    ws_ptr = wlmtk_desktop_get_current_workspace(
        zones_ptr->server_ptr->desktop_ptr);
    _rules_run(zones_ptr);

    bs_dllist_t *list_ptr = wlmtk_workspace_get_windows_dllist(ws_ptr);
    zones_window_t *members[WINDOWS_MAX];
    struct wlr_output *outs[WINDOWS_MAX];
    int n = 0;
    for (bs_dllist_node_t *d = list_ptr->head_ptr; NULL != d; d = d->next_ptr) {
        wlmtk_window_t *window_ptr = wlmtk_window_from_dlnode(d);
        struct wlr_output *o = wlmtk_window_get_wlr_output(window_ptr);
        if (NULL == o) continue;
        bool on = wz_config_autotile_for(&zones_ptr->cfg, o->name, wsn);
        zones_window_t *w = _win(zones_ptr, window_ptr, on);
        if (NULL == w) continue;
        if (!on || !_tileable(zones_ptr, window_ptr)) {
            // Out of the mosaic: No longer "does not fit" (`windows -d`), and
            // back in it, it starts afresh.
            w->fit_float = false;
            w->fit_prev = false;
            if (w->tiled) {
                w->tiled = false;
                _sync_tiled(w);
                _tsets_forget(zones_ptr, window_ptr);
                memset(&w->expect, 0, sizeof(w->expect));
                if (_free_restore(w)) {
                    // As it was in the free mode (memory per mode).
                } else if (w->has_restore) {
                    wlmtk_window_request_bounding_box(window_ptr, &w->restore);
                    w->has_restore = false;
                    w->zone = -1;
                    _sync_tiled(w);
                }
            }
            continue;
        }
        if (n < WINDOWS_MAX) {
            members[n] = w;
            outs[n] = o;
            n++;
        }
    }
    // One output at a time.
    wlmtk_window_t *active_ptr = wlmtk_workspace_get_activated_window(ws_ptr);
    for (int i = 0; i < n; ++i) {
        if (NULL == outs[i]) continue;
        struct wlr_output *o = outs[i];
        zones_window_t *set[WINDOWS_MAX];
        int k = 0;
        for (int j = i; j < n; ++j) {
            if (outs[j] == o) {
                set[k++] = members[j];
                outs[j] = NULL;
            }
        }
        qsort(set, (size_t)k, sizeof(set[0]), _by_order);
        zones_tset_t *ts = _tset(zones_ptr, o, true);
        wz_tile_params p = zones_ptr->cfg.tile;
        p.algo = wz_config_algo_for(&zones_ptr->cfg, o->name, wsn);
        if (NULL != ts) p.master_ratio = ts->ratio;
        struct wlr_box u = wlmtk_desktop_get_usable_area(
            zones_ptr->server_ptr->desktop_ptr, o);
        wz_rect area = { u.x, u.y, u.width, u.height };
        wz_rect rects[WINDOWS_MAX];
        for (int j = 0; j < k; ++j) {
            set[j]->fit_prev = set[j]->fit_float;
            set[j]->fit_float = false;
        }
        // Who does not fit its cell (GTK4/libadwaita ask for large minimum
        // sizes: 760 wide for Pamac) floats, one at a time, the one
        // farthest from fitting first; with one window less the cells grow.
        // A single one that does not fit first swaps places with another
        // window when both fit then. Same as wmake-zones on X11.
        for (int pass = 0; pass < 16; ++pass) {
            k = _tile_compute(ts, &p, area, set, k, rects, active_ptr);
            int conflicts = 0, worst = -1;
            long worst_def = 0;
            for (int j = 0; j < k; ++j) {
                int mw, mh;
                wlmtk_window_get_min_bounding_size(set[j]->window_ptr, &mw, &mh);
                long def = (long)BS_MAX(0, mw - rects[j].w) + BS_MAX(0, mh - rects[j].h);
                if (0 >= def) continue;
                conflicts++;
                if (0 > worst || def > worst_def) {
                    worst = j;
                    worst_def = def;
                }
            }
            if (0 == conflicts) break;
            bool swapped = false;
            for (int j = 0; 1 == conflicts && j < k && !swapped; ++j) {
                if (j == worst) continue;
                int aw, ah, bw, bh;
                wlmtk_window_get_min_bounding_size(set[worst]->window_ptr, &aw, &ah);
                wlmtk_window_get_min_bounding_size(set[j]->window_ptr, &bw, &bh);
                if (aw > rects[j].w || ah > rects[j].h ||
                    bw > rects[worst].w || bh > rects[worst].h) continue;
                long o = set[worst]->order;
                set[worst]->order = set[j]->order;
                set[j]->order = o;
                if (NULL != ts) {
                    wz_bsp_swap(&ts->bsp, (long)(uintptr_t)set[worst]->window_ptr,
                                (long)(uintptr_t)set[j]->window_ptr);
                }
                zones_window_t *t = set[worst];
                set[worst] = set[j];
                set[j] = t;
                bs_log(BS_INFO, "zones: Tiling: %s swaps places to fit (minimum %dx%d)",
                       _app_id(set[j]->window_ptr), aw, ah);
                swapped = true;
            }
            if (swapped) continue;
            zones_window_t *w = set[worst];
            int mw, mh;
            wlmtk_window_get_min_bounding_size(w->window_ptr, &mw, &mh);
            w->fit_float = true;
            w->fit_min_w = mw;
            w->fit_min_h = mh;
            w->fit_cell_w = rects[worst].w;
            w->fit_cell_h = rects[worst].h;
            if (!w->fit_prev) {
                bs_log(BS_INFO, "zones: Tiling: %s does not fit the cell %dx%d "
                       "(minimum %dx%d), floats", _app_id(w->window_ptr),
                       rects[worst].w, rects[worst].h, mw, mh);
            }
            if (w->tiled) {
                w->tiled = false;
                _sync_tiled(w);
                _tsets_forget(zones_ptr, w->window_ptr);
                memset(&w->expect, 0, sizeof(w->expect));
                if (_free_restore(w)) {
                    // As it was in the free mode.
                } else if (w->has_restore) {
                    wlmtk_window_request_bounding_box(w->window_ptr, &w->restore);
                    w->has_restore = false;
                    w->zone = -1;
                    _sync_tiled(w);
                }
            }
            memmove(&set[worst], &set[worst + 1], sizeof(set[0]) * (size_t)(k - worst - 1));
            k--;
        }
        for (int j = 0; j < k; ++j) {
            zones_window_t *w = set[j];
            if (!w->tiled) {
                // Memory of the free mode (Zones or off), when entering.
                if (!w->has_free) _free_save(w);
                if (!w->has_restore) {
                    w->restore = wlmtk_window_get_bounding_box(w->window_ptr);
                    w->has_restore = true;
                }
                w->tiled = true;
                _sync_tiled(w);
            }
            struct wlr_box box = { rects[j].x, rects[j].y, rects[j].w, rects[j].h };
            if (memcmp(&box, &w->expect, sizeof(box)) != 0) {
                w->expect = box;
                wlmtk_window_request_bounding_box(w->window_ptr, &box);
            }
        }
    }
    return 0;
}

/** Schedules a relayout (coalesces bursts of events). */
void _wlmaker_zones_tile_mark(wlmaker_zones_t *zones_ptr)
{
    if (zones_ptr->cfg.scroll &&
        wlmaker_scroll_active(zones_ptr->scroll_ptr) &&
        wlmaker_dynamic_workspaces_as_configured(zones_ptr->dynamic_ptr)) {
        wlmaker_scroll_mark(zones_ptr->scroll_ptr);
    } else if (NULL != zones_ptr->tile_timer_ptr) {
        wl_event_source_timer_update(zones_ptr->tile_timer_ptr, 40);
    }
}

/** The size of a resized tiled window: New ratio of the main area. */
static int _wlmaker_zones_resize_done(void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = data_ptr;
    zones_window_t *w = _win(zones_ptr, zones_ptr->resized_window_ptr, false);
    zones_ptr->resized_window_ptr = NULL;
    if (NULL != w && w->scrolled) {
        wlmaker_scroll_resized(zones_ptr->scroll_ptr, w->window_ptr);
        return 0;
    }
    if (NULL == w || !w->tiled) return 0;
    struct wlr_output *o = wlmtk_window_get_wlr_output(w->window_ptr);
    zones_tset_t *ts = _tset(zones_ptr, o, true);
    if (NULL == ts) return 0;
    struct wlr_box b = wlmtk_window_get_bounding_box(w->window_ptr);
    struct wlr_box u = wlmtk_desktop_get_usable_area(
        zones_ptr->server_ptr->desktop_ptr, o);
    struct wlr_box c = w->expect;
    wz_tile_params p = zones_ptr->cfg.tile;
    p.algo = wz_config_algo_for(&zones_ptr->cfg, o->name,
                                _workspace_number(zones_ptr));
    if (WZ_TILE_MASTER == p.algo) {
        // The main window is the first in the order.
        long min = w->order;
        int count = 0;
        for (int i = 0; i < WINDOWS_MAX; ++i) {
            zones_window_t *x = &zones_ptr->windows[i];
            if (NULL == x->window_ptr || !x->tiled ||
                wlmtk_window_get_wlr_output(x->window_ptr) != o) continue;
            min = BS_MIN(min, x->order);
            ++count;
        }
        if (2 > count) return 0;
        bool horiz = WZ_POS_LEFT == p.master_pos || WZ_POS_RIGHT == p.master_pos;
        double span = horiz ? u.width : u.height;
        double size = horiz ? b.width : b.height;
        if (0 >= span) return 0;
        double ratio = w->order == min ? size / span : 1 - size / span;
        wz_hist_entry *e = _hist_begin(zones_ptr);
        wz_hist_set_aux(e, lround(ts->ratio * 10000));
        _hist_add(zones_ptr, e, w->window_ptr, &c);
        wz_history_commit(&zones_ptr->history);
        ts->ratio = BS_MAX(0.1, BS_MIN(0.9, ratio));
    } else if (WZ_TILE_BSP == p.algo && 0 < c.width) {
        long id = (long)(uintptr_t)w->window_ptr;
        if (b.width != c.width && 0 < u.width) {
            wz_bsp_resize(&ts->bsp, id, b.x != c.x ? WZ_LEFT : WZ_RIGHT,
                          (double)(b.width - c.width) / u.width);
        }
        if (b.height != c.height && 0 < u.height) {
            wz_bsp_resize(&ts->bsp, id, b.y != c.y ? WZ_UP : WZ_DOWN,
                          (double)(b.height - c.height) / u.height);
        }
    }
    memset(&w->expect, 0, sizeof(w->expect));
    _wlmaker_zones_tile_mark(zones_ptr);
    return 0;
}

/** Tiling off: All tiled windows back to where they were. */
static void _wlmaker_zones_untile_all(wlmaker_zones_t *zones_ptr)
{
    for (int i = 0; i < WINDOWS_MAX; ++i) {
        zones_window_t *w = &zones_ptr->windows[i];
        if (NULL == w->window_ptr) continue;
        w->fit_float = false;
        w->fit_prev = false;
        if (!w->tiled) continue;
        w->tiled = false;
        _sync_tiled(w);
        memset(&w->expect, 0, sizeof(w->expect));
        if (_free_restore(w)) {
            // As it was in the free mode.
        } else if (w->has_restore) {
            wlmtk_window_request_bounding_box(w->window_ptr, &w->restore);
            w->has_restore = false;
            w->zone = -1;
            _sync_tiled(w);
        }
    }
    for (int i = 0; i < TSETS_MAX; ++i) {
        if (zones_ptr->tsets[i].used) wz_bsp_clear(&zones_ptr->tsets[i].bsp);
    }
}

/** A window was mapped. */
static void _wlmaker_zones_handle_window_mapped(
    struct wl_listener *listener_ptr, void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, window_mapped_listener);
    // Remembered from the start: The tiling order follows the mapping order.
    _win(zones_ptr, data_ptr, true);
    _wlmaker_zones_apply_drag_modifier(zones_ptr, data_ptr);
    _wlmaker_zones_tile_mark(zones_ptr);
}

/** A window was unmapped: Forget it. */
static void _wlmaker_zones_handle_window_unmapped(
    struct wl_listener *listener_ptr, void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, window_unmapped_listener);
    zones_window_t *w = _win(zones_ptr, data_ptr, false);
    if (NULL != w) w->window_ptr = NULL;
    _tsets_forget(zones_ptr, data_ptr);
    wz_history_forget(&zones_ptr->history, (uintptr_t)data_ptr);
    if (zones_ptr->drag_window_ptr == data_ptr) {
        zones_ptr->drag_window_ptr = NULL;
        _wlmaker_zones_overlay_hide(zones_ptr);
    }
    if (zones_ptr->picker_window_ptr == data_ptr) _picker_close(zones_ptr);
    if (zones_ptr->resized_window_ptr == data_ptr) zones_ptr->resized_window_ptr = NULL;
    _wlmaker_zones_tile_mark(zones_ptr);
}

/** A window moved to another workspace: It leaves the tiling there. */
static void _wlmaker_zones_handle_window_transferred(
    struct wl_listener *listener_ptr, void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, window_transferred_listener);
    _tsets_forget(zones_ptr, data_ptr);
    _wlmaker_zones_tile_mark(zones_ptr);
}

/** The workspace changed. */
/**
 * The usable area changed (the Dock, the Clip or a panel moved, appeared or
 * went away): the tiling follows it. Before, the cells stayed where they
 * were, under the Dock or leaving a gap, until "apply again".
 */
static void _wlmaker_zones_handle_usable_area(
    struct wl_listener *listener_ptr, __UNUSED__ void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, usable_area_listener);
    _wlmaker_zones_tile_mark(zones_ptr);
}

/** An output was added, removed, moved or changed mode or scale. */
static void _wlmaker_zones_handle_output_layout_change(
    struct wl_listener *listener_ptr, __UNUSED__ void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, output_layout_change_listener);
    _picker_close(zones_ptr);
    _wlmaker_zones_overlay_hide(zones_ptr);
    wlmaker_overview_close(zones_ptr->overview_ptr);
    wlmaker_dynamic_workspaces_outputs_changed(zones_ptr->dynamic_ptr);
    wlmaker_scroll_outputs_changed(zones_ptr->scroll_ptr);
    _wlmaker_zones_tile_mark(zones_ptr);
    _events_mark(zones_ptr);
}

static void _wlmaker_zones_handle_workspace_changed(
    struct wl_listener *listener_ptr, __UNUSED__ void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, workspace_changed_listener);
    _picker_close(zones_ptr);
    _wlmaker_zones_tile_mark(zones_ptr);
    _events_mark(zones_ptr);
}

/** The keyboard went to another surface. */
static void _handle_focus_change(
    struct wl_listener *listener_ptr, __UNUSED__ void *data_ptr)
{
    _events_mark(BS_CONTAINER_OF(
        listener_ptr, wlmaker_zones_t, focus_change_listener));
}

/* == Commands ============================================================= */

/** Parses on/off/toggle. */
static bool _onoff(const char *arg_ptr, bool cur)
{
    if (NULL == arg_ptr || 0 == strcmp(arg_ptr, "toggle")) return !cur;
    if (0 == strcmp(arg_ptr, "on") || 0 == strcmp(arg_ptr, "true")) return true;
    if (0 == strcmp(arg_ptr, "off") || 0 == strcmp(arg_ptr, "false")) return false;
    return cur;
}

/** Snaps the window to zone `n` of its output (one undo step). */
static void _snap_to(wlmaker_zones_t *zones_ptr, wlmtk_window_t *window_ptr,
                     struct wlr_output *output_ptr, int n)
{
    wz_rect z[ZONES_MAX];
    int k = _zones_for(zones_ptr, output_ptr, z, NULL);
    if (0 <= n && n < k && _snappable(zones_ptr, window_ptr)) {
        _hist_push(zones_ptr, &window_ptr, 1);
        if (wlmtk_window_get_wlr_output(window_ptr) != output_ptr) {
            // Another output: Its own restore box is from there.
            zones_window_t *w = _win(zones_ptr, window_ptr, false);
            if (NULL != w) w->has_restore = false;
        }
        _snap(zones_ptr, window_ptr, z[n], n);
    }
}

/** Swaps the tiled window with its neighbour in the direction. */
static void _swap(wlmaker_zones_t *zones_ptr, zones_window_t *w, int dir)
{
    struct wlr_output *o = wlmtk_window_get_wlr_output(w->window_ptr);
    wz_rect cells[ZONES_MAX];
    zones_window_t *ws[ZONES_MAX];
    int n = 0, from = -1;
    for (int i = 0; i < WINDOWS_MAX && n < ZONES_MAX; ++i) {
        zones_window_t *x = &zones_ptr->windows[i];
        if (NULL == x->window_ptr || !x->tiled || 0 >= x->expect.width ||
            wlmtk_window_get_wlr_output(x->window_ptr) != o) continue;
        if (x == w) from = n;
        ws[n] = x;
        cells[n++] = (wz_rect){ x->expect.x, x->expect.y,
                                x->expect.width, x->expect.height };
    }
    int nb = 0 <= from ? wz_neighbor(cells, n, from, dir) : -1;
    if (0 > nb) return;
    zones_window_t *other = ws[nb];
    wlmtk_window_t *pair[2] = { w->window_ptr, other->window_ptr };
    _hist_push(zones_ptr, pair, 2);
    long t = w->order;
    w->order = other->order;
    other->order = t;
    zones_tset_t *s = _tset(zones_ptr, o, false);
    if (NULL != s) {
        wz_bsp_swap(&s->bsp, (long)(uintptr_t)w->window_ptr,
                    (long)(uintptr_t)other->window_ptr);
    }
    _wlmaker_zones_tile_mark(zones_ptr);
}

/**
 * @return The output next to `o` in the direction, NULL if none.
 *
 * @param zones_ptr
 * @param o
 * @param dir
 * @param px                  Set to a point at its near edge. May be NULL.
 * @param py
 */
static struct wlr_output *_output_beside(wlmaker_zones_t *zones_ptr, struct wlr_output *o,
                                         int dir, double *px, double *py)
{
    struct wlr_box ob = _output_box(zones_ptr, o);
    double x = ob.x + ob.width / 2.0, y = ob.y + ob.height / 2.0;
    if (WZ_LEFT == dir) x = ob.x - 1;
    if (WZ_RIGHT == dir) x = ob.x + ob.width + 1;
    if (WZ_UP == dir) y = ob.y - 1;
    if (WZ_DOWN == dir) y = ob.y + ob.height + 1;
    if (NULL != px) *px = x;
    if (NULL != py) *py = y;
    struct wlr_output *next = wlr_output_layout_output_at(
        zones_ptr->server_ptr->wlr_output_layout_ptr, x, y);
    return next != o ? next : NULL;
}

/** Moves the active window to the neighbouring zone (or output). */
static void _move(wlmaker_zones_t *zones_ptr, int dir)
{
    wlmtk_window_t *window_ptr = _active(zones_ptr);
    if (!_snappable(zones_ptr, window_ptr)) return;
    zones_window_t *w = _win(zones_ptr, window_ptr, false);
    if (NULL != w && w->tiled) {
        _swap(zones_ptr, w, dir);
        return;
    }
    struct wlr_output *o = wlmtk_window_get_wlr_output(window_ptr);
    wz_rect z[ZONES_MAX];
    int k = _zones_for(zones_ptr, o, z, NULL);
    if (0 >= k) return;
    struct wlr_box b = wlmtk_window_get_bounding_box(window_ptr);
    int from = (NULL != w && 0 <= w->zone && w->zone < k) ? w->zone : -1;
    if (0 > from) {
        _snap_to(zones_ptr, window_ptr, o,
                 wz_zone_at(z, k, b.x + b.width / 2, b.y + b.height / 2));
        return;
    }
    int nb = wz_neighbor(z, k, from, dir);
    if (0 <= nb) {
        _snap_to(zones_ptr, window_ptr, o, nb);
        return;
    }
    double px, py;
    struct wlr_output *next = _output_beside(zones_ptr, o, dir, &px, &py);
    if (NULL == next) return;
    k = _zones_for(zones_ptr, next, z, NULL);
    if (0 < k) _snap_to(zones_ptr, window_ptr, next, wz_zone_at(z, k, (int)px, (int)py));
}

/**
 * Focuses the window next to the active one in the direction: The most
 * natural one (see wz_focus_pick), on any output (FocusEdge=cross), only on
 * the active window's output (stop), or wrapping around on it (wrap).
 */
static void _focus(wlmaker_zones_t *zones_ptr, int dir)
{
    wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_current_workspace(
        zones_ptr->server_ptr->desktop_ptr);
    wlmtk_window_t *active_ptr = _active(zones_ptr);
    if (NULL == ws_ptr || NULL == active_ptr) return;
    struct wlr_output *o = wlmtk_window_get_wlr_output(active_ptr);
    bool only_output = WZ_FOCUS_CROSS != zones_ptr->cfg.focus_edge;
    wz_rect r[WINDOWS_MAX];
    wlmtk_window_t *ws[WINDOWS_MAX];
    int n = 0;
    bs_dllist_t *list_ptr = wlmtk_workspace_get_windows_dllist(ws_ptr);
    for (bs_dllist_node_t *d = list_ptr->head_ptr;
         NULL != d && n < WINDOWS_MAX; d = d->next_ptr) {
        wlmtk_window_t *c = wlmtk_window_from_dlnode(d);
        if (c == active_ptr || wlmtk_window_is_minimized(c)) continue;
        if (only_output && wlmtk_window_get_wlr_output(c) != o) continue;
        bool visible;
        if (wlmaker_scroll_has(zones_ptr->scroll_ptr, c, NULL, &visible) &&
            !visible) continue;
        struct wlr_box b = wlmtk_window_get_bounding_box(c);
        ws[n] = c;
        r[n++] = (wz_rect){ b.x, b.y, b.width, b.height };
    }
    struct wlr_box ab = wlmtk_window_get_bounding_box(active_ptr);
    wz_rect from = { ab.x, ab.y, ab.width, ab.height };
    int pick = wz_focus_pick(r, n, from, dir);
    if (0 > pick && WZ_FOCUS_WRAP == zones_ptr->cfg.focus_edge && NULL != o) {
        // Starts over from the other side of the output.
        struct wlr_box g = _output_box(zones_ptr, o);
        if (WZ_RIGHT == dir) from.x = g.x - from.w;
        else if (WZ_LEFT == dir) from.x = g.x + g.width;
        else if (WZ_DOWN == dir) from.y = g.y - from.h;
        else from.y = g.y + g.height;
        pick = wz_focus_pick(r, n, from, dir);
    }
    if (0 > pick) return;
    wlmtk_workspace_raise_window(ws_ptr, ws[pick]);
    wlmtk_workspace_activate_window(ws_ptr, ws[pick]);
}

/** Sets the layout of the output (its own section, or the general one). */
static void _set_layout(wlmaker_zones_t *zones_ptr,
                        struct wlr_output *output_ptr,
                        const char *id_ptr)
{
    if (NULL == wz_config_layout(&zones_ptr->cfg, id_ptr)) return;
    char sec[96];
    _layout_section(zones_ptr, output_ptr, sec, sizeof(sec));
    char *before_ptr = _cfg_get(zones_ptr, sec, "Layout");
    if (NULL == before_ptr || 0 != strcmp(before_ptr, id_ptr)) {
        wz_hist_entry *e = _hist_begin(zones_ptr);
        wz_hist_add_cfg(e, sec, "Layout", before_ptr);
        wz_history_commit(&zones_ptr->history);
    }
    free(before_ptr);
    _save(zones_ptr, sec, "Layout", id_ptr);
    wlmaker_zones_reload(zones_ptr);
}

/** Cycles the layout of the output under the pointer. */
static void _cycle_layout(wlmaker_zones_t *zones_ptr, int step)
{
    if (0 >= zones_ptr->cfg.nlayouts) return;
    struct wlr_output *o = wlmaker_server_get_output_at_cursor(zones_ptr->server_ptr);
    if (zones_ptr->picker) {
        o = wlmtk_window_get_wlr_output(zones_ptr->picker_window_ptr);
    }
    const wz_layout_def *cur = _layout_of(zones_ptr, o);
    int idx = 0;
    for (int i = 0; i < zones_ptr->cfg.nlayouts; ++i) {
        if (&zones_ptr->cfg.layouts[i] == cur) idx = i;
    }
    idx = (idx + step + zones_ptr->cfg.nlayouts) % zones_ptr->cfg.nlayouts;
    char id[256];
    snprintf(id, sizeof(id), "%s", zones_ptr->cfg.layouts[idx].id);
    _set_layout(zones_ptr, o, id);
}

/** Arranges now: Each zone gets the floating window covering it most. */
static void _arrange(wlmaker_zones_t *zones_ptr)
{
    wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_current_workspace(
        zones_ptr->server_ptr->desktop_ptr);
    if (NULL == ws_ptr) return;
    wlmtk_window_t *cand[WINDOWS_MAX];
    struct wlr_output *outs[WINDOWS_MAX];
    int nc = 0;
    bs_dllist_t *list_ptr = wlmtk_workspace_get_windows_dllist(ws_ptr);
    for (bs_dllist_node_t *d = list_ptr->head_ptr;
         NULL != d && nc < WINDOWS_MAX; d = d->next_ptr) {
        wlmtk_window_t *c = wlmtk_window_from_dlnode(d);
        zones_window_t *w = _win(zones_ptr, c, false);
        if ((NULL != w && w->tiled) || wlmtk_window_is_minimized(c) ||
            !_snappable(zones_ptr, c)) continue;
        outs[nc] = wlmtk_window_get_wlr_output(c);
        cand[nc++] = c;
    }
    if (0 == nc) return;
    _hist_push(zones_ptr, cand, nc);
    struct wlr_output_layout_output *lo;
    wl_list_for_each(lo, &zones_ptr->server_ptr->wlr_output_layout_ptr->outputs, link) {
        wz_rect z[ZONES_MAX];
        int k = _zones_for(zones_ptr, lo->output, z, NULL);
        for (int zi = 0; zi < k; ++zi) {
            int best = -1;
            long ba = -1;
            for (int i = 0; i < nc; ++i) {
                if (NULL == cand[i] || outs[i] != lo->output) continue;
                struct wlr_box b = wlmtk_window_get_bounding_box(cand[i]);
                long a = wz_rect_overlap_area(
                    (wz_rect){ b.x, b.y, b.width, b.height }, z[zi]);
                if (a > ba) {
                    ba = a;
                    best = i;
                }
            }
            if (0 > best) break;
            _snap(zones_ptr, cand[best], z[zi], zi);
            cand[best] = NULL;
        }
    }
}

/** Puts the window back to its box from before (or out of the tiling). */
static void _restore(wlmaker_zones_t *zones_ptr, zones_window_t *w)
{
    if (NULL == w) return;
    if (w->tiled) {
        w->user_float = true;
        _wlmaker_zones_tile_run(zones_ptr);
    } else if (w->has_restore) {
        wlmtk_window_request_bounding_box(w->window_ptr, &w->restore);
        w->has_restore = false;
        w->zone = -1;
        _sync_tiled(w);
    }
}

/** Hides a preview. */
static int _wlmaker_zones_preview_done(void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = data_ptr;
    if (NULL == zones_ptr->drag_window_ptr && !zones_ptr->picker) {
        _wlmaker_zones_overlay_hide(zones_ptr);
    }
    return 0;
}

/** @return WZ_LEFT... from a word, -1 if unknown. */
static int _dir(const char *s)
{
    if (NULL == s) return -1;
    if (0 == strcmp(s, "left")) return WZ_LEFT;
    if (0 == strcmp(s, "right")) return WZ_RIGHT;
    if (0 == strcmp(s, "up")) return WZ_UP;
    if (0 == strcmp(s, "down")) return WZ_DOWN;
    return -1;
}

/** Copies a string for the tab-separated output, without tabs or newlines. */
static const char *_field(const char *s, char *buf, size_t len)
{
    snprintf(buf, len, "%s", NULL != s ? s : "");
    for (char *p = buf; *p; ++p) {
        if ('\t' == *p || '\n' == *p || '\r' == *p) *p = ' ';
    }
    return buf;
}

/* == Workspaces and monitors ============================================== */

/** Shows the workspace, with the focus on the window, or on its last one. */
static void _go_to(wlmaker_zones_t *zones_ptr, wlmtk_workspace_t *ws_ptr,
                   wlmtk_window_t *window_ptr)
{
    wlmtk_desktop_switch_to_workspace(zones_ptr->server_ptr->desktop_ptr, ws_ptr);
    if (NULL == window_ptr) return;
    wlmtk_workspace_activate_window(ws_ptr, window_ptr);
    wlmtk_workspace_raise_window(ws_ptr, window_ptr);
}

/** @return The output with the focus. */
static struct wlr_output *_focused_output(wlmaker_zones_t *zones_ptr)
{
    struct wlr_output *o = wlmtk_workspace_get_wlr_output(
        wlmtk_desktop_get_current_workspace(zones_ptr->server_ptr->desktop_ptr));
    wlmtk_window_t *window_ptr = _active(zones_ptr);
    if (NULL == o && NULL != window_ptr) o = wlmtk_window_get_wlr_output(window_ptr);
    return NULL != o ? o : wlmaker_server_get_output_at_cursor(zones_ptr->server_ptr);
}

/**
 * Sends the active window, or its column, to a workspace on an output. The
 * focus goes along.
 */
static bool _send(wlmaker_zones_t *zones_ptr, wlmtk_workspace_t *ws_ptr,
                  struct wlr_output *o, bool column)
{
    wlmtk_window_t *window_ptr = _active(zones_ptr);
    if (NULL == window_ptr || NULL == ws_ptr || NULL == o) return false;
    struct wlr_output *from = wlmtk_window_get_wlr_output(window_ptr);
    if (from == o && wlmtk_window_get_workspace(window_ptr) == ws_ptr) return false;
    if (!wlmaker_scroll_send(zones_ptr->scroll_ptr, ws_ptr, o, column)) {
        wlmtk_workspace_transfer_window(window_ptr, ws_ptr);
        if (NULL != from && from != o) {
            struct wlr_box a = _output_box(zones_ptr, from), b = _output_box(zones_ptr, o);
            wlmtk_workspace_shift_window(window_ptr, &a, &b);
        }
    }
    _go_to(zones_ptr, ws_ptr, window_ptr);
    _wlmaker_zones_tile_mark(zones_ptr);
    return true;
}

/** Gives the focus to the output beside the one that has it. */
static bool _focus_output(wlmaker_zones_t *zones_ptr, int dir)
{
    wlmtk_desktop_t *desktop_ptr = zones_ptr->server_ptr->desktop_ptr;
    struct wlr_output *o = _focused_output(zones_ptr);
    if (NULL != o) o = _output_beside(zones_ptr, o, dir, NULL, NULL);
    wlmtk_workspace_t *ws_ptr = NULL != o ?
        wlmtk_desktop_get_shown_workspace(desktop_ptr, o) : NULL;
    if (NULL == ws_ptr) return false;
    wlmtk_window_t *window_ptr = NULL;
    wlmaker_scroll_strip_t strip;
    if (ws_ptr == wlmtk_desktop_get_current_workspace(desktop_ptr)) {
        // It spans the outputs: Whichever window is on top over there.
        if (wlmaker_scroll_get_strip(zones_ptr->scroll_ptr, ws_ptr, o, &strip)) {
            window_ptr = wlmaker_scroll_window(wz_scroll_active_id(strip.scroll_ptr));
        }
        for (bs_dllist_node_t *d = wlmtk_workspace_get_windows_dllist(ws_ptr)->head_ptr;
             NULL == window_ptr && NULL != d; d = d->next_ptr) {
            wlmtk_window_t *c = wlmtk_window_from_dlnode(d);
            if (!wlmtk_window_is_minimized(c) &&
                wlmtk_window_get_wlr_output(c) == o) window_ptr = c;
        }
        if (NULL == window_ptr) return false;
    }
    _go_to(zones_ptr, ws_ptr, window_ptr);
    return true;
}

/**
 * Focuses in the direction. At the end of the strip it goes on as the
 * configuration has it (FocusEdge).
 */
static void _focus_step(wlmaker_zones_t *zones_ptr, const char *arg_ptr)
{
    int dir = _dir(arg_ptr);
    switch (wlmaker_scroll_command(zones_ptr->scroll_ptr, "focus", arg_ptr)) {
    case WLMAKER_SCROLL_OK:
        return;
    case WLMAKER_SCROLL_UNCHANGED:
        if (WZ_FOCUS_CROSS == zones_ptr->cfg.focus_edge) {
            _focus_output(zones_ptr, dir);
        } else if (WZ_FOCUS_WRAP == zones_ptr->cfg.focus_edge &&
                   (WZ_LEFT == dir || WZ_RIGHT == dir)) {
            wlmaker_scroll_command(zones_ptr->scroll_ptr, "focus",
                                   WZ_LEFT == dir ? "last" : "first");
        }
        return;
    default:
        // No window has the focus, or it is not in a strip.
        if (NULL == _active(zones_ptr)) {
            _focus_output(zones_ptr, dir);
        } else {
            _focus(zones_ptr, dir);
        }
    }
}

/** Looks for a workspace by its name. */
typedef struct {
    /** The name. */
    const char                *name_ptr;
    /** The first workspace of that name. */
    wlmtk_workspace_t         *found_ptr;
} _named_workspace_t;

/** Iterator for @ref _workspace_target. */
static void _match_name(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    _named_workspace_t *n = ud_ptr;
    const char *name_ptr;
    int number;
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
    wlmtk_workspace_get_details(ws_ptr, &name_ptr, &number);
    if (NULL == n->found_ptr && 0 == strcmp(name_ptr, n->name_ptr)) n->found_ptr = ws_ptr;
}

/**
 * @return The workspace for a word: next, previous, first, last, its number,
 * its name, or "new" or "new-above" (one more, below or above the current).
 * NULL if there is none.
 */
static wlmtk_workspace_t *_workspace_target(wlmaker_zones_t *zones_ptr, const char *word_ptr)
{
    wlmtk_desktop_t *desktop_ptr = zones_ptr->server_ptr->desktop_ptr;
    wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_current_workspace(desktop_ptr);
    if (NULL == word_ptr || '\0' == *word_ptr) return NULL;
    bool above = 0 == strcmp(word_ptr, "new-above");
    if (above || 0 == strcmp(word_ptr, "new")) {
        return wlmaker_dynamic_workspaces_insert(zones_ptr->dynamic_ptr, !above);
    }
    bool next = 0 == strcmp(word_ptr, "next");
    if (next || 0 == strcmp(word_ptr, "previous")) {
        return wlmtk_desktop_neighbor_workspace(ws_ptr, next);
    }
    if (0 == strcmp(word_ptr, "first")) return wlmtk_desktop_get_workspace_at(desktop_ptr, 0);
    bool last = 0 == strcmp(word_ptr, "last");
    char *end_ptr;
    long number = strtol(word_ptr, &end_ptr, 10);
    if (last || (end_ptr != word_ptr && '\0' == *end_ptr)) {
        if (!last && 0 >= number) return NULL;
        ws_ptr = last ? NULL : wlmtk_desktop_get_workspace_at(desktop_ptr, (size_t)number - 1);
        if (NULL != ws_ptr ||
            (!last && !wlmaker_dynamic_workspaces_active(zones_ptr->dynamic_ptr))) {
            return ws_ptr;
        }
        // Beyond the last one, the empty one at the end.
        ws_ptr = wlmtk_desktop_get_workspace_at(desktop_ptr, 0);
        for (wlmtk_workspace_t *n = ws_ptr; NULL != n;
             n = wlmtk_desktop_neighbor_workspace(n, true)) ws_ptr = n;
        return ws_ptr;
    }
    _named_workspace_t named = { .name_ptr = word_ptr };
    wlmtk_desktop_for_each_workspace(desktop_ptr, _match_name, &named);
    return named.found_ptr;
}

/** Lists the workspaces, one per line. */
static void _workspace_list(wlmaker_zones_t *zones_ptr, char *out_ptr, size_t out_len)
{
    wlmtk_desktop_t *desktop_ptr = zones_ptr->server_ptr->desktop_ptr;
    struct wlr_output_layout_output *lo;
    wl_list_for_each(lo, &zones_ptr->server_ptr->wlr_output_layout_ptr->outputs, link) {
        // The first of those on the output: From the shown one, backwards.
        wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_shown_workspace(desktop_ptr, lo->output);
        for (wlmtk_workspace_t *p = ws_ptr; NULL != p;
             p = wlmtk_desktop_neighbor_workspace(p, false)) ws_ptr = p;
        for (; NULL != ws_ptr; ws_ptr = wlmtk_desktop_neighbor_workspace(ws_ptr, true)) {
            const char *name_ptr;
            int number;
            char name[128];
            wlmtk_workspace_get_details(ws_ptr, &name_ptr, &number);
            _out(out_ptr, out_len, "%s\tnumber=%d\tshown=%d\tcurrent=%d\tnamed=%d\twindows=%zu\t%s\n",
                 NULL != wlmtk_workspace_get_wlr_output(ws_ptr) ? lo->output->name : "*",
                 number, wlmtk_workspace_shown(ws_ptr),
                 ws_ptr == wlmtk_desktop_get_current_workspace(desktop_ptr),
                 wlmaker_dynamic_workspaces_is_named(zones_ptr->dynamic_ptr, ws_ptr),
                 bs_dllist_size(wlmtk_workspace_get_windows_dllist(ws_ptr)),
                 _field(name_ptr, name, sizeof(name)));
        }
        ws_ptr = wlmtk_desktop_get_shown_workspace(desktop_ptr, lo->output);
        if (NULL == ws_ptr || NULL == wlmtk_workspace_get_wlr_output(ws_ptr)) return;
    }
}

/**
 * Commands on workspaces: list; next|previous|first|last|N|NAME;
 * move-window|move-column TARGET|new|new-above; add above|below; move up|down;
 * to-monitor DIRECTION; name [NAME].
 *
 * @return false if there is no such command, or it cannot be done.
 */
static bool _workspace_command(wlmaker_zones_t *zones_ptr, char *op_ptr,
                               char *out_ptr, size_t out_len)
{
    if (NULL == op_ptr) return false;
    char *arg_ptr = strchr(op_ptr, ' ');
    if (NULL != arg_ptr) *arg_ptr++ = '\0';
    if (0 == strcmp(op_ptr, "list")) {
        _workspace_list(zones_ptr, out_ptr, out_len);
        return true;
    }
    bool column = 0 == strcmp(op_ptr, "move-column");
    if (column || 0 == strcmp(op_ptr, "move-window")) {
        if (NULL == _active(zones_ptr)) return false;
        wlmtk_workspace_t *ws_ptr = _workspace_target(zones_ptr, arg_ptr);
        struct wlr_output *o = NULL != ws_ptr ? wlmtk_workspace_get_wlr_output(ws_ptr) : NULL;
        return _send(zones_ptr, ws_ptr, NULL != o ? o : _focused_output(zones_ptr), column);
    }
    if (0 == strcmp(op_ptr, "add")) {
        int dir = NULL == arg_ptr || 0 == strcmp(arg_ptr, "below") ? WZ_DOWN :
            0 == strcmp(arg_ptr, "above") ? WZ_UP : -1;
        wlmtk_workspace_t *ws_ptr = 0 > dir ? NULL : wlmaker_dynamic_workspaces_insert(
            zones_ptr->dynamic_ptr, WZ_DOWN == dir);
        if (NULL != ws_ptr) _go_to(zones_ptr, ws_ptr, NULL);
        return NULL != ws_ptr;
    }
    if (0 == strcmp(op_ptr, "move")) {
        int dir = _dir(arg_ptr);
        return (WZ_UP == dir || WZ_DOWN == dir) &&
            wlmaker_dynamic_workspaces_reorder(zones_ptr->dynamic_ptr, WZ_DOWN == dir);
    }
    if (0 == strcmp(op_ptr, "to-monitor")) {
        struct wlr_output *o = _focused_output(zones_ptr);
        if (0 > _dir(arg_ptr) || NULL == o) return false;
        return wlmaker_dynamic_workspaces_to_output(
            zones_ptr->dynamic_ptr,
            _output_beside(zones_ptr, o, _dir(arg_ptr), NULL, NULL));
    }
    if (0 == strcmp(op_ptr, "name")) {
        return wlmaker_dynamic_workspaces_set_name(zones_ptr->dynamic_ptr, arg_ptr);
    }
    if (0 == strcmp(op_ptr, "focus")) {
        op_ptr = arg_ptr;
    } else if (NULL != arg_ptr) {
        arg_ptr[-1] = ' ';  // A name with spaces.
    }
    if (NULL != op_ptr && (0 == strcmp(op_ptr, "new") ||
                           0 == strcmp(op_ptr, "new-above"))) return false;
    wlmtk_workspace_t *ws_ptr = _workspace_target(zones_ptr, op_ptr);
    if (NULL != ws_ptr) _go_to(zones_ptr, ws_ptr, NULL);
    return NULL != ws_ptr;
}

/** Commands on monitors: focus|move-window|move-column DIRECTION. */
static bool _monitor_command(wlmaker_zones_t *zones_ptr, const char *arg_ptr)
{
    char op[32] = "", word[32] = "";
    if (NULL != arg_ptr) sscanf(arg_ptr, "%31s %31s", op, word);
    int dir = _dir(word);
    if (0 > dir) return false;
    if (0 == strcmp(op, "focus")) return _focus_output(zones_ptr, dir);
    bool column = 0 == strcmp(op, "move-column");
    if (!column && 0 != strcmp(op, "move-window")) return false;
    struct wlr_output *o = _focused_output(zones_ptr);
    if (NULL != o) o = _output_beside(zones_ptr, o, dir, NULL, NULL);
    return NULL != o && _send(
        zones_ptr,
        wlmtk_desktop_get_shown_workspace(zones_ptr->server_ptr->desktop_ptr, o),
        o, column);
}

/* == Status as JSON ======================================================= */

/** Reply being written. */
typedef struct {
    /** The zones. */
    wlmaker_zones_t           *zones_ptr;
    /** Output reported. */
    struct wlr_output         *wlr_output_ptr;
    /** Buffer. */
    char                      *out_ptr;
    /** Its size. */
    size_t                    out_len;
    /** Whether an element of the list was written. */
    bool                      more;
} _json_t;

/**
 * @return The length of the UTF-8 character at `s`, or 0 if it is not one
 * (overlong, a surrogate, past U+10FFFF, cut short) or the end.
 */
static size_t _utf8_char(const char *s)
{
    const unsigned char *u = (const unsigned char*)s;
    size_t n;
    uint32_t cp;
    if (0 == u[0]) return 0;
    if (0x80 > u[0]) return 1;
    if (0xc2 <= u[0] && 0xdf >= u[0]) {
        n = 2;
        cp = u[0] & 0x1f;
    } else if (0xe0 <= u[0] && 0xef >= u[0]) {
        n = 3;
        cp = u[0] & 0x0f;
    } else if (0xf0 <= u[0] && 0xf4 >= u[0]) {
        n = 4;
        cp = u[0] & 0x07;
    } else {
        return 0;
    }
    for (size_t i = 1; i < n; ++i) {
        if (0x80 != (u[i] & 0xc0)) return 0;
        cp = cp << 6 | (u[i] & 0x3f);
    }
    if ((3 == n && (0x800 > cp || (0xd800 <= cp && 0xdfff >= cp))) ||
        (4 == n && (0x10000 > cp || 0x10ffff < cp))) return 0;
    return n;
}

/**
 * Appends a string, quoted. A byte that is not UTF-8 (a Latin-1 title of an
 * X11 window) becomes U+FFFD, so the reply stays JSON.
 */
static void _json_str(_json_t *j, const char *str_ptr)
{
    _out(j->out_ptr, j->out_len, "\"");
    const char *c = NULL != str_ptr ? str_ptr : "";
    while ('\0' != *c) {
        size_t run = 0, n;
        while ('"' != c[run] && '\\' != c[run] &&
               0x20 <= (unsigned char)c[run] &&
               0 != (n = _utf8_char(c + run))) {
            run += n;
        }
        if (0 < run) {
            _out(j->out_ptr, j->out_len, "%.*s", (int)run, c);
            c += run;
        } else if ('"' == *c || '\\' == *c) {
            _out(j->out_ptr, j->out_len, "\\%c", *c++);
        } else if (0x20 > (unsigned char)*c) {
            _out(j->out_ptr, j->out_len, "\\u%04x", (unsigned char)*c++);
        } else {
            _out(j->out_ptr, j->out_len, "\\ufffd");
            ++c;
        }
    }
    _out(j->out_ptr, j->out_len, "\"");
}

/** Appends a window. */
static void _json_window(_json_t *j, wlmtk_window_t *window_ptr)
{
    struct wlr_box b = wlmtk_window_get_bounding_box(window_ptr);
    bool visible = !wlmtk_window_is_minimized(window_ptr);
    bool column = wlmaker_scroll_has(
        j->zones_ptr->scroll_ptr, window_ptr, &b, &visible);
    _out(j->out_ptr, j->out_len, "{\"title\":");
    _json_str(j, wlmtk_window_get_title(window_ptr));
    _out(j->out_ptr, j->out_len, ",\"app_id\":");
    _json_str(j, wlmtk_window_get_app_id(window_ptr));
    _out(j->out_ptr, j->out_len,
         ",\"box\":[%d,%d,%d,%d],\"column\":%s,\"visible\":%s,"
         "\"focused\":%s,\"minimized\":%s,\"fullscreen\":%s}",
         b.x, b.y, b.width, b.height,
         column ? "true" : "false",
         visible ? "true" : "false",
         wlmtk_window_is_activated(window_ptr) ? "true" : "false",
         wlmtk_window_is_minimized(window_ptr) ? "true" : "false",
         wlmtk_window_is_fullscreen(window_ptr) ? "true" : "false");
}

/** Appends a workspace, with what of it is on the output. */
static void _json_workspace(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    _json_t *j = ud_ptr;
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
    struct wlr_output *bound_ptr = wlmtk_workspace_get_wlr_output(ws_ptr);
    if (NULL != bound_ptr && bound_ptr != j->wlr_output_ptr) return;
    const char *name_ptr;
    int number;
    wlmtk_workspace_get_details(ws_ptr, &name_ptr, &number);
    _out(j->out_ptr, j->out_len, "%s{\"number\":%d,\"name\":",
         j->more ? "," : "", number);
    j->more = true;
    _json_str(j, name_ptr);
    _out(j->out_ptr, j->out_len, ",\"named\":%s,\"shown\":%s,\"current\":%s",
         wlmaker_dynamic_workspaces_is_named(j->zones_ptr->dynamic_ptr, ws_ptr) ?
         "true" : "false",
         wlmtk_workspace_shown(ws_ptr) ? "true" : "false",
         wlmtk_desktop_get_current_workspace(
             j->zones_ptr->server_ptr->desktop_ptr) == ws_ptr ?
         "true" : "false");

    wlmaker_scroll_strip_t strip;
    if (wlmaker_scroll_get_strip(
            j->zones_ptr->scroll_ptr, ws_ptr, j->wlr_output_ptr, &strip)) {
        const wz_scroll *s = strip.scroll_ptr;
        _out(j->out_ptr, j->out_len,
             ",\"view\":%.0f,\"active\":%d,\"columns\":[",
             strip.view, s->active + 1);
        for (int c = 0; c < s->ncol; ++c) {
            _out(j->out_ptr, j->out_len,
                 "%s{\"width\":%d,\"full\":%s,\"tabbed\":%s,\"active\":%d,"
                 "\"windows\":[",
                 0 < c ? "," : "", s->col[c].width,
                 0 < s->col[c].restore ? "true" : "false",
                 s->col[c].tabbed ? "true" : "false", s->col[c].active + 1);
            for (int r = 0; r < s->col[c].n; ++r) {
                if (0 < r) _out(j->out_ptr, j->out_len, ",");
                _json_window(j, wlmaker_scroll_window(s->col[c].id[r]));
            }
            _out(j->out_ptr, j->out_len, "]}");
        }
        _out(j->out_ptr, j->out_len, "]");
    }
    _out(j->out_ptr, j->out_len, ",\"windows\":[");
    bool more = false;
    for (bs_dllist_node_t *d =
             wlmtk_workspace_get_windows_dllist(ws_ptr)->head_ptr;
         NULL != d;
         d = d->next_ptr) {
        wlmtk_window_t *window_ptr = wlmtk_window_from_dlnode(d);
        if (wlmaker_scroll_has(
                j->zones_ptr->scroll_ptr, window_ptr, NULL, NULL) ||
            wlmtk_window_get_wlr_output(window_ptr) != j->wlr_output_ptr) {
            continue;
        }
        if (more) _out(j->out_ptr, j->out_len, ",");
        more = true;
        _json_window(j, window_ptr);
    }
    _out(j->out_ptr, j->out_len, "]}");
}

/** Writes the state: Outputs, their workspaces, columns and windows. */
static void _status_json(wlmaker_zones_t *zones_ptr, char *out_ptr, size_t len)
{
    _json_t j = { .zones_ptr = zones_ptr, .out_ptr = out_ptr, .out_len = len };
    _out(out_ptr, len, "{\"mode\":\"%s\",\"overview\":%s,\"config_error\":",
         wz_mode_name(wz_config_mode(&zones_ptr->cfg)),
         wlmaker_overview_is_open(zones_ptr->overview_ptr) ? "true" : "false");
    if (NULL == zones_ptr->cfg_problem_ptr) {
        _out(out_ptr, len, "null");
    } else {
        _json_str(&j, zones_ptr->cfg_problem_ptr);
    }
    _out(out_ptr, len, ",\"outputs\":[");
    bool more = false;
    struct wlr_output_layout_output *lo;
    wl_list_for_each(lo, &zones_ptr->server_ptr->wlr_output_layout_ptr->outputs, link) {
        struct wlr_box b = _output_box(zones_ptr, lo->output);
        struct wlr_box u = wlmtk_desktop_get_usable_area(
            zones_ptr->server_ptr->desktop_ptr, lo->output);
        if (more) _out(out_ptr, len, ",");
        more = true;
        _out(out_ptr, len, "{\"name\":");
        _json_str(&j, lo->output->name);
        _out(out_ptr, len,
             ",\"scale\":%.3g,\"box\":[%d,%d,%d,%d],\"area\":[%d,%d,%d,%d],"
             "\"workspaces\":[",
             lo->output->scale, b.x, b.y, b.width, b.height,
             u.x, u.y, u.width, u.height);
        j.wlr_output_ptr = lo->output;
        j.more = false;
        wlmtk_desktop_for_each_workspace(
            zones_ptr->server_ptr->desktop_ptr, _json_workspace, &j);
        _out(out_ptr, len, "]}");
    }
    _out(out_ptr, len, "]}\n");
}

/* ------------------------------------------------------------------------- */
void wlmaker_zones_command(wlmaker_zones_t *zones_ptr,
                           const char *cmd_ptr,
                           char *out_ptr,
                           size_t out_len)
{
    if (NULL != out_ptr && 0 < out_len) out_ptr[0] = '\0';
    if (NULL == zones_ptr || NULL == cmd_ptr) return;
    char buf[WZ_IPC_MAX];
    snprintf(buf, sizeof(buf), "%s", cmd_ptr);
    char *nl = strpbrk(buf, "\r\n");
    if (NULL != nl) *nl = '\0';
    char *arg_ptr = strchr(buf, ' ');
    if (NULL != arg_ptr) *arg_ptr++ = '\0';

    if (0 == strcmp(buf, "ping")) {
        _out(out_ptr, out_len, "pong\n");
    } else if (0 == strcmp(buf, "status") && NULL != arg_ptr &&
               0 == strcmp(arg_ptr, "--json")) {
        _status_json(zones_ptr, out_ptr, out_len);
    } else if (0 == strcmp(buf, "status")) {
        _out(out_ptr, out_len, "backend=wlmaker\nversion=%s\nzones=%s\n"
             "autotile=%s\nscroll=%s\nmode=%s\nlayout=%s\nalgorithm=%s\ndesktop=%d\n",
             wz_version(), zones_ptr->cfg.zones ? "on" : "off",
             zones_ptr->cfg.autotile ? "on" : "off",
             zones_ptr->cfg.scroll ? "on" : "off",
             wz_mode_name(wz_config_mode(&zones_ptr->cfg)), zones_ptr->cfg.layout,
             wz_algo_name(zones_ptr->cfg.tile.algo), _workspace_number(zones_ptr));
        struct wlr_output_layout_output *lo;
        wl_list_for_each(lo, &zones_ptr->server_ptr->wlr_output_layout_ptr->outputs, link) {
            struct wlr_box b = _output_box(zones_ptr, lo->output);
            struct wlr_box u = wlmtk_desktop_get_usable_area(
                zones_ptr->server_ptr->desktop_ptr, lo->output);
            const wz_layout_def *l = _layout_of(zones_ptr, lo->output);
            _out(out_ptr, out_len,
                 "monitor=%s %dx%d+%d+%d work=%dx%d+%d+%d layout=%s autotile=%s"
                 " scale=%.2f\n",
                 lo->output->name, b.width, b.height, b.x, b.y, u.width, u.height,
                 u.x, u.y, NULL != l ? l->id : "?",
                 _autotile_on(zones_ptr, lo->output) ? "on" : "off",
                 lo->output->scale);
            wlmaker_scroll_strip_t strip;
            if (wlmaker_scroll_get_strip(
                    zones_ptr->scroll_ptr,
                    wlmtk_desktop_get_shown_workspace(
                        zones_ptr->server_ptr->desktop_ptr, lo->output),
                    lo->output, &strip)) {
                const wz_scroll *sc = strip.scroll_ptr;
                _out(out_ptr, out_len, "strip=%s columns=%d active=%d left=%d right=%d"
                     " view=%.0f\n",
                     lo->output->name, sc->ncol, sc->active + 1, strip.nleft,
                     strip.nright, strip.view);
                for (int c = 0; c < sc->ncol; ++c) {
                    _out(out_ptr, out_len, "%s%d", 0 == c ? "widths=" : ",",
                         sc->col[c].width);
                }
                _out(out_ptr, out_len, "\n");
            }
        }
        int tiled = 0, snapped = 0, windows = 0, scrolled = 0, parked = 0;
        for (int i = 0; i < WINDOWS_MAX; ++i) {
            if (NULL == zones_ptr->windows[i].window_ptr) continue;
            ++windows;
            tiled += zones_ptr->windows[i].tiled;
            scrolled += zones_ptr->windows[i].scrolled;
            bool visible;
            parked += wlmaker_scroll_has(
                zones_ptr->scroll_ptr, zones_ptr->windows[i].window_ptr,
                NULL, &visible) && !visible;
            snapped += !zones_ptr->windows[i].tiled && !zones_ptr->windows[i].scrolled &&
                0 <= zones_ptr->windows[i].zone;
        }
        _out(out_ptr, out_len, "windows=%d tiled=%d snapped=%d scrolled=%d parked=%d\n",
             windows, tiled, snapped, scrolled, parked);
        char title[256];
        wlmtk_window_t *active_ptr = _active(zones_ptr);
        _out(out_ptr, out_len, "active=%s\n", _field(
            NULL != active_ptr ? wlmtk_window_get_title(active_ptr) : "",
            title, sizeof(title)));
        if (NULL != zones_ptr->cfg_problem_ptr) {
            _out(out_ptr, out_len, "config-error=%s\n",
                 zones_ptr->cfg_problem_ptr);
        }
    } else if (0 == strcmp(buf, "mode")) {
        if (NULL != arg_ptr) {
            wz_config tmp = zones_ptr->cfg;
            int m = wz_config_set_mode(&tmp, NULL, arg_ptr);
            if (0 > m) {
                _out(out_ptr, out_len, "error=modo desconhecido: %s\n", arg_ptr);
                return;
            }
            bool was = zones_ptr->cfg.autotile;
            if (m != (int)wz_config_mode(&zones_ptr->cfg)) {
                _hist_push_all(zones_ptr, "General", "Zones", "General", "Autotile",
                               "General", "Scroll", "General", "LastMode");
            }
            wz_config_set_mode(&zones_ptr->cfg, zones_ptr->cfg_path_ptr, arg_ptr);
            if (was && !zones_ptr->cfg.autotile) _wlmaker_zones_untile_all(zones_ptr);
            if (!zones_ptr->cfg.zones) _wlmaker_zones_overlay_hide(zones_ptr);
            _wlmaker_zones_tile_mark(zones_ptr);
        }
        _out(out_ptr, out_len, "mode=%s\n",
             wz_mode_name(wz_config_mode(&zones_ptr->cfg)));
    } else if (0 == strcmp(buf, "zones")) {
        bool v = _onoff(arg_ptr, zones_ptr->cfg.zones);
        if (v != (bool)zones_ptr->cfg.zones) {
            wz_hist_entry *e = _hist_begin(zones_ptr);
            _hist_add_cfg(zones_ptr, e, "General", "Zones");
            wz_history_commit(&zones_ptr->history);
        }
        zones_ptr->cfg.zones = v;
        _save(zones_ptr, "General", "Zones", v ? "true" : "false");
        _out(out_ptr, out_len, "zones=%s\n", v ? "on" : "off");
    } else if (0 == strcmp(buf, "autotile")) {
        bool v = _onoff(arg_ptr, zones_ptr->cfg.autotile);
        _hist_push_all(zones_ptr, "General", "Autotile", NULL, NULL, NULL, NULL, NULL, NULL);
        zones_ptr->cfg.autotile = v;
        _save(zones_ptr, "General", "Autotile", v ? "true" : "false");
        if (!v) _wlmaker_zones_untile_all(zones_ptr);
        _wlmaker_zones_tile_mark(zones_ptr);
        _out(out_ptr, out_len, "autotile=%s\n", v ? "on" : "off");
    } else if (0 == strcmp(buf, "algorithm") && NULL != arg_ptr &&
               (0 <= wz_algo_from_name(arg_ptr) || 0 == strcmp(arg_ptr, "next") ||
                0 == strcmp(arg_ptr, "prev"))) {
        // next/prev: the following or the previous algorithm (dock-app
        // arrows, the wheel in Tiling mode).
        const char *name_ptr = arg_ptr;
        if (0 == strcmp(arg_ptr, "next") || 0 == strcmp(arg_ptr, "prev")) {
            int step = 'n' == arg_ptr[0] ? 1 : WZ_TILE_N - 1;
            name_ptr = wz_algo_name(
                (wz_algo)(((int)zones_ptr->cfg.tile.algo + step) % WZ_TILE_N));
        }
        wz_hist_entry *e = _hist_begin(zones_ptr);
        _hist_add_cfg(zones_ptr, e, "Tiling", "Algorithm");
        wz_history_commit(&zones_ptr->history);
        zones_ptr->cfg.tile.algo = wz_algo_from_name(name_ptr);
        _save(zones_ptr, "Tiling", "Algorithm", name_ptr);
        _wlmaker_zones_tile_mark(zones_ptr);
    } else if (0 == strcmp(buf, "layout") && NULL != arg_ptr) {
        if (0 == strcmp(arg_ptr, "next")) {
            _cycle_layout(zones_ptr, 1);
        } else if (0 == strcmp(arg_ptr, "prev")) {
            _cycle_layout(zones_ptr, -1);
        } else if (NULL != wz_config_layout(&zones_ptr->cfg, arg_ptr)) {
            _set_layout(zones_ptr,
                        wlmaker_server_get_output_at_cursor(zones_ptr->server_ptr),
                        arg_ptr);
        } else {
            _out(out_ptr, out_len, "error=layout desconhecido\n");
        }
    } else if (0 == strcmp(buf, "windows")) {
        // Same columns as on X11: class, instance, title; with "-l" the
        // output, zone, tiling, box, class and title.
        bool long_form = NULL != arg_ptr &&
            (0 == strcmp(arg_ptr, "-l") || 0 == strcmp(arg_ptr, "long"));
        // "-d": why each window is (or is not) tiled.
        bool why_form = NULL != arg_ptr &&
            (0 == strcmp(arg_ptr, "-d") || 0 == strcmp(arg_ptr, "why"));
        wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_current_workspace(
            zones_ptr->server_ptr->desktop_ptr);
        bs_dllist_t *list_ptr = wlmtk_workspace_get_windows_dllist(ws_ptr);
        for (bs_dllist_node_t *d = list_ptr->head_ptr; NULL != d; d = d->next_ptr) {
            wlmtk_window_t *window_ptr = wlmtk_window_from_dlnode(d);
            struct wlr_box b = wlmtk_window_get_bounding_box(window_ptr);
            wlmaker_scroll_has(zones_ptr->scroll_ptr, window_ptr, &b, NULL);
            zones_window_t *w = _win(zones_ptr, window_ptr, false);
            char cls[128], ins[128], title[256];
            _field(wlmtk_window_get_app_id(window_ptr), cls, sizeof(cls));
            _field(wlmtk_window_get_instance(window_ptr), ins, sizeof(ins));
            _field(wlmtk_window_get_title(window_ptr), title, sizeof(title));
            if (why_form) {
                char why[160];
                if (NULL != w && w->tiled) {
                    snprintf(why, sizeof(why), "mosaico");
                } else if (NULL != w && w->scrolled) {
                    snprintf(why, sizeof(why), "coluna da Rolagem");
                } else if (NULL != w && w->rule_ignore) {
                    snprintf(why, sizeof(why), "regra: ignorar");
                } else if (wlmtk_window_is_dialog(window_ptr)) {
                    snprintf(why, sizeof(why), "diálogo");
                } else if (!(wlmtk_window_get_properties(window_ptr) &
                             WLMTK_WINDOW_PROPERTY_RESIZABLE)) {
                    snprintf(why, sizeof(why), "tamanho fixo");
                } else if (wlmtk_window_is_fullscreen(window_ptr)) {
                    snprintf(why, sizeof(why), "tela cheia");
                } else if (wlmtk_window_is_minimized(window_ptr)) {
                    snprintf(why, sizeof(why), "minimizada");
                } else if (NULL != w && w->user_float) {
                    snprintf(why, sizeof(why), "flutuante por escolha do usuário");
                } else if (NULL != w && w->rule_float) {
                    snprintf(why, sizeof(why), "regra: flutuante");
                } else if (NULL != w && w->fit_float) {
                    snprintf(why, sizeof(why), "não cabe: mínimo %dx%d, célula %dx%d",
                             w->fit_min_w, w->fit_min_h, w->fit_cell_w, w->fit_cell_h);
                } else {
                    snprintf(why, sizeof(why), "mosaico desligado ou aguardando");
                }
                int mw, mh;
                wlmtk_window_get_min_bounding_size(window_ptr, &mw, &mh);
                if ((0 < mw || 0 < mh) && (NULL == w || !w->fit_float)) {
                    size_t l = strlen(why);
                    snprintf(why + l, sizeof(why) - l, " (mínimo %dx%d)", mw, mh);
                }
                _out(out_ptr, out_len, "%s\ttiled=%d\t%s\t%s\n", cls,
                     NULL != w ? w->tiled : 0, why, title);
            } else if (long_form) {
                struct wlr_output *o = wlmtk_window_get_wlr_output(window_ptr);
                _out(out_ptr, out_len, "%s\tzone=%d\ttiled=%d\t%dx%d%+d%+d\t%s\t%s\n",
                     NULL != o ? o->name : "?",
                     NULL != w ? w->zone : -1, NULL != w ? w->tiled : 0,
                     b.width, b.height, b.x, b.y, cls, title);
            } else {
                _out(out_ptr, out_len, "%s\t%s\t%s\n", cls, ins, title);
            }
        }
    } else if (0 == strcmp(buf, "pointer")) {
        // The pointer's position and its output, when asked: For screenshot
        // tools (big-wm-kwin-screenshot: the "current screen" of Spectacle).
        struct wlr_cursor *c = wlmim_wlr_cursor(
            zones_ptr->server_ptr->input_manager_ptr);
        struct wlr_output *o = wlmaker_server_get_output_at_cursor(
            zones_ptr->server_ptr);
        if (NULL == o) {
            _out(out_ptr, out_len, "error=sem saída sob o ponteiro\n");
        } else {
            struct wlr_box b = _output_box(zones_ptr, o);
            _out(out_ptr, out_len, "%d %d %s %dx%d%+d%+d\n",
                 (int)c->x, (int)c->y, o->name, b.width, b.height, b.x, b.y);
        }
    } else if (0 == strcmp(buf, "active")) {
        // The activated window: Its box (decorations included) and title.
        // For screenshot tools (big-wm-kwin-screenshot: "active window").
        wlmtk_workspace_t *ws_ptr = wlmtk_desktop_get_current_workspace(
            zones_ptr->server_ptr->desktop_ptr);
        wlmtk_window_t *window_ptr = NULL != ws_ptr ?
            wlmtk_workspace_get_activated_window(ws_ptr) : NULL;
        if (NULL == window_ptr) {
            _out(out_ptr, out_len, "error=nenhuma janela ativa\n");
        } else {
            struct wlr_box b = wlmtk_window_get_bounding_box(window_ptr);
            char title[256];
            _field(wlmtk_window_get_title(window_ptr), title, sizeof(title));
            _out(out_ptr, out_len, "%dx%d%+d%+d\t%s\n",
                 b.width, b.height, b.x, b.y, title);
        }
    } else if (0 == strcmp(buf, "layouts")) {
        for (int i = 0; i < zones_ptr->cfg.nlayouts; ++i) {
            const wz_layout_def *l = &zones_ptr->cfg.layouts[i];
            _out(out_ptr, out_len, "%s\t%s\t%s\n", l->id,
                 NULL != l->label ? l->label : wz_builtin_label(l->id), l->tree);
        }
    } else if (0 == strcmp(buf, "snap") && NULL != arg_ptr) {
        wlmtk_window_t *window_ptr = _active(zones_ptr);
        if (NULL != window_ptr) {
            _snap_to(zones_ptr, window_ptr, wlmtk_window_get_wlr_output(window_ptr),
                     atoi(arg_ptr) - 1);
        }
    } else if (0 == strcmp(buf, "scroll") || 0 == strcmp(buf, "column")) {
        // Scrolling: scroll left|right|up|down|first|last|N|center|view-left|
        // view-right|by PX; column next|previous|move-left|move-right|
        // move left|right|first|last|N|merge|join|split|center|full|expand|
        // tabbed on|off|toggle|width N%|+|-|height N%|+|-|auto|equal.
        char op[32] = "", a2[32] = "";
        if (NULL != arg_ptr) sscanf(arg_ptr, "%31s %31s", op, a2);
        const char *o = op, *a = a2[0] ? a2 : NULL;
        if (0 == strcmp(buf, "scroll")) {
            if (0 <= _dir(op) || 0 < atoi(op) || 0 == strcmp(op, "first") || 0 == strcmp(op, "last")) {
                o = "focus";
                a = op;
            } else if (0 == strncmp(op, "view-", 5)) {
                o = "view";
                a = op + 5;
            } else if (0 == strcmp(op, "by")) {
                o = "view";
            }
        } else if (0 == strcmp(op, "next") || 0 == strcmp(op, "previous")) {
            o = "focus";
            a = 'n' == op[0] ? "right" : "left";
        } else if (0 == strcmp(op, "move-left") || 0 == strcmp(op, "move-right")) {
            o = "move";
            a = op + 5;
        } else if (0 == strcmp(op, "merge")) {
            o = "consume";
            a = a2[0] ? a2 : "left";
        } else if (0 == strcmp(op, "join")) {
            a = a2[0] ? a2 : "left";
        } else if (0 == strcmp(op, "split")) {
            o = "expel";
        } else if (0 == strcmp(op, "move")) {
            o = "move-column";
        } else if (0 == strcmp(op, "full") || 0 == strcmp(op, "expand")) {
            o = "width";
            a = op;
        }
        if (!zones_ptr->cfg.scroll) {
            _out(out_ptr, out_len, "error=a Rolagem está desligada (wmake-zones mode scroll)\n");
        } else if (!_scroll_cmd(zones_ptr, o, a, out_ptr, out_len)) {
            _out(out_ptr, out_len, "error=a janela ativa não está na faixa ou comando "
                 "desconhecido: %s\n", NULL != arg_ptr ? arg_ptr : "");
        }
    } else if (0 == strcmp(buf, "move") && 0 <= _dir(arg_ptr)) {
        if (!_scroll_cmd(zones_ptr, "move", arg_ptr, NULL, 0)) _move(zones_ptr, _dir(arg_ptr));
    } else if (0 == strcmp(buf, "swap") && 0 <= _dir(arg_ptr)) {
        zones_window_t *w = _win(zones_ptr, _active(zones_ptr), false);
        if (_scroll_cmd(zones_ptr, "move", arg_ptr, NULL, 0)) {
            // Done by the scrolling.
        } else if (NULL != w && w->tiled) {
            _swap(zones_ptr, w, _dir(arg_ptr));
        } else {
            _move(zones_ptr, _dir(arg_ptr));
        }
    } else if (0 == strcmp(buf, "focus") && 0 <= _dir(arg_ptr)) {
        _focus_step(zones_ptr, arg_ptr);
    } else if (0 == strcmp(buf, "workspace")) {
        if (!_workspace_command(zones_ptr, arg_ptr, out_ptr, out_len)) {
            _out(out_ptr, out_len, "error=área de trabalho ou comando desconhecido, ou nada a "
                 "fazer: %s\n", NULL != arg_ptr ? arg_ptr : "");
        }
    } else if (0 == strcmp(buf, "monitor")) {
        if (!_monitor_command(zones_ptr, arg_ptr)) {
            _out(out_ptr, out_len, "error=sem monitor nessa direção ou comando desconhecido: "
                 "%s\n", NULL != arg_ptr ? arg_ptr : "");
        }
    } else if (0 == strcmp(buf, "overview")) {
        bool open = wlmaker_overview_is_open(zones_ptr->overview_ptr);
        if (!zones_ptr->cfg.scroll) {
            _out(out_ptr, out_len, "error=a Rolagem está desligada (wmake-zones mode scroll)\n");
        } else if (wlmaker_overview_set(zones_ptr->overview_ptr, _onoff(arg_ptr, open)) !=
                   _onoff(arg_ptr, open)) {
            _out(out_ptr, out_len, "error=a visão geral está desativada ([ScrollOverview] "
                 "Enabled) ou a tela está bloqueada\n");
        }
    } else if (0 == strcmp(buf, "picker")) {
        _picker_open(zones_ptr);
    } else if (0 == strcmp(buf, "undo") || 0 == strcmp(buf, "redo")) {
        bool redo = 0 == strcmp(buf, "redo");
        if (!_hist_step(zones_ptr, redo)) _out(out_ptr, out_len, "%s=empty\n", buf);
    } else if (0 == strcmp(buf, "restore")) {
        wlmtk_window_t *window_ptr = _active(zones_ptr);
        zones_window_t *w = _win(zones_ptr, window_ptr, false);
        if (NULL != w && !w->scrolled && (w->tiled || w->has_restore)) {
            _hist_push(zones_ptr, &window_ptr, 1);
            _restore(zones_ptr, w);
        }
    } else if (0 == strcmp(buf, "restore-all")) {
        _hist_push_all(zones_ptr, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        for (int i = 0; i < WINDOWS_MAX; ++i) {
            zones_window_t *w = &zones_ptr->windows[i];
            if (NULL != w->window_ptr && !w->tiled && !w->scrolled) {
                _restore(zones_ptr, w);
            }
        }
    } else if (0 == strcmp(buf, "arrange")) {
        _arrange(zones_ptr);
    } else if (0 == strcmp(buf, "float")) {
        wlmtk_window_t *window_ptr = _active(zones_ptr);
        zones_window_t *w = NULL != window_ptr ? _win(zones_ptr, window_ptr, true) : NULL;
        if (NULL != w) {
            _hist_push(zones_ptr, &window_ptr, 1);
            w->user_float = !w->user_float;
            w->rule_float = false;
            if (!w->user_float) w->order = ++zones_ptr->order_seq;
            _wlmaker_zones_tile_run(zones_ptr);
        }
    } else if (0 == strcmp(buf, "promote")) {
        wlmtk_window_t *window_ptr = _active(zones_ptr);
        zones_window_t *w = _win(zones_ptr, window_ptr, false);
        if (NULL != w && w->tiled) {
            zones_window_t *first = NULL;
            for (int i = 0; i < WINDOWS_MAX; ++i) {
                zones_window_t *o = &zones_ptr->windows[i];
                if (NULL != o->window_ptr && o->tiled && o != w &&
                    (NULL == first || o->order < first->order)) first = o;
            }
            if (NULL != first && first->order < w->order) {
                wlmtk_window_t *pair[2] = { w->window_ptr, first->window_ptr };
                _hist_push(zones_ptr, pair, 2);
                long t = w->order;
                w->order = first->order;
                first->order = t;
                zones_tset_t *s = _tset(zones_ptr, wlmtk_window_get_wlr_output(window_ptr), false);
                if (NULL != s) {
                    wz_bsp_swap(&s->bsp, (long)(uintptr_t)w->window_ptr,
                                (long)(uintptr_t)first->window_ptr);
                }
                _wlmaker_zones_tile_mark(zones_ptr);
            }
        }
    } else if ((0 == strcmp(buf, "grow") || 0 == strcmp(buf, "shrink")) &&
               _scroll_cmd(zones_ptr, "width", 0 == strcmp(buf, "grow") ? "+" : "-",
                           NULL, 0)) {
        // Column width, in the scrolling.
    } else if (0 == strcmp(buf, "grow") || 0 == strcmp(buf, "shrink")) {
        wlmtk_window_t *window_ptr = _active(zones_ptr);
        zones_window_t *w = _win(zones_ptr, window_ptr, false);
        struct wlr_output *o = NULL != window_ptr ?
            wlmtk_window_get_wlr_output(window_ptr) :
            wlmaker_server_get_output_at_cursor(zones_ptr->server_ptr);
        zones_tset_t *s = _tset(zones_ptr, o, true);
        double delta = 0 == strcmp(buf, "grow") ? 0.05 : -0.05;
        if (NULL != s) {
            int algo = wz_config_algo_for(&zones_ptr->cfg, o->name,
                                          _workspace_number(zones_ptr));
            if (WZ_TILE_BSP == algo && NULL != w && w->tiled) {
                wz_bsp_resize(&s->bsp, (long)(uintptr_t)window_ptr, WZ_RIGHT, delta);
                wz_bsp_resize(&s->bsp, (long)(uintptr_t)window_ptr, WZ_LEFT, delta);
            } else {
                wz_hist_entry *e = _hist_begin(zones_ptr);
                wz_hist_set_aux(e, lround(s->ratio * 10000));
                if (NULL != window_ptr) _hist_add(zones_ptr, e, window_ptr, NULL);
                wz_history_commit(&zones_ptr->history);
                s->ratio = BS_MAX(0.1, BS_MIN(0.9, s->ratio + delta));
            }
            for (int i = 0; i < WINDOWS_MAX; ++i) {
                memset(&zones_ptr->windows[i].expect, 0, sizeof(struct wlr_box));
            }
            _wlmaker_zones_tile_mark(zones_ptr);
        }
    } else if (0 == strcmp(buf, "preview") && NULL != arg_ptr) {
        if (NULL == zones_ptr->drag_window_ptr && !zones_ptr->picker) {
            _wlmaker_zones_overlay_show(
                zones_ptr, wlmaker_server_get_output_at_cursor(zones_ptr->server_ptr),
                arg_ptr, OV_PREVIEW);
            if (NULL != zones_ptr->preview_timer_ptr) {
                wl_event_source_timer_update(zones_ptr->preview_timer_ptr, 1800);
            }
        }
    } else if (0 == strcmp(buf, "overlay")) {
        // State of the overlay (tests and diagnostics).
        _out(out_ptr, out_len,
             "overlay=%s output=%s mode=%d zones=%d strip=%d sel=%s hover=%d"
             " picker=%d hl=%d\n",
             NULL != zones_ptr->overlay_output_ptr ? "shown" : "hidden",
             NULL != zones_ptr->overlay_output_ptr ?
             zones_ptr->overlay_output_ptr->name : "-",
             zones_ptr->ov_mode, zones_ptr->nzones, zones_ptr->strip,
             0 <= zones_ptr->strip_sel ? zones_ptr->strip_id[zones_ptr->strip_sel] : "-",
             zones_ptr->strip_hover, zones_ptr->picker, zones_ptr->hl_a);
        for (int i = 0; i < zones_ptr->strip_n; ++i) {
            wz_rect c = zones_ptr->strip_cell[i], t = zones_ptr->strip_thumb[i];
            _out(out_ptr, out_len, "cell=%s %dx%d%+d%+d thumb=%dx%d%+d%+d\n",
                 zones_ptr->strip_id[i], c.w, c.h, c.x, c.y, t.w, t.h, t.x, t.y);
        }
    } else if (0 == strcmp(buf, "reload")) {
        wlmaker_zones_reload(zones_ptr);
    } else if (0 == strcmp(buf, "editor")) {
        wlm_util_subprocess_monitor_run(zones_ptr->server_ptr->monitor_ptr,
            bs_subprocess_create_cmdline("wmake-zones-prefs --editor"));
    } else if (0 == strcmp(buf, "prefs")) {
        // Optional page: general, zones, tiling, monitors, appearance,
        // keys, rules, advanced.
        char cmd[96] = "wmake-zones-prefs";
        if (NULL != arg_ptr && strlen(arg_ptr) < 40 &&
            strspn(arg_ptr, "abcdefghijklmnopqrstuvwxyz") == strlen(arg_ptr)) {
            snprintf(cmd, sizeof(cmd), "wmake-zones-prefs --%s", arg_ptr);
        }
        wlm_util_subprocess_monitor_run(zones_ptr->server_ptr->monitor_ptr,
            bs_subprocess_create_cmdline(cmd));
    } else if (0 == strcmp(buf, "quit")) {
        // The compositor stays; nothing to do.
    } else {
        _out(out_ptr, out_len, "error=comando desconhecido: %s\n", buf);
    }
}

/* == Socket =============================================================== */

/** A client of the control socket, read as its bytes arrive. */
struct zones_conn {
    /** Back-link. */
    wlmaker_zones_t           *zones_ptr;
    /** Socket. */
    int                       fd;
    /** Its event source. */
    struct wl_event_source    *source_ptr;
    /** Bytes read. */
    size_t                    len;
    /** The command line. */
    char                      line[WZ_IPC_MAX];
    /** Whether it gets the events, instead of one reply. */
    bool                      events;
};

/** Subscribers to the events, at most: The others take commands. */
#define ZONES_SUBSCRIBERS_MAX 4

/** Closes a client and forgets it. */
static void _zones_conn_close(struct zones_conn *conn_ptr)
{
    wlmaker_zones_t *zones_ptr = conn_ptr->zones_ptr;
    for (size_t i = 0; i < sizeof(zones_ptr->conn_ptr) / sizeof(zones_ptr->conn_ptr[0]); ++i) {
        if (zones_ptr->conn_ptr[i] == conn_ptr) zones_ptr->conn_ptr[i] = NULL;
    }
    if (NULL != conn_ptr->source_ptr) wl_event_source_remove(conn_ptr->source_ptr);
    close(conn_ptr->fd);
    free(conn_ptr);
}

/** Mixes a value into a digest. */
static uint64_t _mix(uint64_t digest, uint64_t value)
{
    digest = (digest ^ value) * 0x100000001b3ULL;
    return digest ^ (digest >> 29);
}

/** Iterator: Mixes a workspace into the digest at `ud_ptr`. */
static void _digest_workspace(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    uint64_t *digest_ptr = ud_ptr;
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
    const char *name_ptr;
    int number;
    wlmtk_workspace_get_details(ws_ptr, &name_ptr, &number);
    uint64_t d = _mix(*digest_ptr, (uintptr_t)ws_ptr);
    d = _mix(d, (uintptr_t)wlmtk_workspace_get_wlr_output(ws_ptr));
    d = _mix(d, (uint64_t)number << 1 | wlmtk_workspace_shown(ws_ptr));
    for (const char *c = name_ptr; NULL != c && '\0' != *c; ++c) d = _mix(d, (uint8_t)*c);
    *digest_ptr = d;
}

/** @return Digests of what the subscribers are told about. */
static zones_digest_t _digest(wlmaker_zones_t *zones_ptr)
{
    wlmaker_server_t *server_ptr = zones_ptr->server_ptr;
    zones_digest_t d = {
        .mode = wz_config_mode(&zones_ptr->cfg),
        .workspaces = _mix(0, (uintptr_t)wlmtk_desktop_get_current_workspace(
                               server_ptr->desktop_ptr)),
        .focus = (uintptr_t)server_ptr->wlr_seat_ptr->keyboard_state.focused_surface
    };
    wlmtk_desktop_for_each_workspace(
        server_ptr->desktop_ptr, _digest_workspace, &d.workspaces);

    struct wlr_output_layout_output *lo;
    wl_list_for_each(lo, &server_ptr->wlr_output_layout_ptr->outputs, link) {
        struct wlr_box box;
        wlr_output_layout_get_box(server_ptr->wlr_output_layout_ptr, lo->output, &box);
        d.outputs = _mix(_mix(_mix(d.outputs, (uintptr_t)lo->output),
                              (uint64_t)(uint32_t)box.x << 32 | (uint32_t)box.y),
                         (uint64_t)(uint32_t)box.width << 32 | (uint32_t)box.height);

        wlmaker_scroll_strip_t strip;
        if (!wlmaker_scroll_get_strip(
                zones_ptr->scroll_ptr,
                wlmtk_desktop_get_shown_workspace(server_ptr->desktop_ptr, lo->output),
                lo->output, &strip)) continue;
        const wz_scroll *s = strip.scroll_ptr;
        d.layout = _mix(_mix(_mix(d.layout, (uintptr_t)lo->output), s->active),
                        (uint64_t)(uint32_t)strip.nleft << 32 | (uint32_t)strip.nright);
        for (int c = 0; c < s->ncol; ++c) {
            const wz_scroll_col *col_ptr = &s->col[c];
            d.layout = _mix(_mix(d.layout, (uint64_t)(uint32_t)col_ptr->width << 32 |
                                 (uint32_t)col_ptr->active),
                            (uint64_t)(0 < col_ptr->restore) << 1 | (0 != col_ptr->tabbed));
            for (int r = 0; r < col_ptr->n; ++r) d.layout = _mix(d.layout, (uint64_t)col_ptr->id[r]);
        }
    }
    return d;
}

/** @return The number of subscribers to the events. */
static size_t _subscribers(const wlmaker_zones_t *zones_ptr)
{
    size_t n = 0;
    for (size_t i = 0; i < sizeof(zones_ptr->conn_ptr) / sizeof(zones_ptr->conn_ptr[0]); ++i) {
        n += NULL != zones_ptr->conn_ptr[i] && zones_ptr->conn_ptr[i]->events;
    }
    return n;
}

/** Tells the subscribers what changed, one line each. A full queue drops one. */
static void _events_send(void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = data_ptr;
    zones_ptr->events_source_ptr = NULL;
    zones_digest_t d = _digest(zones_ptr);
    const struct { uint64_t now, was; const char *line_ptr; } kinds[] = {
        { d.mode, zones_ptr->digest.mode, "{\"event\":\"mode\"}\n" },
        { d.outputs, zones_ptr->digest.outputs, "{\"event\":\"output\"}\n" },
        { d.workspaces, zones_ptr->digest.workspaces, "{\"event\":\"workspace\"}\n" },
        { d.layout, zones_ptr->digest.layout, "{\"event\":\"layout\"}\n" },
        { d.focus, zones_ptr->digest.focus, "{\"event\":\"focus\"}\n" },
    };
    zones_ptr->digest = d;
    char out[160] = "";
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); ++i) {
        if (kinds[i].now != kinds[i].was) strcat(out, kinds[i].line_ptr);
    }
    size_t len = strlen(out);
    if (0 == len) return;
    for (size_t i = 0; i < sizeof(zones_ptr->conn_ptr) / sizeof(zones_ptr->conn_ptr[0]); ++i) {
        struct zones_conn *conn_ptr = zones_ptr->conn_ptr[i];
        if (NULL == conn_ptr || !conn_ptr->events) continue;
        if ((ssize_t)len != send(conn_ptr->fd, out, len, MSG_NOSIGNAL | MSG_DONTWAIT)) {
            _zones_conn_close(conn_ptr);
        }
    }
}

/** Something may have changed: The subscribers hear of it once idle. */
static void _events_mark(wlmaker_zones_t *zones_ptr)
{
    if (NULL != zones_ptr->events_source_ptr || 0 == _subscribers(zones_ptr)) return;
    zones_ptr->events_source_ptr = wl_event_loop_add_idle(
        wl_display_get_event_loop(zones_ptr->server_ptr->wl_display_ptr),
        _events_send, zones_ptr);
}

/** The client asked for the events: It stays connected to hear of them. */
static void _events_subscribe(struct zones_conn *conn_ptr)
{
    wlmaker_zones_t *zones_ptr = conn_ptr->zones_ptr;
    size_t subscribers = _subscribers(zones_ptr);
    if (ZONES_SUBSCRIBERS_MAX <= subscribers) {
        static const char full[] = "error=assinantes demais\n";
        (void)!send(conn_ptr->fd, full, sizeof(full) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
        _zones_conn_close(conn_ptr);
        return;
    }
    // The first one starts from what is now; others keep what is pending.
    if (0 == subscribers) zones_ptr->digest = _digest(zones_ptr);
    conn_ptr->events = true;
    conn_ptr->len = 0;
}

/** Bytes from a client: once the line is complete, one command, one reply. */
static int _zones_conn_readable(int fd, __UNUSED__ uint32_t mask, void *data_ptr)
{
    struct zones_conn *conn_ptr = data_ptr;
    if (conn_ptr->events) {
        // A subscriber only listens: Bytes from it are ignored, until it leaves.
        char discard[256];
        ssize_t n = recv(fd, discard, sizeof(discard), MSG_DONTWAIT);
        if (0 == n || (0 > n && EAGAIN != errno && EINTR != errno)) {
            _zones_conn_close(conn_ptr);
        }
        return 0;
    }
    ssize_t n = recv(fd, conn_ptr->line + conn_ptr->len,
                     sizeof(conn_ptr->line) - 1 - conn_ptr->len, MSG_DONTWAIT);
    if (0 > n && (EAGAIN == errno || EINTR == errno)) return 0;
    if (0 < n) {
        conn_ptr->len += (size_t)n;
        conn_ptr->line[conn_ptr->len] = '\0';
        if (NULL == memchr(conn_ptr->line, '\n', conn_ptr->len) &&
            conn_ptr->len < sizeof(conn_ptr->line) - 1) {
            return 0;  // More to come.
        }
    }
    if (6 == strcspn(conn_ptr->line, "\r\n") &&
        0 == strncmp(conn_ptr->line, "events", 6)) {
        _events_subscribe(conn_ptr);
        return 0;
    }
    if (0 < conn_ptr->len) {
        static char out[131072];
        wlmaker_zones_command(conn_ptr->zones_ptr, conn_ptr->line, out, sizeof(out));
        size_t l = strlen(out);
        if (0 == l) strcpy(out, "ok\n");
        strncat(out, "\n", sizeof(out) - strlen(out) - 1);
        (void)!send(fd, out, strlen(out), MSG_NOSIGNAL | MSG_DONTWAIT);
    }
    _zones_conn_close(conn_ptr);
    return 0;
}

/** A client connected: read it from the event loop, never blocking. */
static int _wlmaker_zones_handle_listen(int fd, __UNUSED__ uint32_t mask, void *data_ptr)
{
    wlmaker_zones_t *zones_ptr = data_ptr;
    int c = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (0 > c) return 0;
    size_t slot = 0;
    const size_t max = sizeof(zones_ptr->conn_ptr) / sizeof(zones_ptr->conn_ptr[0]);
    while (slot < max && NULL != zones_ptr->conn_ptr[slot]) ++slot;
    if (!wz_ipc_peer_ok(c) || slot >= max) {
        close(c);
        return 0;
    }
    struct zones_conn *conn_ptr = calloc(1, sizeof(*conn_ptr));
    if (NULL == conn_ptr) {
        close(c);
        return 0;
    }
    conn_ptr->zones_ptr = zones_ptr;
    conn_ptr->fd = c;
    conn_ptr->source_ptr = wl_event_loop_add_fd(
        wl_display_get_event_loop(zones_ptr->server_ptr->wl_display_ptr),
        c, WL_EVENT_READABLE, _zones_conn_readable, conn_ptr);
    if (NULL == conn_ptr->source_ptr) {
        close(c);
        free(conn_ptr);
        return 0;
    }
    zones_ptr->conn_ptr[slot] = conn_ptr;
    return 0;
}

/* == Key profiles ========================================================= */

/** The keys of Niri's defaults, and a few of the wheel, for our commands. */
#define NIRI_KEYS \
    "\"Logo+Left\"=(Zones,\"focus left\");" \
    "\"Logo+Right\"=(Zones,\"focus right\");" \
    "\"Logo+Up\"=(Zones,\"focus up\");" \
    "\"Logo+Down\"=(Zones,\"focus down\");" \
    "\"Logo+Home\"=(Zones,\"scroll first\");" \
    "\"Logo+End\"=(Zones,\"scroll last\");" \
    "\"Logo+bracketleft\"=(Zones,\"column join left\");" \
    "\"Logo+bracketright\"=(Zones,\"column join right\");" \
    "\"Logo+period\"=(Zones,\"column split\");" \
    "\"Logo+C\"=(Zones,\"column center\");" \
    "\"Logo+minus\"=(Zones,\"column width -10%\");" \
    "\"Logo+equal\"=(Zones,\"column width +10%\");" \
    "\"Logo+Shift+minus\"=(Zones,\"column height -10%\");" \
    "\"Logo+Shift+equal\"=(Zones,\"column height +10%\");" \
    "\"Logo+U\"=(Zones,\"workspace next\");" \
    "\"Logo+I\"=(Zones,\"workspace previous\");" \
    "\"Logo+Ctrl+U\"=(Zones,\"workspace move-column next\");" \
    "\"Logo+Ctrl+I\"=(Zones,\"workspace move-column previous\");" \
    "\"Logo+Shift+Page_Down\"=(Zones,\"workspace move down\");" \
    "\"Logo+Shift+Page_Up\"=(Zones,\"workspace move up\");" \
    "\"Logo+Q\"=WindowClose;" \
    "\"Logo+WheelDown\"=(Zones,\"workspace next\");" \
    "\"Logo+WheelUp\"=(Zones,\"workspace previous\");" \
    "\"Logo+Ctrl+WheelDown\"=(Zones,\"workspace move-column next\");" \
    "\"Logo+Ctrl+WheelUp\"=(Zones,\"workspace move-column previous\");" \
    "\"Logo+WheelRight\"=(Zones,\"focus right\");" \
    "\"Logo+WheelLeft\"=(Zones,\"focus left\");" \
    "\"Logo+Shift+WheelDown\"=(Zones,\"focus right\");" \
    "\"Logo+Shift+WheelUp\"=(Zones,\"focus left\");"

/** Binds the keys. An idle: The binding that had the file read is replaced. */
static void _bind_keys(void *ud_ptr)
{
    wlmaker_zones_t *zones_ptr = ud_ptr;
    zones_ptr->keys_source_ptr = NULL;
    wlmaker_server_bind_keys(
        zones_ptr->server_ptr, zones_ptr->server_ptr->config_dict_ptr);
}

/** Has the keys bound, once the current event is handled. */
static void _bind_keys_later(wlmaker_zones_t *zones_ptr)
{
    if (NULL != zones_ptr->keys_source_ptr) return;
    zones_ptr->keys_source_ptr = wl_event_loop_add_idle(
        wl_display_get_event_loop(zones_ptr->server_ptr->wl_display_ptr),
        _bind_keys, zones_ptr);
}

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
const char *wlmaker_zones_key_profile(const wlmaker_zones_t *zones_ptr)
{
    if (NULL == zones_ptr) return NULL;
    switch (zones_ptr->cfg.live.keys) {
    case WZ_KEYS_NIRI:
        return "{" NIRI_KEYS "}";
    case WZ_KEYS_NIRI_WS:
        return "{" NIRI_KEYS
            "\"Alt+W\"=(Zones,\"workspace previous\");"
            "\"Alt+S\"=(Zones,\"workspace next\");}";
    case WZ_KEYS_DEFAULT:
    default:
        return NULL;
    }
}

/* ------------------------------------------------------------------------- */
wlmaker_zones_t *wlmaker_zones_create(wlmaker_server_t *server_ptr)
{
    wlmaker_zones_t *zones_ptr = logged_calloc(1, sizeof(wlmaker_zones_t));
    if (NULL == zones_ptr) return NULL;
    zones_ptr->server_ptr = server_ptr;
    zones_ptr->listen_fd = -1;
    // wmake-zones installs its catalog in the same prefix; we draw UTF-8.
    bind_textdomain_codeset(WMAKE_ZONES_I18N_DOMAIN, "UTF-8");
    zones_ptr->hl_a = zones_ptr->hl_b = -1;
    zones_ptr->strip_hover = zones_ptr->strip_mini = zones_ptr->strip_sel = -1;
    zones_ptr->cfg_path_ptr = wz_config_path();
    wz_config_defaults(&zones_ptr->cfg);
    wz_config_load(&zones_ptr->cfg, zones_ptr->cfg_path_ptr);
    _config_problem(zones_ptr, zones_ptr->cfg.problem);
    wz_theme_load(&zones_ptr->theme, NULL);
    wz_history_init(&zones_ptr->history, zones_ptr->cfg.history_depth);

    zones_ptr->esc_combo = (struct wlmim_keybinding_combo){
        .keysym = XKB_KEY_Escape, .modifiers = 0,
        .modifiers_mask = wlmim_modifiers_default_mask, .ignore_case = true };

    if (!wlmtk_panel_init(&zones_ptr->super_panel, &_wlmaker_zones_positioning)) {
        wlmaker_zones_destroy(zones_ptr);
        return NULL;
    }
    wlmtk_panel_extend(&zones_ptr->super_panel, &_wlmaker_zones_panel_vmt);
    wlmtk_element_set_visible(wlmtk_panel_element(&zones_ptr->super_panel), true);
    if (!wlmtk_buffer_init(&zones_ptr->buffer)) {
        wlmaker_zones_destroy(zones_ptr);
        return NULL;
    }
    wlmtk_element_vmt_t vmt = {
        .pointer_accepts_motion = _wlmaker_zones_buffer_accepts_motion,
        .pointer_button = _wlmaker_zones_buffer_pointer_button };
    zones_ptr->orig_buffer_vmt = wlmtk_element_extend(
        wlmtk_buffer_element(&zones_ptr->buffer), &vmt);
    wlmtk_element_set_visible(wlmtk_buffer_element(&zones_ptr->buffer), true);
    wlmtk_container_add_element(&zones_ptr->super_panel.super_container,
                                wlmtk_buffer_element(&zones_ptr->buffer));

    const wlmaker_scroll_owner_t scroll_owner = {
        .ud_ptr = zones_ptr,
        .prepare = _scroll_prepare,
        .accepts = _scroll_accepts,
        .entered = _scroll_entered,
        .left = _scroll_left,
        .arranged = _scroll_arranged
    };
    zones_ptr->scroll_ptr = wlmaker_scroll_create(
        server_ptr, &zones_ptr->cfg, &scroll_owner);
    if (NULL != zones_ptr->scroll_ptr) {
        zones_ptr->dynamic_ptr = wlmaker_dynamic_workspaces_create(
            server_ptr, &zones_ptr->cfg, zones_ptr->scroll_ptr);
    }
    if (NULL != zones_ptr->dynamic_ptr) {
        zones_ptr->overview_ptr = wlmaker_overview_create(
            server_ptr, &zones_ptr->cfg, &zones_ptr->theme,
            zones_ptr->scroll_ptr, zones_ptr->dynamic_ptr);
    }
    if (NULL != zones_ptr->overview_ptr) {
        zones_ptr->swipe_ptr = wlmaker_swipe_create(
            server_ptr, &zones_ptr->cfg, zones_ptr->scroll_ptr,
            zones_ptr->dynamic_ptr, zones_ptr->overview_ptr);
    }
    if (NULL == zones_ptr->swipe_ptr) {
        wlmaker_zones_destroy(zones_ptr);
        return NULL;
    }
    wlmim_set_swipe_filter(
        server_ptr->input_manager_ptr, _swipe_filter, zones_ptr);

    wlmtk_desktop_events_t *e = wlmtk_desktop_events(server_ptr->desktop_ptr);
    wlmtk_util_connect_listener_signal(&e->window_move_begin,
        &zones_ptr->move_begin_listener, _wlmaker_zones_handle_move_begin);
    wlmtk_util_connect_listener_signal(&e->window_move_motion,
        &zones_ptr->move_motion_listener, _wlmaker_zones_handle_move_motion);
    wlmtk_util_connect_listener_signal(&e->window_move_end,
        &zones_ptr->move_end_listener, _wlmaker_zones_handle_move_end);
    wlmtk_util_connect_listener_signal(&e->window_resize_end,
        &zones_ptr->resize_end_listener, _wlmaker_zones_handle_resize_end);
    wlmtk_util_connect_listener_signal(&e->window_mapped,
        &zones_ptr->window_mapped_listener, _wlmaker_zones_handle_window_mapped);
    wlmtk_util_connect_listener_signal(&e->window_unmapped,
        &zones_ptr->window_unmapped_listener, _wlmaker_zones_handle_window_unmapped);
    wlmtk_util_connect_listener_signal(&e->window_transferred,
        &zones_ptr->window_transferred_listener,
        _wlmaker_zones_handle_window_transferred);
    wlmtk_util_connect_listener_signal(&e->workspace_changed,
        &zones_ptr->workspace_changed_listener, _wlmaker_zones_handle_workspace_changed);
    wlmtk_util_connect_listener_signal(&e->usable_area_changed,
        &zones_ptr->usable_area_listener, _wlmaker_zones_handle_usable_area);
    wlmtk_util_connect_listener_signal(&server_ptr->wlr_output_layout_ptr->events.change,
        &zones_ptr->output_layout_change_listener, _wlmaker_zones_handle_output_layout_change);
    wlmtk_util_connect_listener_signal(&server_ptr->wlr_seat_ptr->keyboard_state.events.focus_change,
        &zones_ptr->focus_change_listener, _handle_focus_change);

    struct wl_event_loop *loop_ptr = wl_display_get_event_loop(server_ptr->wl_display_ptr);
    zones_ptr->tile_timer_ptr = wl_event_loop_add_timer(
        loop_ptr, _wlmaker_zones_tile_run, zones_ptr);
    zones_ptr->preview_timer_ptr = wl_event_loop_add_timer(
        loop_ptr, _wlmaker_zones_preview_done, zones_ptr);
    zones_ptr->dwell_timer_ptr = wl_event_loop_add_timer(
        loop_ptr, _wlmaker_zones_dwell, zones_ptr);
    zones_ptr->resize_timer_ptr = wl_event_loop_add_timer(
        loop_ptr, _wlmaker_zones_resize_done, zones_ptr);

    // Control socket: $XDG_RUNTIME_DIR/wmake-zones/wayland-<display>.sock.
    // wlmaker sets WAYLAND_DISPLAY just before running; build the path
    // from the server's socket name.
    if (NULL != server_ptr->wl_socket_name_ptr) {
        setenv("WAYLAND_DISPLAY", server_ptr->wl_socket_name_ptr, true);
    }
    zones_ptr->sock_path_ptr = wz_ipc_path("wayland");
    if (NULL != zones_ptr->sock_path_ptr) {
        zones_ptr->listen_fd = wz_ipc_server(zones_ptr->sock_path_ptr);
        if (0 <= zones_ptr->listen_fd) {
            if (0 != stat(zones_ptr->sock_path_ptr, &zones_ptr->sock_stat)) {
                memset(&zones_ptr->sock_stat, 0, sizeof(zones_ptr->sock_stat));
            }
            zones_ptr->listen_source_ptr = wl_event_loop_add_fd(
                loop_ptr, zones_ptr->listen_fd, WL_EVENT_READABLE,
                _wlmaker_zones_handle_listen, zones_ptr);
        } else {
            bs_log(BS_WARNING, "zones: No control socket at %s",
                   zones_ptr->sock_path_ptr);
        }
    }
    _wlmaker_zones_tile_mark(zones_ptr);
    if (WZ_KEYS_DEFAULT != zones_ptr->cfg.live.keys) _bind_keys_later(zones_ptr);
    return zones_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmaker_zones_destroy(wlmaker_zones_t *zones_ptr)
{
    if (NULL == zones_ptr) return;
    // The windows outlive the zones (the server closes the clients later).
    wlmim_set_swipe_filter(
        zones_ptr->server_ptr->input_manager_ptr, NULL, NULL);
    wlmaker_swipe_destroy(zones_ptr->swipe_ptr);
    wlmaker_overview_destroy(zones_ptr->overview_ptr);
    wlmaker_dynamic_workspaces_destroy(zones_ptr->dynamic_ptr);
    wlmaker_scroll_destroy(zones_ptr->scroll_ptr);
    _picker_close(zones_ptr);
    _wlmaker_zones_overlay_hide(zones_ptr);
    if (NULL != zones_ptr->esc_binding_ptr) {
        wlmim_unbind_key(zones_ptr->server_ptr->input_manager_ptr,
                         zones_ptr->esc_binding_ptr);
    }
    for (size_t i = 0; i < sizeof(zones_ptr->conn_ptr) / sizeof(zones_ptr->conn_ptr[0]); ++i) {
        if (NULL != zones_ptr->conn_ptr[i]) _zones_conn_close(zones_ptr->conn_ptr[i]);
    }
    if (NULL != zones_ptr->listen_source_ptr) {
        wl_event_source_remove(zones_ptr->listen_source_ptr);
    }
    if (0 <= zones_ptr->listen_fd) close(zones_ptr->listen_fd);
    if (NULL != zones_ptr->sock_path_ptr) {
        if (0 <= zones_ptr->listen_fd) {
            wz_ipc_unlink(zones_ptr->sock_path_ptr, &zones_ptr->sock_stat);
        }
        free(zones_ptr->sock_path_ptr);
    }
    struct wl_event_source *timers[] = {
        zones_ptr->tile_timer_ptr, zones_ptr->preview_timer_ptr,
        zones_ptr->dwell_timer_ptr, zones_ptr->resize_timer_ptr };
    for (size_t i = 0; i < sizeof(timers) / sizeof(timers[0]); ++i) {
        if (NULL != timers[i]) wl_event_source_remove(timers[i]);
    }
    if (NULL != zones_ptr->events_source_ptr) {
        wl_event_source_remove(zones_ptr->events_source_ptr);
    }
    if (NULL != zones_ptr->keys_source_ptr) {
        wl_event_source_remove(zones_ptr->keys_source_ptr);
    }
    wlmtk_util_disconnect_listener(&zones_ptr->focus_change_listener);
    wlmtk_util_disconnect_listener(&zones_ptr->output_layout_change_listener);
    wlmtk_util_disconnect_listener(&zones_ptr->usable_area_listener);
    wlmtk_util_disconnect_listener(&zones_ptr->workspace_changed_listener);
    wlmtk_util_disconnect_listener(&zones_ptr->window_transferred_listener);
    wlmtk_util_disconnect_listener(&zones_ptr->window_unmapped_listener);
    wlmtk_util_disconnect_listener(&zones_ptr->window_mapped_listener);
    wlmtk_util_disconnect_listener(&zones_ptr->resize_end_listener);
    wlmtk_util_disconnect_listener(&zones_ptr->move_end_listener);
    wlmtk_util_disconnect_listener(&zones_ptr->move_motion_listener);
    wlmtk_util_disconnect_listener(&zones_ptr->move_begin_listener);
    if (NULL != wlmtk_buffer_element(&zones_ptr->buffer)->parent_container_ptr) {
        wlmtk_container_remove_element(&zones_ptr->super_panel.super_container,
                                       wlmtk_buffer_element(&zones_ptr->buffer));
    }
    wlmtk_buffer_fini(&zones_ptr->buffer);
    wlmtk_panel_fini(&zones_ptr->super_panel);
    for (int i = 0; i < ZONES_MAX; ++i) free(zones_ptr->names[i]);
    for (int i = 0; i < TSETS_MAX; ++i) wz_bsp_clear(&zones_ptr->tsets[i].bsp);
    _strip_clear(zones_ptr);
    _drag_layout_clear(zones_ptr);
    free(zones_ptr->shown_tree_ptr);
    wz_history_free(&zones_ptr->history);
    wz_config_free(&zones_ptr->cfg);
    free(zones_ptr->cfg_problem_ptr);
    free(zones_ptr->cfg_path_ptr);
    free(zones_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_zones_reload(wlmaker_zones_t *zones_ptr)
{
    if (NULL == zones_ptr) return;
    bool was = zones_ptr->cfg.autotile;
    wz_config c;
    wz_config_defaults(&c);
    wz_config_load(&c, zones_ptr->cfg_path_ptr);
    _config_problem(zones_ptr, c.problem);
    if (NULL != c.problem) {
        wz_config_free(&c);
        return;
    }
    if (c.live.keys != zones_ptr->cfg.live.keys) _bind_keys_later(zones_ptr);
    wz_config_free(&zones_ptr->cfg);
    zones_ptr->cfg = c;
    wz_theme_load(&zones_ptr->theme, NULL);
    wz_history_set_depth(&zones_ptr->history, zones_ptr->cfg.history_depth);
    // Rules may have changed: Look them up again for new windows only.
    if (was && !zones_ptr->cfg.autotile) _wlmaker_zones_untile_all(zones_ptr);
    for (int i = 0; i < WINDOWS_MAX; ++i) {
        _wlmaker_zones_apply_drag_modifier(zones_ptr, zones_ptr->windows[i].window_ptr);
    }
    _wlmaker_zones_tile_mark(zones_ptr);
}

/* == Unit tests =========================================================== */

static void _wlmaker_zones_test_json_str(bs_test_t *test_ptr);
static void _wlmaker_zones_test_rule_monitor(bs_test_t *test_ptr);
static void _wlmaker_zones_test_rules_shown(bs_test_t *test_ptr);
static void _wlmaker_zones_test_rule_zone_workspace(bs_test_t *test_ptr);

/** Unit test cases. */
static const bs_test_case_t _wlmaker_zones_test_cases[] = {
    { true, "json_str", _wlmaker_zones_test_json_str },
    { true, "rule_monitor", _wlmaker_zones_test_rule_monitor },
    { true, "rules_shown", _wlmaker_zones_test_rules_shown },
    { true, "rule_zone_workspace", _wlmaker_zones_test_rule_zone_workspace },
    BS_TEST_CASE_SENTINEL()
};

const bs_test_set_t wlmaker_zones_test_set = BS_TEST_SET(
    true, "zones", _wlmaker_zones_test_cases);

/* ------------------------------------------------------------------------- */
/** Strings in the JSON replies: Escaped, and UTF-8 even from other bytes. */
void _wlmaker_zones_test_json_str(bs_test_t *test_ptr)
{
    static const struct { const char *in_ptr; const char *out_ptr; } t[] = {
        { NULL, "\"\"" },
        { "a\"b\\c\n", "\"a\\\"b\\\\c\\u000a\"" },
        { "Ação ✓ 𝄞", "\"Ação ✓ 𝄞\"" },
        // Latin-1 "Ação", a cut sequence, an overlong "/", a surrogate.
        { "A\xe7\xe3o", "\"A\\ufffd\\ufffdo\"" },
        { "x\xe2\x9c", "\"x\\ufffd\\ufffd\"" },
        { "\xc0\xaf", "\"\\ufffd\\ufffd\"" },
        { "\xed\xa0\x80", "\"\\ufffd\\ufffd\\ufffd\"" },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); ++i) {
        char out[64] = "";
        _json_t j = { .out_ptr = out, .out_len = sizeof(out) };
        _json_str(&j, t[i].in_ptr);
        BS_TEST_VERIFY_STREQ(test_ptr, t[i].out_ptr, out);
    }
}

/** Outputs A and B side by side, each showing a workspace bound to it. */
typedef struct {
    /** The display. */
    struct wl_display         *wl_display_ptr;
    /** The scene of the desktop. */
    struct wlr_scene          *wlr_scene_ptr;
    /** Outputs A and B. */
    struct wlr_output         outputs[2];
    /** The workspaces bound to A and B. */
    wlmtk_workspace_t         *workspaces[2];
    /** Only the desktop and the output layout. */
    wlmaker_server_t          server;
    /** Zones on that server, without a panel or scrolling. */
    wlmaker_zones_t           zones;
    /** The one rule of the configuration. */
    wz_rule                   rule;
} _zones_test_t;

static void _zones_test_destroy(_zones_test_t *t);

/** @return The fixture, with the one rule enabled, or NULL on error. */
static _zones_test_t *_zones_test_create(void)
{
    _zones_test_t *t = logged_calloc(1, sizeof(_zones_test_t));
    if (NULL == t) return NULL;
    t->wl_display_ptr = wl_display_create();
    t->wlr_scene_ptr = wlr_scene_create();
    if (NULL == t->wl_display_ptr || NULL == t->wlr_scene_ptr) goto error;
    t->server.wlr_output_layout_ptr = wlr_output_layout_create(
        t->wl_display_ptr);
    static const struct wlmtk_desktop_style style = {};
    t->server.desktop_ptr = wlmtk_desktop_create(
        t->wlr_scene_ptr, &style, t->server.wlr_output_layout_ptr);
    if (NULL == t->server.desktop_ptr) goto error;
    static char *names[] = { "A", "B" };
    static const struct wlmtk_tile_style tstyle = {};
    for (int i = 0; i < 2; ++i) {
        t->outputs[i] = (struct wlr_output){
            .name = names[i], .width = 1024, .height = 768, .scale = 1 };
        wlmtk_test_wlr_output_init(&t->outputs[i]);
        wlr_output_layout_add_auto(
            t->server.wlr_output_layout_ptr, &t->outputs[i]);
        t->workspaces[i] = wlmtk_workspace_create(
            t->server.wlr_output_layout_ptr, names[i], &tstyle);
        if (NULL == t->workspaces[i]) goto error;
        wlmtk_desktop_add_workspace(t->server.desktop_ptr, t->workspaces[i]);
        wlmtk_desktop_set_workspace_output(
            t->server.desktop_ptr, t->workspaces[i], &t->outputs[i]);
    }
    t->zones.server_ptr = &t->server;
    wz_config_defaults(&t->zones.cfg);
    t->zones.cfg.rules_enabled = 1;
    t->zones.cfg.rules = &t->rule;
    t->zones.cfg.nrules = 1;
    static char id[] = "probe";
    t->rule = (wz_rule){ .id = id, .wm_class = id, .action = WZ_RULE_FLOAT };
    return t;

error:
    _zones_test_destroy(t);
    return NULL;
}

/** Destroys the fixture. */
static void _zones_test_destroy(_zones_test_t *t)
{
    t->zones.cfg.rules = NULL;
    t->zones.cfg.nrules = 0;
    wz_config_free(&t->zones.cfg);
    if (NULL != t->server.desktop_ptr) {
        wlmtk_desktop_destroy(t->server.desktop_ptr);
    }
    for (int i = 0; i < 2; ++i) {
        if (NULL == t->outputs[i].name) continue;
        wlr_output_layout_remove(
            t->server.wlr_output_layout_ptr, &t->outputs[i]);
    }
    if (NULL != t->server.wlr_output_layout_ptr) {
        wlr_output_layout_destroy(t->server.wlr_output_layout_ptr);
    }
    if (NULL != t->wl_display_ptr) wl_display_destroy(t->wl_display_ptr);
    if (NULL != t->wlr_scene_ptr) {
        wlr_scene_node_destroy(&t->wlr_scene_ptr->tree.node);
    }
    free(t);
}

/* ------------------------------------------------------------------------- */
/** A rule's monitor moves a floating window there, and its workspace. */
void _wlmaker_zones_test_rule_monitor(bs_test_t *test_ptr)
{
    _zones_test_t *t = _zones_test_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, t);
    static char monitor[] = "B";
    t->rule.monitor = monitor;

    wlmtk_fake_element_t *fe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr);
    wlmtk_fake_element_set_dimensions(fe_ptr, 40, 30);
    wlmtk_window_t *w = wlmtk_test_window_create(&fe_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_set_app_id(w, "probe", NULL));
    wlmtk_workspace_map_window(t->workspaces[0], w);
    wlmtk_workspace_set_window_position(t->workspaces[0], w, 10, 20);

    _apply_rules(&t->zones, _win(&t->zones, w, true));
    BS_TEST_VERIFY_EQ(test_ptr, t->workspaces[1], wlmtk_window_get_workspace(w));
    struct wlr_box b = wlmtk_window_get_bounding_box(w);
    BS_TEST_VERIFY_EQ(
        test_ptr, &t->outputs[1], wlr_output_layout_output_at(
            t->server.wlr_output_layout_ptr,
            b.x + b.width / 2.0, b.y + b.height / 2.0));

    wlmtk_workspace_unmap_window(wlmtk_window_get_workspace(w), w);
    wlmtk_window_destroy(w);
    wlmtk_element_destroy(&fe_ptr->element);
    _zones_test_destroy(t);
}

/* ------------------------------------------------------------------------- */
/** The rules apply on the other monitor, before the scrolling takes it. */
void _wlmaker_zones_test_rules_shown(bs_test_t *test_ptr)
{
    _zones_test_t *t = _zones_test_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, t);
    t->rule.action = WZ_RULE_IGNORE;

    wlmtk_window_t *w = wlmtk_test_window_create(NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_set_app_id(w, "probe", NULL));
    wlmtk_workspace_map_window(t->workspaces[1], w);
    BS_TEST_VERIFY_EQ(
        test_ptr, t->workspaces[0],
        wlmtk_desktop_get_current_workspace(t->server.desktop_ptr));

    _rules_run(&t->zones);
    BS_TEST_VERIFY_TRUE(test_ptr, _win(&t->zones, w, true)->rule_ignore);
    BS_TEST_VERIFY_FALSE(test_ptr, _scroll_accepts(&t->zones, w));

    wlmtk_workspace_unmap_window(t->workspaces[1], w);
    wlmtk_window_destroy(w);
    _zones_test_destroy(t);
}

/* ------------------------------------------------------------------------- */
/** A zone rule on the other monitor follows that workspace's settings. */
void _wlmaker_zones_test_rule_zone_workspace(bs_test_t *test_ptr)
{
    _zones_test_t *t = _zones_test_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, t);
    t->rule.action = WZ_RULE_ZONE;
    t->rule.zone = 1;
    // B's second workspace: numbered 2 on B, while the current one is 1.
    static const struct wlmtk_tile_style tstyle = {};
    wlmtk_workspace_t *ws_ptr = wlmtk_workspace_create(
        t->server.wlr_output_layout_ptr, "B2", &tstyle);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, ws_ptr);
    wlmtk_desktop_add_workspace(t->server.desktop_ptr, ws_ptr);
    wlmtk_desktop_set_workspace_output(
        t->server.desktop_ptr, ws_ptr, &t->outputs[1]);
    // Automatic tiling only on workspace 1, where a zone rule yields to it.
    wz_scope scope = { .workspace = 1, .autotile = 1, .algo = -1 };
    t->zones.cfg.scopes = &scope;
    t->zones.cfg.nscopes = 1;

    wlmtk_fake_element_t *fe_ptr = wlmtk_fake_element_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fe_ptr);
    wlmtk_fake_element_set_dimensions(fe_ptr, 40, 30);
    wlmtk_window_t *w = wlmtk_test_window_create(&fe_ptr->element);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, w);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_window_set_app_id(w, "probe", NULL));
    wlmtk_workspace_map_window(ws_ptr, w);
    wlmtk_workspace_set_window_position(ws_ptr, w, 1100, 20);

    _rules_run(&t->zones);
    BS_TEST_VERIFY_EQ(test_ptr, 0, _win(&t->zones, w, true)->zone);

    wlmtk_workspace_unmap_window(ws_ptr, w);
    wlmtk_window_destroy(w);
    wlmtk_element_destroy(&fe_ptr->element);
    t->zones.cfg.scopes = NULL;
    t->zones.cfg.nscopes = 0;
    _zones_test_destroy(t);
}

#endif  // WLMAKER_HAVE_ZONES

/* == End of zones.c ======================================================= */
