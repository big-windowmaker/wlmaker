/* ========================================================================= */
/**
 * @file dock_launchers.c
 *
 * @copyright
 * Copyright (c) 2026 Big WindowMaker contributors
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

#include "dock_launchers.h"

#include <cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <stdio.h>
#include <unistd.h>
#define WLR_USE_UNSTABLE
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/edges.h>
#undef WLR_USE_UNSTABLE

#include "clip.h"
#include "config.h"
#include "drawer.h"
#include "toplevel_tracker.h"

/* == Declarations ========================================================= */

static bspl_array_t *_wlmaker_dock_launchers_shown(
    wlmaker_server_t *server_ptr,
    bspl_array_t *array_ptr);
static void _wlmaker_dock_app_count(wlmtk_window_t *window_ptr, void *ud_ptr);
static void _wlmaker_dock_app_hide(wlmtk_window_t *window_ptr, void *ud_ptr);
static void _wlmaker_dock_app_unhide(wlmtk_window_t *window_ptr, void *ud_ptr);
static void _wlmaker_dock_app_bring_here(
    wlmtk_window_t *window_ptr,
    void *ud_ptr);
static void _wlmaker_dock_app_collect_pid(
    wlmtk_window_t *window_ptr,
    void *ud_ptr);

/** Counts windows, and minimized ones. */
typedef struct {
    /** Windows. */
    size_t                    windows;
    /** Minimized windows. */
    size_t                    hidden;
} _wlmaker_dock_app_count_t;

/** Arguments for @ref _wlmaker_dock_app_bring_here. */
typedef struct {
    /** The current workspace. */
    wlmtk_workspace_t         *workspace_ptr;
    /** The last window brought here: Activated. */
    wlmtk_window_t            *last_window_ptr;
} _wlmaker_dock_app_bring_here_t;

/** Process IDs of an application's windows. */
typedef struct {
    /** The PIDs. */
    pid_t                     pids[32];
    /** Number of PIDs. */
    size_t                    n;
} _wlmaker_dock_app_pids_t;

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
bspl_array_t *wlmaker_dock_launchers_load(
    wlmaker_server_t *server_ptr,
    const char *section_ptr)
{
    bspl_dict_t *state_dict_ptr = wlmaker_state_load(
        server_ptr->files_ptr, server_ptr->state_fname_ptr);
    if (NULL == state_dict_ptr) return NULL;
    // wlmdock leaves out launchers without icon.
    bspl_array_t *array_ptr = _wlmaker_dock_launchers_shown(
        server_ptr, bspl_dict_get_array(
            bspl_dict_get_dict(state_dict_ptr, section_ptr), "Launchers"));
    bspl_dict_unref(state_dict_ptr);
    return array_ptr;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launchers_store(
    wlmaker_server_t *server_ptr,
    const char *section_ptr,
    bspl_array_t *array_ptr)
{
    bspl_dict_t *d = bspl_dict_create();
    bool rv = NULL != d &&
        bspl_dict_add(d, "Launchers", bspl_object_from_array(array_ptr)) &&
        wlmaker_state_store_section(server_ptr->files_ptr,
                                    server_ptr->state_fname_ptr,
                                    section_ptr, d);
    if (NULL != d) bspl_dict_unref(d);
    if (!rv) {
        bs_log(BS_WARNING, "Failed to store the launchers of '%s'",
               section_ptr);
        return false;
    }
    wlmaker_clip_launchers_changed(server_ptr);
    return true;
}

/* ------------------------------------------------------------------------- */
bspl_array_t *wlmaker_dock_launchers_with_defaults(
    bspl_array_t *array_ptr,
    bspl_array_t *defaults_ptr)
{
    static const char *keys[] = { "AppID", "CommandLine" };
    size_t len = NULL != array_ptr ? bspl_array_size(array_ptr) : 0;
    bspl_array_t *n = bspl_array_create();
    bool rv = NULL != n;
    for (size_t i = 0; rv && i < len; ++i) {
        rv = bspl_array_push_back(n, bspl_array_at(array_ptr, i));
    }
    for (size_t i = 0; rv && i < bspl_array_size(defaults_ptr); ++i) {
        bspl_object_t *o = bspl_array_at(defaults_ptr, i);
        bool found = false;
        for (size_t j = 0; !found && j < len; ++j) {
            bspl_dict_t *d = bspl_dict_from_object(bspl_array_at(array_ptr, j));
            for (size_t k = 0; !found && k < 2; ++k) {
                const char *a = wlmaker_dock_launcher_value(d, keys[k]);
                const char *b = wlmaker_dock_launcher_value(
                    bspl_dict_from_object(o), keys[k]);
                found = NULL != a && NULL != b && 0 == strcmp(a, b);
            }
        }
        if (!found) rv = bspl_array_push_back(n, o);
    }
    if (rv) return n;
    if (NULL != n) bspl_array_unref(n);
    return NULL;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launchers_restore(
    wlmaker_server_t *server_ptr,
    const char *section_ptr)
{
    bspl_dict_t *state_dict_ptr = wlmaker_state_load(
        server_ptr->files_ptr, server_ptr->state_fname_ptr);
    bspl_dict_t *defaults_dict_ptr = wlmaker_state_load_defaults(
        server_ptr->files_ptr, NULL);
    bspl_array_t *defaults_ptr = bspl_dict_get_array(
        bspl_dict_get_dict(defaults_dict_ptr, section_ptr), "Launchers");
    const wlmaker_clip_grid_t *grid_ptr = 0 == strcmp("Clip", section_ptr) ?
        wlmaker_clip_grid(server_ptr, NULL) : NULL;

    // A default's cell may be taken by now: It gets a free one, rather than
    // push the icon there away.
    bspl_array_t *free_ptr = bspl_array_create();
    bool rv = NULL != free_ptr && NULL != defaults_ptr;
    for (size_t i = 0; rv && i < bspl_array_size(defaults_ptr); ++i) {
        bspl_dict_t *d = bspl_dict_from_object(bspl_array_at(defaults_ptr, i));
        wlmaker_clip_cell_t cell;
        if (NULL != grid_ptr && wlmaker_dock_launcher_cell(d, &cell) &&
            SIZE_MAX != wlmaker_clip_grid_icon_at(grid_ptr, &cell, SIZE_MAX)) {
            d = wlmaker_dock_launcher_with_cell(d, NULL);
        } else if (NULL != d) {
            d = bspl_dict_ref(d);
        }
        rv = NULL != d &&
            bspl_array_push_back(free_ptr, bspl_object_from_dict(d));
        if (NULL != d) bspl_dict_unref(d);
    }

    // Without the state, the launchers are unknown: They must not be replaced.
    bspl_array_t *n = NULL;
    if (rv && NULL != state_dict_ptr) {
        n = wlmaker_dock_launchers_with_defaults(
            bspl_dict_get_array(
                bspl_dict_get_dict(state_dict_ptr, section_ptr), "Launchers"),
            free_ptr);
    }
    rv = NULL != n && wlmaker_dock_launchers_store(server_ptr, section_ptr, n);
    if (NULL != n) bspl_array_unref(n);
    if (NULL != free_ptr) bspl_array_unref(free_ptr);
    if (NULL != defaults_dict_ptr) bspl_dict_unref(defaults_dict_ptr);
    if (NULL != state_dict_ptr) bspl_dict_unref(state_dict_ptr);
    return rv;
}

/* ------------------------------------------------------------------------- */
/** Keeps the entries of `array_ptr` whose icon is found. NULL on error. */
static bspl_array_t *_wlmaker_dock_launchers_shown(
    wlmaker_server_t *server_ptr,
    bspl_array_t *array_ptr)
{
    bspl_array_t *shown_ptr = bspl_array_create();
    for (size_t i = 0;
         NULL != shown_ptr && NULL != array_ptr &&
             i < bspl_array_size(array_ptr);
         ++i) {
        bspl_object_t *o = bspl_array_at(array_ptr, i);
        bspl_dict_t *d = bspl_dict_from_object(o);
        if (NULL == d) continue;
        char *p = wlmaker_dock_launcher_icon_path(
            server_ptr->files_ptr, wlmaker_dock_launcher_value(d, "Icon"));
        if (NULL == p) continue;
        free(p);
        if (!bspl_array_push_back(shown_ptr, o)) {
            bspl_array_unref(shown_ptr);
            shown_ptr = NULL;
        }
    }
    return shown_ptr;
}

/* ------------------------------------------------------------------------- */
/** @return The index of drawer `id_ptr` in the Dock's `array_ptr`, or -1. */
static int _wlmaker_dock_launchers_drawer_index(
    bspl_array_t *array_ptr,
    const char *id_ptr)
{
    for (size_t i = 0; NULL != id_ptr && i < bspl_array_size(array_ptr); ++i) {
        bspl_dict_t *d = bspl_dict_from_object(bspl_array_at(array_ptr, i));
        const char *v = wlmaker_dock_launcher_value(d, "Id");
        if (wlmaker_drawer_is_entry(d) && NULL != v && 0 == strcmp(v, id_ptr)) {
            return i;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/** @return Whether `wlmdock` shows the entry: A dict, with its icon found. */
static bool _wlmaker_dock_launchers_is_shown(
    wlmaker_server_t *server_ptr,
    bspl_object_t *object_ptr)
{
    bspl_dict_t *d = bspl_dict_from_object(object_ptr);
    if (NULL == d) return false;
    char *p = wlmaker_dock_launcher_icon_path(
        server_ptr->files_ptr, wlmaker_dock_launcher_value(d, "Icon"));
    if (NULL == p) return false;
    free(p);
    return true;
}

/* ------------------------------------------------------------------------- */
/**
 * @return The index in the stored `array_ptr` of the entry shown at
 *     `shown_index` (those not shown are counted, not kept out); or the
 *     array's size, past the last one shown.
 */
static size_t _wlmaker_dock_launchers_stored_index(
    wlmaker_server_t *server_ptr,
    bspl_array_t *array_ptr,
    size_t shown_index)
{
    size_t n = NULL != array_ptr ? bspl_array_size(array_ptr) : 0;
    size_t shown = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!_wlmaker_dock_launchers_is_shown(
                server_ptr, bspl_array_at(array_ptr, i))) continue;
        if (shown == shown_index) return i;
        ++shown;
    }
    return n;
}

/* ------------------------------------------------------------------------- */
/**
 * Loads the `Launchers` of column `column` as stored: Also those `wlmdock`
 * does not show (eg. their icon is missing for now). Edits keep them.
 */
static bspl_array_t *_wlmaker_dock_launchers_load_stored(
    wlmaker_server_t *server_ptr,
    int column)
{
    bspl_dict_t *state_dict_ptr = wlmaker_state_load(
        server_ptr->files_ptr, server_ptr->state_fname_ptr);
    if (NULL == state_dict_ptr) return NULL;
    bspl_array_t *a = bspl_dict_get_array(
        bspl_dict_get_dict(state_dict_ptr,
                           WLMAKER_COLUMN_CLIP == column ? "Clip" : "Dock"),
        "Launchers");
    if (WLMAKER_COLUMN_CLIP != column && WLMAKER_COLUMN_DOCK != column) {
        wlmaker_drawer_t *drawer_ptr = wlmaker_clip_drawer(server_ptr, column);
        int i = NULL != drawer_ptr ? _wlmaker_dock_launchers_drawer_index(
            a, wlmaker_drawer_id(drawer_ptr)) : -1;
        if (0 > i) {
            bspl_dict_unref(state_dict_ptr);
            return NULL;
        }
        a = bspl_dict_get_array(
            bspl_dict_from_object(bspl_array_at(a, i)), "Launchers");
    }
    // None yet: An empty array, to add to.
    a = NULL != a ? bspl_array_ref(a) : bspl_array_create();
    bspl_dict_unref(state_dict_ptr);
    return a;
}

/* ------------------------------------------------------------------------- */
bspl_array_t *wlmaker_dock_launchers_load_column(
    wlmaker_server_t *server_ptr,
    int column)
{
    if (WLMAKER_COLUMN_CLIP == column) {
        return wlmaker_dock_launchers_load(server_ptr, "Clip");
    }
    bspl_array_t *dock_ptr = wlmaker_dock_launchers_load(server_ptr, "Dock");
    if (WLMAKER_COLUMN_DOCK == column || NULL == dock_ptr) return dock_ptr;
    wlmaker_drawer_t *drawer_ptr = wlmaker_clip_drawer(server_ptr, column);
    int i = NULL != drawer_ptr ? _wlmaker_dock_launchers_drawer_index(
        dock_ptr, wlmaker_drawer_id(drawer_ptr)) : -1;
    bspl_array_t *a = NULL;
    if (0 <= i) {
        a = _wlmaker_dock_launchers_shown(
            server_ptr, bspl_dict_get_array(
                bspl_dict_from_object(bspl_array_at(dock_ptr, i)),
                "Launchers"));
    }
    bspl_array_unref(dock_ptr);
    return a;
}

/* ------------------------------------------------------------------------- */
/** A copy of `array_ptr` without `index`, or with `entry_ptr` at `index`. */
static bspl_array_t *_wlmaker_dock_launchers_edited(
    bspl_array_t *array_ptr,
    size_t index,
    bspl_object_t *entry_ptr)
{
    bspl_array_t *n = bspl_array_create();
    size_t len = NULL != array_ptr ? bspl_array_size(array_ptr) : 0;
    bool rv = NULL != n;
    for (size_t i = 0; rv && i <= len; ++i) {
        if (NULL != entry_ptr && i == BS_MIN(index, len)) {
            rv = bspl_array_push_back(n, entry_ptr);
        }
        if (rv && i < len && (NULL != entry_ptr || i != index)) {
            rv = bspl_array_push_back(n, bspl_array_at(array_ptr, i));
        }
    }
    if (!rv && NULL != n) {
        bspl_array_unref(n);
        n = NULL;
    }
    return n;
}

/* ------------------------------------------------------------------------- */
/**
 * Puts the arrays of the columns into the state: `dock_ptr` as the Dock's
 * launchers, with the `Launchers` of drawers `ids` replaced by `arrays`.
 */
static bool _wlmaker_dock_launchers_store_dock(
    wlmaker_server_t *server_ptr,
    bspl_array_t *dock_ptr,
    const char *ids[2],
    bspl_array_t *arrays[2])
{
    bspl_array_t *d = bspl_array_create();
    bool rv = NULL != d;
    for (size_t i = 0; rv && i < bspl_array_size(dock_ptr); ++i) {
        bspl_object_t *o = bspl_array_at(dock_ptr, i);
        bspl_dict_t *e = bspl_dict_from_object(o);
        const char *v = wlmaker_dock_launcher_value(e, "Id");
        bspl_dict_t *replaced_ptr = NULL;
        for (int k = 0; k < 2; ++k) {
            if (NULL == ids[k] || NULL == v || !wlmaker_drawer_is_entry(e) ||
                0 != strcmp(ids[k], v)) continue;
            replaced_ptr = wlmaker_drawer_dict_with(
                e, "Launchers", bspl_object_from_array(arrays[k]));
        }
        rv = bspl_array_push_back(
            d, NULL != replaced_ptr ? bspl_object_from_dict(replaced_ptr) : o);
        if (NULL != replaced_ptr) bspl_dict_unref(replaced_ptr);
    }
    if (rv) rv = wlmaker_dock_launchers_store(server_ptr, "Dock", d);
    if (NULL != d) bspl_array_unref(d);
    return rv;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launchers_move(
    wlmaker_server_t *server_ptr,
    int from_column,
    size_t from_index,
    int to_column,
    size_t to_index)
{
    return wlmaker_dock_launchers_move_cell(
        server_ptr, from_column, from_index, to_column, to_index, NULL);
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launcher_cell(
    bspl_dict_t *dict_ptr,
    wlmaker_clip_cell_t *cell_ptr)
{
    return wlmaker_clip_cell_parse(
        wlmaker_dock_launcher_value(dict_ptr, "Cell"), cell_ptr);
}

/* ------------------------------------------------------------------------- */
bspl_dict_t *wlmaker_dock_launcher_with_cell(
    bspl_dict_t *dict_ptr,
    const wlmaker_clip_cell_t *cell_ptr)
{
    if (NULL == cell_ptr) {
        return wlmaker_drawer_dict_with(dict_ptr, "Cell", NULL);
    }
    char buf[32];
    wlmaker_clip_cell_format(cell_ptr, buf, sizeof(buf));
    bspl_string_t *s_ptr = bspl_string_create(buf);
    if (NULL == s_ptr) return NULL;
    bspl_dict_t *d = wlmaker_drawer_dict_with(
        dict_ptr, "Cell", bspl_object_from_string(s_ptr));
    bspl_string_unref(s_ptr);
    return d;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launchers_set_cells(
    wlmaker_server_t *server_ptr,
    const wlmaker_clip_cell_t *cells_ptr,
    const bool *set_ptr,
    size_t n)
{
    bspl_array_t *a = _wlmaker_dock_launchers_load_stored(
        server_ptr, WLMAKER_COLUMN_CLIP);
    if (NULL == a) return false;
    bspl_array_t *new_ptr = bspl_array_create();
    bool rv = NULL != new_ptr, changed = false;
    size_t shown = 0;
    for (size_t i = 0; rv && i < bspl_array_size(a); ++i) {
        bspl_object_t *o = bspl_array_at(a, i);
        // Those not shown (eg. an icon missing for now) keep their cell.
        if (!_wlmaker_dock_launchers_is_shown(server_ptr, o) || shown >= n) {
            rv = bspl_array_push_back(new_ptr, o);
            continue;
        }
        bool set = NULL == set_ptr || set_ptr[shown];
        const wlmaker_clip_cell_t *c_ptr = &cells_ptr[shown++];
        if (!set) {
            rv = bspl_array_push_back(new_ptr, o);
            continue;
        }
        wlmaker_clip_cell_t old;
        bspl_dict_t *d = bspl_dict_from_object(o);
        if (wlmaker_dock_launcher_cell(d, &old) &&
            old.lane == c_ptr->lane && old.slot == c_ptr->slot) {
            rv = bspl_array_push_back(new_ptr, o);
            continue;
        }
        bspl_dict_t *with_ptr = wlmaker_dock_launcher_with_cell(d, c_ptr);
        rv = NULL != with_ptr &&
            bspl_array_push_back(new_ptr, bspl_object_from_dict(with_ptr));
        if (NULL != with_ptr) bspl_dict_unref(with_ptr);
        changed = true;
    }
    if (rv && changed) {
        rv = wlmaker_dock_launchers_store(server_ptr, "Clip", new_ptr);
    }
    if (NULL != new_ptr) bspl_array_unref(new_ptr);
    bspl_array_unref(a);
    return rv;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launchers_move_cell(
    wlmaker_server_t *server_ptr,
    int from_column,
    size_t from_index,
    int to_column,
    size_t to_index,
    const wlmaker_clip_cell_t *cell_ptr)
{
    bspl_array_t *from_ptr = _wlmaker_dock_launchers_load_stored(
        server_ptr, from_column);
    bspl_array_t *to_ptr = from_column == to_column ? NULL :
        _wlmaker_dock_launchers_load_stored(server_ptr, to_column);
    bspl_array_t *new_from = NULL, *new_to = NULL, *dock_ptr = NULL;
    bspl_dict_t *moved_dict_ptr = NULL;
    size_t from_stored = _wlmaker_dock_launchers_stored_index(
        server_ptr, from_ptr, from_index);
    bool rv = NULL != from_ptr && from_stored < bspl_array_size(from_ptr) &&
        (from_column == to_column || NULL != to_ptr);
    if (!rv) goto done;
    bspl_object_t *moved_ptr = bspl_array_at(from_ptr, from_stored);
    // Its cell on the Clip's grid: The new one there, none elsewhere.
    moved_dict_ptr = wlmaker_dock_launcher_with_cell(
        bspl_dict_from_object(moved_ptr),
        WLMAKER_COLUMN_CLIP == to_column ? cell_ptr : NULL);
    if (NULL == moved_dict_ptr) {
        rv = false;
        goto done;
    }
    moved_ptr = bspl_object_from_dict(moved_dict_ptr);

    bspl_array_t *without_ptr = _wlmaker_dock_launchers_edited(
        from_ptr, from_stored, NULL);
    if (from_column == to_column) {
        new_from = NULL != without_ptr ? _wlmaker_dock_launchers_edited(
            without_ptr,
            _wlmaker_dock_launchers_stored_index(
                server_ptr, without_ptr, to_index),
            moved_ptr) : NULL;
        if (NULL != without_ptr) bspl_array_unref(without_ptr);
    } else {
        new_from = without_ptr;
        new_to = _wlmaker_dock_launchers_edited(
            to_ptr,
            _wlmaker_dock_launchers_stored_index(server_ptr, to_ptr, to_index),
            moved_ptr);
    }
    rv = NULL != new_from && (from_column == to_column || NULL != new_to);
    if (!rv) goto done;

    // The dock-apps among the launchers stay after the same launchers.
    wlmaker_clip_launcher_inserted(server_ptr, from_column, from_index, true);
    wlmaker_clip_launcher_inserted(server_ptr, to_column, to_index, false);

    // The Clip's are separate; the Dock's and the drawers' go together.
    bspl_array_t *dock_new_ptr = NULL;
    const char *ids[2] = { NULL, NULL };
    bspl_array_t *arrays[2] = { new_from, new_to };
    int columns[2] = { from_column, to_column };
    for (int k = 0; k < 2; ++k) {
        if (1 == k && from_column == to_column) break;
        if (WLMAKER_COLUMN_CLIP == columns[k]) {
            rv = rv && wlmaker_dock_launchers_store(server_ptr, "Clip",
                                                    arrays[k]);
        } else if (WLMAKER_COLUMN_DOCK == columns[k]) {
            dock_new_ptr = arrays[k];
        } else {
            wlmaker_drawer_t *d_ptr = wlmaker_clip_drawer(server_ptr, columns[k]);
            ids[k] = NULL != d_ptr ? wlmaker_drawer_id(d_ptr) : NULL;
        }
    }
    if (rv && (NULL != dock_new_ptr || NULL != ids[0] || NULL != ids[1])) {
        dock_ptr = NULL != dock_new_ptr ? bspl_array_ref(dock_new_ptr) :
            _wlmaker_dock_launchers_load_stored(server_ptr, WLMAKER_COLUMN_DOCK);
        rv = NULL != dock_ptr &&
            _wlmaker_dock_launchers_store_dock(server_ptr, dock_ptr, ids, arrays);
    }

done:
    if (NULL != moved_dict_ptr) bspl_dict_unref(moved_dict_ptr);
    if (NULL != dock_ptr) bspl_array_unref(dock_ptr);
    if (NULL != new_to) bspl_array_unref(new_to);
    if (NULL != new_from) bspl_array_unref(new_from);
    if (NULL != to_ptr) bspl_array_unref(to_ptr);
    if (NULL != from_ptr) bspl_array_unref(from_ptr);
    return rv;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launchers_edit(
    wlmaker_server_t *server_ptr,
    int column,
    size_t index,
    bspl_dict_t *entry_ptr)
{
    bspl_array_t *a = _wlmaker_dock_launchers_load_stored(server_ptr, column);
    if (NULL == a) return false;
    size_t stored = _wlmaker_dock_launchers_stored_index(server_ptr, a, index);
    if (NULL == entry_ptr && stored >= bspl_array_size(a)) {
        bspl_array_unref(a);
        return false;
    }
    bspl_array_t *n = _wlmaker_dock_launchers_edited(
        a, stored,
        NULL != entry_ptr ? bspl_object_from_dict(entry_ptr) : NULL);
    bspl_array_unref(a);
    if (NULL == n) return false;
    // The dock-apps among the launchers stay after the same launchers.
    wlmaker_clip_launcher_inserted(server_ptr, column, index, NULL == entry_ptr);
    bool rv;
    if (WLMAKER_COLUMN_CLIP == column) {
        rv = wlmaker_dock_launchers_store(server_ptr, "Clip", n);
    } else if (WLMAKER_COLUMN_DOCK == column) {
        rv = wlmaker_dock_launchers_store(server_ptr, "Dock", n);
    } else {
        wlmaker_drawer_t *d_ptr = wlmaker_clip_drawer(server_ptr, column);
        const char *ids[2] = { NULL != d_ptr ? wlmaker_drawer_id(d_ptr) : NULL,
                               NULL };
        bspl_array_t *arrays[2] = { n, NULL };
        bspl_array_t *dock_ptr = _wlmaker_dock_launchers_load_stored(
            server_ptr, WLMAKER_COLUMN_DOCK);
        rv = NULL != dock_ptr && NULL != ids[0] &&
            _wlmaker_dock_launchers_store_dock(server_ptr, dock_ptr, ids, arrays);
        if (NULL != dock_ptr) bspl_array_unref(dock_ptr);
    }
    bspl_array_unref(n);
    return rv;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launchers_replace_drawer(
    wlmaker_server_t *server_ptr,
    const char *id_ptr,
    bspl_dict_t *entry_ptr)
{
    bspl_array_t *dock_ptr = _wlmaker_dock_launchers_load_stored(
        server_ptr, WLMAKER_COLUMN_DOCK);
    if (NULL == dock_ptr) return false;
    int i = _wlmaker_dock_launchers_drawer_index(dock_ptr, id_ptr);
    bool rv = false;
    if (0 <= i) {
        bspl_array_t *a = _wlmaker_dock_launchers_edited(dock_ptr, i, NULL);
        bspl_array_t *b = NULL != a ? _wlmaker_dock_launchers_edited(
            a, i, bspl_object_from_dict(entry_ptr)) : NULL;
        if (NULL != b) rv = wlmaker_dock_launchers_store(server_ptr, "Dock", b);
        if (NULL != b) bspl_array_unref(b);
        if (NULL != a) bspl_array_unref(a);
    }
    bspl_array_unref(dock_ptr);
    return rv;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launchers_set_drawer_flag(
    wlmaker_server_t *server_ptr,
    const char *id_ptr,
    const char *key_ptr,
    bool value)
{
    bspl_array_t *dock_ptr = _wlmaker_dock_launchers_load_stored(
        server_ptr, WLMAKER_COLUMN_DOCK);
    if (NULL == dock_ptr) return false;
    int i = _wlmaker_dock_launchers_drawer_index(dock_ptr, id_ptr);
    bool rv = false;
    if (0 <= i) {
        bspl_string_t *v = bspl_string_create(value ? "Yes" : "No");
        bspl_dict_t *n = NULL != v ? wlmaker_drawer_dict_with(
            bspl_dict_from_object(bspl_array_at(dock_ptr, i)), key_ptr,
            bspl_object_from_string(v)) : NULL;
        if (NULL != n) {
            rv = wlmaker_dock_launchers_replace_drawer(server_ptr, id_ptr, n);
            bspl_dict_unref(n);
        }
        if (NULL != v) bspl_string_unref(v);
    }
    bspl_array_unref(dock_ptr);
    return rv;
}

/* ------------------------------------------------------------------------- */
char *wlmaker_dock_launcher_command_script(
    const char *template_ptr,
    char placeholder)
{
    bs_dynbuf_t d = {};
    if (NULL == template_ptr || !bs_dynbuf_init(&d, 256, SIZE_MAX)) return NULL;
    bool rv = true;
    for (const char *c = template_ptr; rv && '\0' != *c; ++c) {
        if ('%' == c[0] && '%' == c[1]) {
            rv = bs_dynbuf_append_char(&d, '%');
            ++c;
        } else if ('%' == c[0] && placeholder == c[1]) {
            rv = bs_dynbuf_append(&d, "\"$@\"", 4);
            ++c;
        } else {
            rv = bs_dynbuf_append_char(&d, *c);
        }
    }
    char *script_ptr = NULL;
    if (rv && bs_dynbuf_append_char(&d, '\0')) {
        script_ptr = logged_strdup(d.data_ptr);
    }
    bs_dynbuf_fini(&d);
    return script_ptr;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launcher_run_command(
    wlmaker_server_t *server_ptr,
    const char *template_ptr,
    char placeholder,
    const char **args_ptr,
    size_t args)
{
    if (NULL == template_ptr || '\0' == *template_ptr) return false;
    char *script_ptr = wlmaker_dock_launcher_command_script(
        template_ptr, placeholder);
    const char **argv = logged_calloc(args + 5, sizeof(char*));
    if (NULL == script_ptr || NULL == argv) {
        if (NULL != argv) free(argv);
        if (NULL != script_ptr) free(script_ptr);
        return false;
    }
    argv[0] = "/bin/sh";
    argv[1] = "-c";
    argv[2] = script_ptr;
    argv[3] = "sh";
    for (size_t i = 0; i < args; ++i) argv[4 + i] = args_ptr[i];
    bs_log(BS_INFO, "Running \"%s\" with %zu argument(s).", script_ptr, args);
    bs_subprocess_t *sp_ptr = bs_subprocess_create(argv[0], argv, NULL);
    bool rv = NULL != sp_ptr;
    if (rv) {
        wlm_util_subprocess_monitor_run(server_ptr->monitor_ptr, sp_ptr);
    }
    free(argv);
    free(script_ptr);
    return rv;
}

/** State of reading a file descriptor. */
typedef struct {
    /** File descriptor read from. */
    int                       fd;
    /** Event source of the file descriptor. */
    struct wl_event_source    *fd_source_ptr;
    /** Time-out. */
    struct wl_event_source    *timer_ptr;
    /** Data read so far. */
    bs_dynbuf_t               dynbuf;
    /** Called once done. */
    wlmaker_dock_launchers_text_callback_t callback;
    /** Argument to the callback. */
    void                      *ud_ptr;
} _wlmaker_dock_launchers_read_t;

/* ------------------------------------------------------------------------- */
/** Ends reading: Calls back with the text (or NULL), frees all. */
static void _wlmaker_dock_launchers_read_done(
    _wlmaker_dock_launchers_read_t *r_ptr,
    bool success)
{
    const char *text_ptr = NULL;
    if (success && bs_dynbuf_append_char(&r_ptr->dynbuf, '\0')) {
        text_ptr = r_ptr->dynbuf.data_ptr;
    }
    r_ptr->callback(r_ptr->ud_ptr, text_ptr);
    if (NULL != r_ptr->fd_source_ptr) wl_event_source_remove(r_ptr->fd_source_ptr);
    if (NULL != r_ptr->timer_ptr) wl_event_source_remove(r_ptr->timer_ptr);
    close(r_ptr->fd);
    bs_dynbuf_fini(&r_ptr->dynbuf);
    free(r_ptr);
}

/* ------------------------------------------------------------------------- */
/** Reads what is there. */
static int _wlmaker_dock_launchers_handle_readable(
    int fd,
    __UNUSED__ uint32_t mask,
    void *data_ptr)
{
    _wlmaker_dock_launchers_read_t *r_ptr = data_ptr;
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (0 < n) {
            if (!bs_dynbuf_append(&r_ptr->dynbuf, buf, n)) {
                _wlmaker_dock_launchers_read_done(r_ptr, false);
                return 0;
            }
            continue;
        }
        if (0 == n) {
            _wlmaker_dock_launchers_read_done(r_ptr, true);
        } else if (EAGAIN != errno && EINTR != errno) {
            _wlmaker_dock_launchers_read_done(r_ptr, false);
        }
        return 0;
    }
}

/* ------------------------------------------------------------------------- */
/** Gives up reading. */
static int _wlmaker_dock_launchers_handle_read_timer(void *data_ptr)
{
    bs_log(BS_WARNING, "Timed out reading data from a client.");
    _wlmaker_dock_launchers_read_done(data_ptr, false);
    return 0;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launchers_read_fd(
    wlmaker_server_t *server_ptr,
    int fd,
    wlmaker_dock_launchers_text_callback_t callback,
    void *ud_ptr)
{
    _wlmaker_dock_launchers_read_t *r_ptr = logged_calloc(1, sizeof(*r_ptr));
    if (NULL == r_ptr) {
        close(fd);
        return false;
    }
    r_ptr->fd = fd;
    r_ptr->callback = callback;
    r_ptr->ud_ptr = ud_ptr;
    struct wl_event_loop *loop_ptr = wl_display_get_event_loop(
        server_ptr->wl_display_ptr);
    int flags = fcntl(fd, F_GETFL);
    if (0 > flags || 0 > fcntl(fd, F_SETFL, flags | O_NONBLOCK) ||
        !bs_dynbuf_init(&r_ptr->dynbuf, 4096, 1 << 20)) {
        close(fd);
        free(r_ptr);
        return false;
    }
    r_ptr->fd_source_ptr = wl_event_loop_add_fd(
        loop_ptr, fd, WL_EVENT_READABLE,
        _wlmaker_dock_launchers_handle_readable, r_ptr);
    r_ptr->timer_ptr = wl_event_loop_add_timer(
        loop_ptr, _wlmaker_dock_launchers_handle_read_timer, r_ptr);
    if (NULL == r_ptr->fd_source_ptr || NULL == r_ptr->timer_ptr) {
        if (NULL != r_ptr->fd_source_ptr) {
            wl_event_source_remove(r_ptr->fd_source_ptr);
        }
        if (NULL != r_ptr->timer_ptr) wl_event_source_remove(r_ptr->timer_ptr);
        close(fd);
        bs_dynbuf_fini(&r_ptr->dynbuf);
        free(r_ptr);
        return false;
    }
    wl_event_source_timer_update(r_ptr->timer_ptr, 5000);
    return true;
}

/** Argument for @ref _wlmaker_dock_launchers_pasted. */
typedef struct {
    /** Back-link. */
    wlmaker_server_t          *server_ptr;
    /** The `PasteCommand`. */
    char                      *command_ptr;
} _wlmaker_dock_launchers_paste_t;

/* ------------------------------------------------------------------------- */
/** The selection was read: Runs the `PasteCommand` with it. */
static void _wlmaker_dock_launchers_pasted(void *ud_ptr, const char *text_ptr)
{
    _wlmaker_dock_launchers_paste_t *p_ptr = ud_ptr;
    if (NULL != text_ptr && '\0' != *text_ptr) {
        const char *args[1] = { text_ptr };
        wlmaker_dock_launcher_run_command(
            p_ptr->server_ptr, p_ptr->command_ptr, 's', args, 1);
    }
    free(p_ptr->command_ptr);
    free(p_ptr);
}

/* ------------------------------------------------------------------------- */
/** @return The text MIME type offered in `mime_types_ptr`, or NULL. */
static const char *_wlmaker_dock_launchers_text_mime(
    struct wl_array *mime_types_ptr)
{
    static const char *preferred[] = {
        "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT",
        "STRING", NULL };
    for (const char **p = preferred; NULL != *p; ++p) {
        char **t_ptr;
        wl_array_for_each(t_ptr, mime_types_ptr) {
            if (0 == strcmp(*t_ptr, *p)) return *t_ptr;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launchers_paste_command(
    wlmaker_server_t *server_ptr,
    bspl_dict_t *dict_ptr)
{
    const char *cmd_ptr = wlmaker_dock_launcher_value(dict_ptr, "PasteCommand");
    if (NULL == cmd_ptr || '\0' == *cmd_ptr) return false;
    struct wlr_seat *seat_ptr = server_ptr->wlr_seat_ptr;
    if (NULL == seat_ptr) return true;

    // Window Maker reads the PRIMARY selection. Else, the clipboard.
    struct wlr_primary_selection_source *p_ptr =
        seat_ptr->primary_selection_source;
    struct wlr_data_source *c_ptr = seat_ptr->selection_source;
    const char *mime_ptr = NULL;
    if (NULL != p_ptr) mime_ptr = _wlmaker_dock_launchers_text_mime(
        &p_ptr->mime_types);
    if (NULL == mime_ptr) {
        p_ptr = NULL;
        if (NULL != c_ptr) mime_ptr = _wlmaker_dock_launchers_text_mime(
            &c_ptr->mime_types);
    }
    if (NULL == mime_ptr) {
        bs_log(BS_INFO, "PasteCommand: No text selected.");
        return true;
    }

    int fds[2];
    if (0 != pipe(fds)) {
        bs_log(BS_WARNING | BS_ERRNO, "Failed pipe()");
        return true;
    }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    _wlmaker_dock_launchers_paste_t *arg_ptr = logged_calloc(1, sizeof(*arg_ptr));
    if (NULL != arg_ptr) {
        arg_ptr->server_ptr = server_ptr;
        arg_ptr->command_ptr = logged_strdup(cmd_ptr);
    }
    if (NULL == arg_ptr || NULL == arg_ptr->command_ptr) {
        if (NULL != arg_ptr) free(arg_ptr);
        close(fds[0]);
        close(fds[1]);
        return true;
    }
    if (NULL != p_ptr) {
        wlr_primary_selection_source_send(p_ptr, mime_ptr, fds[1]);
    } else {
        wlr_data_source_send(c_ptr, mime_ptr, fds[1]);
    }
    // The source closes its copy; ours goes now.
    if (!wlmaker_dock_launchers_read_fd(server_ptr, fds[0],
                                        _wlmaker_dock_launchers_pasted,
                                        arg_ptr)) {
        free(arg_ptr->command_ptr);
        free(arg_ptr);
    }
    return true;
}

/* ------------------------------------------------------------------------- */
const char *wlmaker_dock_launcher_value(
    bspl_dict_t *dict_ptr,
    const char *key_ptr)
{
    if (NULL == dict_ptr) return NULL;
    return bspl_dict_get_string_value(dict_ptr, key_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_launcher_flag(
    bspl_dict_t *dict_ptr,
    const char *key_ptr)
{
    const char *v = wlmaker_dock_launcher_value(dict_ptr, key_ptr);
    if (NULL == v) return false;
    return 0 == strcasecmp(v, "Yes") || 0 == strcasecmp(v, "True") ||
        0 == strcasecmp(v, "On") || 0 == strcmp(v, "1");
}

/* ------------------------------------------------------------------------- */
char *wlmaker_dock_launcher_balloon_text(bspl_dict_t *dict_ptr)
{
    const char *app_id_ptr = wlmaker_dock_launcher_value(dict_ptr, "AppID");
    const char *cmd_ptr = wlmaker_dock_launcher_value(dict_ptr, "CommandLine");
    if (NULL != app_id_ptr && '\0' != *app_id_ptr) {
        if (NULL == cmd_ptr || '\0' == *cmd_ptr) return logged_strdup(app_id_ptr);
        return bs_strdupf("%s\n(%s)", app_id_ptr, cmd_ptr);
    }
    if (NULL == cmd_ptr || '\0' == *cmd_ptr) return NULL;

    // The program: The first word, without its path.
    size_t len = strcspn(cmd_ptr, " \t");
    const char *name_ptr = cmd_ptr;
    for (size_t i = 0; i < len; ++i) {
        if ('/' == cmd_ptr[i]) name_ptr = &cmd_ptr[i + 1];
    }
    int name_len = (int)(cmd_ptr + len - name_ptr);
    if (0 >= name_len) return logged_strdup(cmd_ptr);
    return bs_strdupf("%.*s\n(%s)", name_len, name_ptr, cmd_ptr);
}

/* ------------------------------------------------------------------------- */
char *wlmaker_dock_launcher_icon_path(
    wlm_util_files_t *files_ptr,
    const char *icon_ptr)
{
    if (NULL == icon_ptr || '\0' == *icon_ptr) return NULL;
    char *path_ptr = NULL;
    if ('/' == icon_ptr[0] || '~' == icon_ptr[0]) {
        path_ptr = bs_file_resolve_path(icon_ptr, NULL);
    } else {
        char *p = bs_strdupf("icons/%s", icon_ptr);
        if (NULL != p && NULL != files_ptr) {
            path_ptr = wlm_util_files_xdg_data_find(files_ptr, p, S_IFREG);
        }
        if (NULL != p) free(p);
// The source tree is a last resort for running from the build directory;
// an installed package (WLMAKER_INSTALLED_ONLY) must not look there: the
// path is the builder's, e.g. a /tmp directory anyone could create.
#if defined(WLMAKER_SOURCE_DIR) && !defined(WLMAKER_INSTALLED_ONLY)
        if (NULL == path_ptr) {
            path_ptr = bs_strdupf(
                WLMAKER_SOURCE_DIR "/share/wlmaker/icons/%s", icon_ptr);
        }
#endif
    }
    if (NULL != path_ptr && !bs_file_realpath_is(path_ptr, S_IFREG)) {
        free(path_ptr);
        path_ptr = NULL;
    }
    return path_ptr;
}

/* ------------------------------------------------------------------------- */
struct wlr_buffer *wlmaker_dock_tile_buffer(
    const struct wlmtk_tile_style *style_ptr,
    const char *image_path_ptr,
    struct wlr_buffer *image_ptr)
{
    int size = style_ptr->size;
    struct wlr_buffer *wlr_buffer_ptr = bs_gfxbuf_create_wlr_buffer(
        size, size);
    if (NULL == wlr_buffer_ptr) return NULL;
    cairo_t *cairo_ptr = cairo_create_from_wlr_buffer(wlr_buffer_ptr);
    if (NULL == cairo_ptr) {
        wlr_buffer_drop(wlr_buffer_ptr);
        return NULL;
    }
    wlmaker_primitives_cairo_fill(cairo_ptr, &style_ptr->fill);
    wlmaker_primitives_draw_bezel(cairo_ptr, style_ptr->bezel_width, true);

    cairo_surface_t *s_ptr = NULL;
    void *data_ptr = NULL;
    if (NULL != image_path_ptr) {
        s_ptr = cairo_image_surface_create_from_png(image_path_ptr);
    } else if (NULL != image_ptr) {
        uint32_t format;
        size_t stride;
        if (wlr_buffer_begin_data_ptr_access(
                image_ptr, WLR_BUFFER_DATA_PTR_ACCESS_READ,
                &data_ptr, &format, &stride)) {
            s_ptr = cairo_image_surface_create_for_data(
                data_ptr, CAIRO_FORMAT_ARGB32,
                image_ptr->width, image_ptr->height, stride);
        } else {
            data_ptr = NULL;
        }
    }
    if (NULL != s_ptr && CAIRO_STATUS_SUCCESS == cairo_surface_status(s_ptr)) {
        int w = cairo_image_surface_get_width(s_ptr);
        int h = cairo_image_surface_get_height(s_ptr);
        int content = style_ptr->content_size;
        if (0 < w && 0 < h) {
            double scale = BS_MIN((double)content / w, (double)content / h);
            // Images from a buffer (eg. a dock-app) are shown as they are.
            if (NULL != image_ptr && NULL == image_path_ptr) scale = 1.0;
            cairo_save(cairo_ptr);
            cairo_translate(cairo_ptr,
                            (size - w * scale) / 2.0,
                            (size - h * scale) / 2.0);
            cairo_scale(cairo_ptr, scale, scale);
            cairo_set_source_surface(cairo_ptr, s_ptr, 0, 0);
            cairo_paint(cairo_ptr);
            cairo_restore(cairo_ptr);
        }
    }
    if (NULL != s_ptr) cairo_surface_destroy(s_ptr);
    if (NULL != data_ptr) wlr_buffer_end_data_ptr_access(image_ptr);
    cairo_destroy(cairo_ptr);
    return wlr_buffer_ptr;
}

/* ------------------------------------------------------------------------- */
int wlmaker_dock_tile_index_at(
    wlmaker_dock_place_t place,
    int width,
    int height,
    double x,
    double y,
    int pitch)
{
    if (0 >= pitch || x < 0 || y < 0 || x >= width || y >= height) return -1;
    double d;
    if (wlmaker_dock_place_vertical(place)) {
        d = (WLR_EDGE_BOTTOM == place.anchor) ? height - y : y;
    } else {
        d = (WLR_EDGE_RIGHT == place.anchor) ? width - x : x;
    }
    if (0 > d) return -1;
    return (int)(d / pitch);
}

/* ------------------------------------------------------------------------- */
size_t wlmaker_dock_app_windows(
    wlmaker_server_t *server_ptr,
    const char *app_id_ptr,
    size_t *hidden_ptr)
{
    _wlmaker_dock_app_count_t count = {};
    wlmaker_toplevel_tracker_for_each_app_window(
        server_ptr->toplevel_tracker_ptr, app_id_ptr,
        _wlmaker_dock_app_count, &count);
    if (NULL != hidden_ptr) *hidden_ptr = count.hidden;
    return count.windows;
}

/* ------------------------------------------------------------------------- */
void wlmaker_dock_app_hide(
    wlmaker_server_t *server_ptr,
    const char *app_id_ptr)
{
    wlmaker_toplevel_tracker_for_each_app_window(
        server_ptr->toplevel_tracker_ptr, app_id_ptr,
        _wlmaker_dock_app_hide, NULL);
}

/* ------------------------------------------------------------------------- */
void wlmaker_dock_app_unhide(
    wlmaker_server_t *server_ptr,
    const char *app_id_ptr)
{
    wlmaker_toplevel_tracker_for_each_app_window(
        server_ptr->toplevel_tracker_ptr, app_id_ptr,
        _wlmaker_dock_app_unhide, NULL);
}

/* ------------------------------------------------------------------------- */
void wlmaker_dock_app_bring_here(
    wlmaker_server_t *server_ptr,
    const char *app_id_ptr)
{
    _wlmaker_dock_app_bring_here_t arg = {
        .workspace_ptr = wlmtk_desktop_get_current_workspace(
            server_ptr->desktop_ptr) };
    if (NULL == arg.workspace_ptr) return;
    wlmaker_toplevel_tracker_for_each_app_window(
        server_ptr->toplevel_tracker_ptr, app_id_ptr,
        _wlmaker_dock_app_bring_here, &arg);
    if (NULL != arg.last_window_ptr) {
        wlmtk_workspace_activate_window(arg.workspace_ptr,
                                        arg.last_window_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** Finds a window, preferably on the current workspace. */
static void _wlmaker_dock_app_pick(wlmtk_window_t *window_ptr, void *ud_ptr)
{
    wlmtk_window_t **picked_ptr_ptr = ud_ptr;
    if (NULL == *picked_ptr_ptr) *picked_ptr_ptr = window_ptr;
    wlmtk_workspace_t *w_ptr = wlmtk_window_get_workspace(window_ptr);
    if (NULL != w_ptr && wlmtk_workspace_enabled(w_ptr)) {
        *picked_ptr_ptr = window_ptr;
    }
}

/* ------------------------------------------------------------------------- */
void wlmaker_dock_app_activate(
    wlmaker_server_t *server_ptr,
    const char *app_id_ptr)
{
    wlmaker_dock_app_unhide(server_ptr, app_id_ptr);
    wlmtk_window_t *window_ptr = NULL;
    wlmaker_toplevel_tracker_for_each_app_window(
        server_ptr->toplevel_tracker_ptr, app_id_ptr,
        _wlmaker_dock_app_pick, &window_ptr);
    if (NULL == window_ptr) return;
    wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(window_ptr);
    if (NULL == workspace_ptr) return;
    if (workspace_ptr != wlmtk_desktop_get_current_workspace(
            server_ptr->desktop_ptr)) {
        for (size_t i = 0; ; ++i) {
            wlmtk_workspace_t *w_ptr = wlmtk_desktop_get_workspace_at(
                server_ptr->desktop_ptr, i);
            if (NULL == w_ptr) break;
            if (w_ptr != workspace_ptr) continue;
            wlmtk_desktop_switch_to_workspace_at(server_ptr->desktop_ptr, i);
            break;
        }
    }
    wlmtk_workspace_raise_window(workspace_ptr, window_ptr);
    wlmtk_workspace_activate_window(workspace_ptr, window_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_dock_app_kill(
    wlmaker_server_t *server_ptr,
    const char *app_id_ptr)
{
    _wlmaker_dock_app_pids_t pids = {};
    wlmaker_toplevel_tracker_for_each_app_window(
        server_ptr->toplevel_tracker_ptr, app_id_ptr,
        _wlmaker_dock_app_collect_pid, &pids);
    for (size_t i = 0; i < pids.n; ++i) {
        bs_log(BS_INFO, "Terminating \"%s\", PID %"PRIdMAX,
               app_id_ptr, (intmax_t)pids.pids[i]);
        if (0 != kill(pids.pids[i], SIGTERM)) {
            bs_log(BS_WARNING | BS_ERRNO, "Failed kill(%"PRIdMAX", SIGTERM)",
                   (intmax_t)pids.pids[i]);
        }
    }
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/** Counts the window, and whether it is minimized. */
void _wlmaker_dock_app_count(wlmtk_window_t *window_ptr, void *ud_ptr)
{
    _wlmaker_dock_app_count_t *count_ptr = ud_ptr;
    ++count_ptr->windows;
    if (wlmtk_window_is_minimized(window_ptr)) ++count_ptr->hidden;
}

/* ------------------------------------------------------------------------- */
/** Minimizes the window. */
void _wlmaker_dock_app_hide(wlmtk_window_t *window_ptr,
                            __UNUSED__ void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(window_ptr);
    if (NULL == workspace_ptr) return;
    wlmtk_workspace_minimize_window(workspace_ptr, window_ptr);
}

/* ------------------------------------------------------------------------- */
/** Restores the window, where it is. */
void _wlmaker_dock_app_unhide(wlmtk_window_t *window_ptr,
                              __UNUSED__ void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(window_ptr);
    if (NULL == workspace_ptr || !wlmtk_window_is_minimized(window_ptr)) {
        return;
    }
    wlmtk_workspace_raise_window(workspace_ptr, window_ptr);
}

/* ------------------------------------------------------------------------- */
/** Moves the window to the current workspace, restores and raises it. */
void _wlmaker_dock_app_bring_here(wlmtk_window_t *window_ptr, void *ud_ptr)
{
    _wlmaker_dock_app_bring_here_t *arg_ptr = ud_ptr;
    wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(window_ptr);
    if (NULL == workspace_ptr) return;
    if (workspace_ptr != arg_ptr->workspace_ptr) {
        wlmtk_workspace_send_window(window_ptr, arg_ptr->workspace_ptr);
    }
    wlmtk_workspace_raise_window(arg_ptr->workspace_ptr, window_ptr);
    arg_ptr->last_window_ptr = window_ptr;
}

/* ------------------------------------------------------------------------- */
/** Collects the process ID of the window's client, once. */
void _wlmaker_dock_app_collect_pid(wlmtk_window_t *window_ptr, void *ud_ptr)
{
    _wlmaker_dock_app_pids_t *pids_ptr = ud_ptr;
    const wlmtk_util_client_t *client_ptr = wlmtk_window_get_client_ptr(
        window_ptr);
    if (NULL == client_ptr) return;
    pid_t pid = client_ptr->pid;
    // Never ourselves, nor a process group.
    if (pid <= 1 || pid == getpid()) return;
    for (size_t i = 0; i < pids_ptr->n; ++i) {
        if (pids_ptr->pids[i] == pid) return;
    }
    if (pids_ptr->n < sizeof(pids_ptr->pids) / sizeof(pid_t)) {
        pids_ptr->pids[pids_ptr->n++] = pid;
    }
}

/* == Unit tests =========================================================== */

static void test_balloon_text(bs_test_t *test_ptr);
static void test_index_at(bs_test_t *test_ptr);
static void test_tile_buffer(bs_test_t *test_ptr);
static void test_edited(bs_test_t *test_ptr);
static void test_with_defaults(bs_test_t *test_ptr);
static void test_stored_index(bs_test_t *test_ptr);
static void test_command_script(bs_test_t *test_ptr);

/** Unit test cases. */
static const bs_test_case_t _wlmaker_dock_launchers_test_cases[] = {
    { true, "balloon_text", test_balloon_text },
    { true, "index_at", test_index_at },
    { true, "tile_buffer", test_tile_buffer },
    { true, "edited", test_edited },
    { true, "with_defaults", test_with_defaults },
    { true, "stored_index", test_stored_index },
    { true, "command_script", test_command_script },
    BS_TEST_CASE_SENTINEL()
};

const bs_test_set_t wlmaker_dock_launchers_test_set = BS_TEST_SET(
    true, "dock_launchers", _wlmaker_dock_launchers_test_cases);

/* ------------------------------------------------------------------------- */
/** Tests the balloon text, as Window Maker's: Name, and (command). */
void test_balloon_text(bs_test_t *test_ptr)
{
    bspl_object_t *o = bspl_create_object_from_plist_string(
        "{AppID = firefox; CommandLine = \"/usr/bin/big-wm-open browser\";}");
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, o);
    char *t = wlmaker_dock_launcher_balloon_text(bspl_dict_from_object(o));
    BS_TEST_VERIFY_STREQ(test_ptr, "firefox\n(/usr/bin/big-wm-open browser)", t);
    free(t);
    bspl_object_unref(o);

    o = bspl_create_object_from_plist_string(
        "{CommandLine = \"/usr/bin/thunar --daemon\"; Lock = Yes;}");
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, o);
    t = wlmaker_dock_launcher_balloon_text(bspl_dict_from_object(o));
    BS_TEST_VERIFY_STREQ(test_ptr, "thunar\n(/usr/bin/thunar --daemon)", t);
    free(t);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmaker_dock_launcher_flag(
                            bspl_dict_from_object(o), "Lock"));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmaker_dock_launcher_flag(
                             bspl_dict_from_object(o), "AutoLaunch"));
    bspl_object_unref(o);
}

/* ------------------------------------------------------------------------- */
/** Tests finding the tile at a position, counted from the anchor. */
void test_index_at(bs_test_t *test_ptr)
{
    wlmaker_dock_place_t p = { .edge = WLR_EDGE_RIGHT, .anchor = WLR_EDGE_TOP };
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmaker_dock_tile_index_at(
                          p, 64, 194, 10, 10, 65));
    BS_TEST_VERIFY_EQ(test_ptr, 2, wlmaker_dock_tile_index_at(
                          p, 64, 194, 10, 140, 65));
    BS_TEST_VERIFY_EQ(test_ptr, -1, wlmaker_dock_tile_index_at(
                          p, 64, 194, 10, 200, 65));
    p = (wlmaker_dock_place_t){ .edge = WLR_EDGE_LEFT, .anchor = WLR_EDGE_BOTTOM };
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmaker_dock_tile_index_at(
                          p, 64, 194, 10, 190, 65));
    BS_TEST_VERIFY_EQ(test_ptr, 2, wlmaker_dock_tile_index_at(
                          p, 64, 194, 10, 10, 65));
    p = (wlmaker_dock_place_t){ .edge = WLR_EDGE_BOTTOM, .anchor = WLR_EDGE_RIGHT };
    BS_TEST_VERIFY_EQ(test_ptr, 1, wlmaker_dock_tile_index_at(
                          p, 129, 64, 10, 10, 65));
}

/* ------------------------------------------------------------------------- */
/** Tests drawing a tile with an image. */
void test_tile_buffer(bs_test_t *test_ptr)
{
    struct wlmtk_tile_style style = {
        .fill = { .type = WLMTK_STYLE_COLOR_SOLID,
                  .param = { .solid = { .color = 0xff808080 } } },
        .bezel_width = 2, .size = 64, .content_size = 48 };
    struct wlr_buffer *image_ptr = bs_gfxbuf_create_wlr_buffer(48, 48);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, image_ptr);
    bs_gfxbuf_clear(bs_gfxbuf_from_wlr_buffer(image_ptr), 0xffff0000);
    struct wlr_buffer *t = wlmaker_dock_tile_buffer(&style, NULL, image_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, t);
    bs_gfxbuf_t *g = bs_gfxbuf_from_wlr_buffer(t);
    BS_TEST_VERIFY_EQ(test_ptr, 0xffff0000, g->data_ptr[32 * 64 + 32]);
    BS_TEST_VERIFY_EQ(test_ptr, 0xff808080, g->data_ptr[4 * 64 + 4]);
    wlr_buffer_drop(t);
    wlr_buffer_drop(image_ptr);

    // An icon file.
    t = wlmaker_dock_tile_buffer(
        &style, WLMAKER_SOURCE_DIR "/share/wlmaker/icons/chrome-56x56.png",
        NULL);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, t);
    wlr_buffer_drop(t);
}

/* ------------------------------------------------------------------------- */
/** Restoring the defaults keeps the user's launchers, and adds no twin. */
void test_with_defaults(bs_test_t *test_ptr)
{
    bspl_object_t *o = bspl_create_object_from_plist_string(
        "({ AppID = mine; CommandLine = x; }, { CommandLine = web; },"
        " { AppID = files; CommandLine = other; })");
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, o);
    bspl_object_t *d = bspl_create_object_from_plist_string(
        "({ AppID = firefox; CommandLine = web; },"
        " { AppID = files; CommandLine = thunar; },"
        " { AppID = term; CommandLine = t; })");
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, d);

    bspl_array_t *r = wlmaker_dock_launchers_with_defaults(
        bspl_array_from_object(o), bspl_array_from_object(d));
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, r);
    BS_TEST_VERIFY_EQ(test_ptr, 4, bspl_array_size(r));
    for (size_t i = 0; i < 3; ++i) {
        BS_TEST_VERIFY_EQ(
            test_ptr, bspl_array_at(bspl_array_from_object(o), i),
            bspl_array_at(r, i));
    }
    BS_TEST_VERIFY_STREQ(
        test_ptr, "term", wlmaker_dock_launcher_value(
            bspl_dict_from_object(bspl_array_at(r, 3)), "AppID"));
    bspl_array_unref(r);

    r = wlmaker_dock_launchers_with_defaults(NULL, bspl_array_from_object(d));
    BS_TEST_VERIFY_EQ(test_ptr, 3, bspl_array_size(r));
    bspl_array_unref(r);
    bspl_object_unref(d);
    bspl_object_unref(o);
}

/* ------------------------------------------------------------------------- */
/** Tests editing a column's launchers: Removing, inserting. */
void test_edited(bs_test_t *test_ptr)
{
    bspl_object_t *o = bspl_create_object_from_plist_string("(a, b, c)");
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, o);
    bspl_array_t *a = bspl_array_from_object(o);
    bspl_object_t *x = bspl_create_object_from_plist_string("x");

    bspl_array_t *r = _wlmaker_dock_launchers_edited(a, 1, NULL);
    BS_TEST_VERIFY_EQ(test_ptr, 2, bspl_array_size(r));
    BS_TEST_VERIFY_STREQ(test_ptr, "c", bspl_array_string_value_at(r, 1));
    bspl_array_unref(r);

    r = _wlmaker_dock_launchers_edited(a, 1, x);
    BS_TEST_VERIFY_EQ(test_ptr, 4, bspl_array_size(r));
    BS_TEST_VERIFY_STREQ(test_ptr, "x", bspl_array_string_value_at(r, 1));
    BS_TEST_VERIFY_STREQ(test_ptr, "b", bspl_array_string_value_at(r, 2));
    bspl_array_unref(r);

    // Beyond the end: Appended.
    r = _wlmaker_dock_launchers_edited(a, 7, x);
    BS_TEST_VERIFY_EQ(test_ptr, 4, bspl_array_size(r));
    BS_TEST_VERIFY_STREQ(test_ptr, "x", bspl_array_string_value_at(r, 3));
    bspl_array_unref(r);

    bspl_object_unref(x);
    bspl_object_unref(o);
}

/* ------------------------------------------------------------------------- */
/** Tests the scripts for Window Maker's PasteCommand and DropCommand. */
void test_command_script(bs_test_t *test_ptr)
{
    char *s = wlmaker_dock_launcher_command_script("firefox %s", 's');
    BS_TEST_VERIFY_STREQ(test_ptr, "firefox \"$@\"", s);
    free(s);
    s = wlmaker_dock_launcher_command_script("gimp %d --x=100%%", 'd');
    BS_TEST_VERIFY_STREQ(test_ptr, "gimp \"$@\" --x=100%", s);
    free(s);
    // The other placeholder stays.
    s = wlmaker_dock_launcher_command_script("echo %d %s", 's');
    BS_TEST_VERIFY_STREQ(test_ptr, "echo %d \"$@\"", s);
    free(s);
}

/* ------------------------------------------------------------------------- */
/**
 * Tests that edits keep launchers `wlmdock` does not show (eg. their icon is
 * missing for now): The shown index maps to the stored one.
 */
void test_stored_index(bs_test_t *test_ptr)
{
    const char *icon_ptr = bs_test_temp_path(test_ptr, "icon.png");
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, icon_ptr);
    FILE *f = fopen(icon_ptr, "w");
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, f);
    fclose(f);
    char *plist_ptr = bs_strdupf(
        "({Icon = \"%s\"; AppID = a;}, {Icon = \"/nonexistent/x.png\"; "
        "AppID = gone;}, {Icon = \"%s\"; AppID = c;})", icon_ptr, icon_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, plist_ptr);
    bspl_object_t *o = bspl_create_object_from_plist_string(plist_ptr);
    free(plist_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, o);
    bspl_array_t *a = bspl_array_from_object(o);
    wlmaker_server_t server = {};

    // Shown: "a", "c". The second shown is the third stored.
    BS_TEST_VERIFY_EQ(test_ptr, 0, _wlmaker_dock_launchers_stored_index(
                          &server, a, 0));
    BS_TEST_VERIFY_EQ(test_ptr, 2, _wlmaker_dock_launchers_stored_index(
                          &server, a, 1));
    BS_TEST_VERIFY_EQ(test_ptr, 3, _wlmaker_dock_launchers_stored_index(
                          &server, a, 2));
    // Removing the second shown keeps "gone"; inserting before it too.
    bspl_array_t *r = _wlmaker_dock_launchers_edited(
        a, _wlmaker_dock_launchers_stored_index(&server, a, 1), NULL);
    BS_TEST_VERIFY_EQ(test_ptr, 2, bspl_array_size(r));
    BS_TEST_VERIFY_STREQ(test_ptr, "gone", wlmaker_dock_launcher_value(
                             bspl_dict_from_object(bspl_array_at(r, 1)),
                             "AppID"));
    bspl_array_unref(r);
    unlink(icon_ptr);
    bspl_object_unref(o);
}

/* == End of dock_launchers.c ============================================== */
