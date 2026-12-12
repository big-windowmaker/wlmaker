/* ========================================================================= */
/**
 * @file dynamic_workspaces.c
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

#ifdef WLMAKER_HAVE_ZONES

#include "dynamic_workspaces.h"

#include <ctype.h>
#include <libbase/libbase.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>

#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/box.h>
#undef WLR_USE_UNSTABLE

#include "backend/backend.h"
#include "workspace_manager.h"

/* == Declarations ========================================================= */

/** More workspaces than the workspace manager has. */
#define WORKSPACES_MAX 100

/** State of the dynamic workspaces. */
struct _wlmaker_dynamic_workspaces_t {
    /** Back-link. */
    wlmaker_server_t          *server_ptr;
    /** Configuration. */
    const wz_config           *cfg_ptr;
    /** The scrolling: Its layout runs before every refresh. */
    wlmaker_scroll_t          *scroll_ptr;
    /** Whether the workspaces are dynamic. */
    bool                      active;
    /**
     * Whether they span all outputs, instead of each output having its own.
     * They belong to no output then, and there is one view, for all of them.
     */
    bool                      spanning;
    /** The overview shows the windows: They are not clipped while moving. */
    bool                      overview;

    /** What is known of each workspace: @ref entry_t::dlnode. */
    bs_dllist_t               entries;
    /** The outputs: @ref view_t::dlnode. */
    bs_dllist_t               views;

    /** Names of the workspaces before @ref wlmaker_dynamic_workspaces_enter. */
    char                      *names[WORKSPACES_MAX];
    /** Number of these. */
    int                       names_size;
    /** Names given on other outputs: @ref remembered_t::dlnode. */
    bs_dllist_t               remembered;

    /** Listener for @ref wlmtk_desktop_events_t::window_mapped. */
    struct wl_listener        window_mapped_listener;
    /** Listener for @ref wlmtk_desktop_events_t::workspace_changed. */
    struct wl_listener        workspace_changed_listener;
};

/** What is known of a workspace. */
typedef struct {
    /** Element of @ref _wlmaker_dynamic_workspaces_t::entries. */
    bs_dllist_node_t          dlnode;
    /** The workspace. */
    wlmtk_workspace_t         *workspace_ptr;
    /** It has a name of its own, and stays when empty. */
    bool                      named;
    /**
     * Name of the output it belongs to, even while that is gone. NULL if the
     * workspaces are spanning the outputs.
     */
    char                      *home_name_ptr;
    /** Whether it was shown when that output went. */
    bool                      was_shown;
} entry_t;

/**
 * An output, and which part of its column of workspaces it shows. If these are
 * spanning: The output that has the frames, for all outputs.
 */
typedef struct {
    /** Element of @ref _wlmaker_dynamic_workspaces_t::views. */
    bs_dllist_node_t          dlnode;
    /** Back-link. */
    wlmaker_dynamic_workspaces_t *dw_ptr;
    /** The output. */
    struct wlr_output         *wlr_output_ptr;
    /** The workspace shown last. */
    wlmtk_workspace_t         *shown_ptr;

    /** What is at the top of the output, in workspaces from the first one. */
    double                    position;
    /** Where the animation started. */
    double                    from;
    /** When, in nanoseconds. 0: It does not move. */
    uint64_t                  start_nsec;
    /** A gesture has it. */
    bool                      held;
    /** Position when the gesture began. */
    double                    held_from;
    /** Listener for `wlr_output::events.frame`, while animating. */
    struct wl_listener        frame_listener;
    /** Listener for `wlr_output::events.destroy`. */
    struct wl_listener        destroy_listener;
} view_t;

/** Name of a workspace that had to go when the mode was left. */
typedef struct {
    /** Element of @ref _wlmaker_dynamic_workspaces_t::remembered. */
    bs_dllist_node_t          dlnode;
    /** Number of the workspace on its output. */
    int                       number;
    /** The name. */
    char                      *name_ptr;
    /** Name of the output. */
    char                      output_name[];
} remembered_t;

/** Workspaces of an output, in order. */
typedef struct {
    /** The output. NULL: Those of no output. */
    struct wlr_output         *wlr_output_ptr;
    /** The workspaces. */
    wlmtk_workspace_t         *workspaces[WORKSPACES_MAX];
    /** Number of these. */
    int                       size;
} group_t;

static void _handle_window_mapped(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_workspace_changed(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_frame(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_output_destroy(
    struct wl_listener *listener_ptr,
    void *data_ptr);

/* == Workspaces and their outputs ========================================= */

/** Iterator for @ref _group: Collects the workspaces of an output. */
static void _collect(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    wlmtk_workspace_t *workspace_ptr = wlmtk_workspace_from_dlnode(dlnode_ptr);
    group_t *group_ptr = ud_ptr;
    if (group_ptr->size < WORKSPACES_MAX &&
        wlmtk_workspace_get_wlr_output(workspace_ptr) ==
        group_ptr->wlr_output_ptr) {
        group_ptr->workspaces[group_ptr->size++] = workspace_ptr;
    }
}

/** Returns the workspaces bound to the output. */
static group_t _group(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr)
{
    group_t group = { .wlr_output_ptr = wlr_output_ptr };
    wlmtk_desktop_for_each_workspace(
        dw_ptr->server_ptr->desktop_ptr, _collect, &group);
    return group;
}

/** Returns the position of the workspace in the group, or -1. */
static int _index(const group_t *group_ptr, wlmtk_workspace_t *workspace_ptr)
{
    for (int i = 0; i < group_ptr->size; ++i) {
        if (group_ptr->workspaces[i] == workspace_ptr) return i;
    }
    return -1;
}

/** Whether there is no window in the workspace, not even a minimized one. */
static bool _empty(wlmtk_workspace_t *workspace_ptr)
{
    return bs_dllist_empty(wlmtk_workspace_get_windows_dllist(workspace_ptr));
}

/** Whether the output is part of the layout. */
static bool _present(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr)
{
    struct wlr_output_layout_output *lo_ptr;
    wl_list_for_each(
        lo_ptr, &dw_ptr->server_ptr->wlr_output_layout_ptr->outputs, link) {
        if (lo_ptr->output == wlr_output_ptr) return true;
    }
    return false;
}

/** Returns the output of that name, or NULL. */
static struct wlr_output *_output_named(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    const char *name_ptr)
{
    if (NULL == name_ptr) return NULL;
    struct wlr_output_layout_output *lo_ptr;
    wl_list_for_each(
        lo_ptr, &dw_ptr->server_ptr->wlr_output_layout_ptr->outputs, link) {
        if (0 == strcmp(lo_ptr->output->name, name_ptr)) return lo_ptr->output;
    }
    return NULL;
}

/** Whether the name is more than the number, as in "3" or "Workspace 3". */
static bool _is_name(const char *name_ptr, int number)
{
    size_t digits = strlen(name_ptr);
    if (0 == digits) return false;
    while (0 < digits && isdigit((unsigned char)name_ptr[digits - 1])) {
        --digits;
    }
    return '\0' == name_ptr[digits] || atoi(name_ptr + digits) != number;
}

/** Names a workspace by its number. */
static void _name_by_number(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    wlmtk_workspace_t *workspace_ptr)
{
    const char *name_ptr;
    int number;
    wlmtk_workspace_get_details(workspace_ptr, &name_ptr, &number);
    char name[12];
    snprintf(name, sizeof(name), "%d", number);
    if (0 == strcmp(name, name_ptr)) return;
    wlmtk_desktop_set_workspace_name(
        dw_ptr->server_ptr->desktop_ptr, workspace_ptr, name);
}

/** Returns what is known of the workspace, NULL if nothing. */
static entry_t *_entry(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    wlmtk_workspace_t *workspace_ptr)
{
    for (bs_dllist_node_t *n = dw_ptr->entries.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        entry_t *entry_ptr = BS_CONTAINER_OF(n, entry_t, dlnode);
        if (entry_ptr->workspace_ptr == workspace_ptr) return entry_ptr;
    }
    return NULL;
}

/** Whether the workspace may go when not shown: It has no name nor window. */
static bool _disposable(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    wlmtk_workspace_t *workspace_ptr)
{
    entry_t *entry_ptr = _entry(dw_ptr, workspace_ptr);
    return _empty(workspace_ptr) && (NULL == entry_ptr || !entry_ptr->named);
}

/** Forgets what is known of a workspace. */
static void _entry_destroy(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    entry_t *entry_ptr)
{
    bs_dllist_remove(&dw_ptr->entries, &entry_ptr->dlnode);
    free(entry_ptr->home_name_ptr);
    free(entry_ptr);
}

/** Has the workspace belong to the output. Returns false if out of memory. */
static bool _set_home(entry_t *entry_ptr, struct wlr_output *wlr_output_ptr)
{
    if (NULL == wlr_output_ptr) return true;
    if (NULL != entry_ptr->home_name_ptr &&
        0 == strcmp(entry_ptr->home_name_ptr, wlr_output_ptr->name)) {
        return true;
    }
    char *name_ptr = logged_strdup(wlr_output_ptr->name);
    if (NULL == name_ptr) return false;
    free(entry_ptr->home_name_ptr);
    entry_ptr->home_name_ptr = name_ptr;
    return true;
}

/** Binds the workspace to the output, if any, which becomes its home. */
static entry_t *_adopt(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    wlmtk_workspace_t *workspace_ptr,
    struct wlr_output *wlr_output_ptr)
{
    entry_t *entry_ptr = _entry(dw_ptr, workspace_ptr);
    if (NULL == entry_ptr) {
        entry_ptr = logged_calloc(1, sizeof(*entry_ptr));
        if (NULL == entry_ptr) return NULL;
        entry_ptr->workspace_ptr = workspace_ptr;
        if (!_set_home(entry_ptr, wlr_output_ptr)) {
            free(entry_ptr);
            return NULL;
        }
        bs_dllist_push_back(&dw_ptr->entries, &entry_ptr->dlnode);
    }
    _set_home(entry_ptr, wlr_output_ptr);
    wlmtk_desktop_set_workspace_output(
        dw_ptr->server_ptr->desktop_ptr, workspace_ptr, wlr_output_ptr);
    return entry_ptr;
}

/** Adds an empty workspace at the end of the output's. */
static wlmtk_workspace_t *_append(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr)
{
    wlmtk_workspace_t *workspace_ptr = wlm_workspace_manager_create_workspace(
        dw_ptr->server_ptr->workspace_manager_ptr, "");
    if (NULL == workspace_ptr) return NULL;
    if (NULL == _adopt(dw_ptr, workspace_ptr, wlr_output_ptr)) {
        wlm_workspace_manager_remove_workspace(
            dw_ptr->server_ptr->workspace_manager_ptr, workspace_ptr);
        return NULL;
    }
    _name_by_number(dw_ptr, workspace_ptr);
    return workspace_ptr;
}

/** Removes an empty workspace. */
static void _remove(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    wlmtk_workspace_t *workspace_ptr)
{
    entry_t *entry_ptr = _entry(dw_ptr, workspace_ptr);
    if (NULL != entry_ptr) _entry_destroy(dw_ptr, entry_ptr);
    wlm_workspace_manager_remove_workspace(
        dw_ptr->server_ptr->workspace_manager_ptr, workspace_ptr);
}

/** Names the workspaces of the output by their numbers, unless named. */
static void _renumber(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr)
{
    group_t group = _group(dw_ptr, wlr_output_ptr);
    for (int i = 0; i < group.size; ++i) {
        entry_t *entry_ptr = _entry(dw_ptr, group.workspaces[i]);
        if (NULL == entry_ptr || !entry_ptr->named) {
            _name_by_number(dw_ptr, group.workspaces[i]);
        }
    }
}

/** Returns the output's workspace of a number, adding those missing. */
static wlmtk_workspace_t *_workspace_numbered(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr,
    int number)
{
    for (;;) {
        group_t group = _group(dw_ptr, wlr_output_ptr);
        if (number <= group.size) return group.workspaces[number - 1];
        if (NULL == _append(dw_ptr, wlr_output_ptr)) return NULL;
    }
}

/**
 * Moves the windows from one workspace to another, keeping their order.
 *
 * @param from_ptr
 * @param to_ptr
 * @param wlr_output_ptr      Only those on that output. NULL: All.
 */
static void _transfer_windows(
    wlmtk_workspace_t *from_ptr,
    wlmtk_workspace_t *to_ptr,
    struct wlr_output *wlr_output_ptr)
{
    bs_dllist_node_t *n =
        wlmtk_workspace_get_windows_dllist(from_ptr)->tail_ptr;
    while (NULL != n) {
        wlmtk_window_t *window_ptr = wlmtk_window_from_dlnode(n);
        n = n->prev_ptr;
        if (NULL == wlr_output_ptr ||
            wlr_output_ptr == wlmtk_window_get_wlr_output(window_ptr)) {
            wlmtk_workspace_transfer_window(window_ptr, to_ptr);
        }
    }
}

/* == Animation ============================================================ */

/** Returns the view of the output, NULL if there is none. */
static view_t *_view(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr)
{
    for (bs_dllist_node_t *n = dw_ptr->views.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        view_t *view_ptr = BS_CONTAINER_OF(n, view_t, dlnode);
        if (dw_ptr->spanning ||
            view_ptr->wlr_output_ptr == wlr_output_ptr) return view_ptr;
    }
    return NULL;
}

/** Returns the workspaces the view moves. */
static group_t _view_group(const view_t *view_ptr)
{
    return _group(
        view_ptr->dw_ptr,
        view_ptr->dw_ptr->spanning ? NULL : view_ptr->wlr_output_ptr);
}

/** Has the workspaces of the output where the view's position wants them. */
static void _view_show(view_t *view_ptr)
{
    struct wlr_box box;
    wlr_output_layout_get_box(
        view_ptr->dw_ptr->server_ptr->wlr_output_layout_ptr,
        view_ptr->dw_ptr->spanning ? NULL : view_ptr->wlr_output_ptr, &box);
    group_t group = _view_group(view_ptr);
    bool moving = (view_ptr->held || 0 != view_ptr->start_nsec) &&
        !view_ptr->dw_ptr->overview;

    for (int i = 0; i < group.size; ++i) {
        wlmtk_workspace_t *workspace_ptr = group.workspaces[i];
        double offset = i - view_ptr->position;
        int y = moving ? (int)lround(offset * box.height) : 0;
        struct wlr_box clip = { box.x, box.y - y, box.width, box.height };
        wlmtk_element_t *elements[] = {
            wlmtk_workspace_window_element(workspace_ptr),
            wlmtk_workspace_fullscreen_element(workspace_ptr)
        };
        for (size_t e = 0; e < sizeof(elements) / sizeof(*elements); ++e) {
            wlmtk_element_set_position(elements[e], 0, y);
            wlmtk_element_set_clip(elements[e], moving ? &clip : NULL);
            wlmtk_element_set_visible(
                elements[e],
                moving ? 1.0 > fabs(offset) :
                wlmtk_workspace_shown(workspace_ptr));
        }
    }
}

/** Ends the animation: The workspace shown is all there is. */
static void _view_settle(view_t *view_ptr)
{
    if (view_ptr->held || 0 != view_ptr->start_nsec) {
        if (0 != view_ptr->start_nsec) {
            wlmtk_util_disconnect_listener(&view_ptr->frame_listener);
        }
        view_ptr->start_nsec = 0;
        view_ptr->held = false;
        _view_show(view_ptr);
        // Workspaces that had to stay while moving may go.
        wlmaker_scroll_mark(view_ptr->dw_ptr->scroll_ptr);
    }
    group_t group = _view_group(view_ptr);
    view_ptr->position = BS_MAX(0, _index(&group, view_ptr->shown_ptr));
}

/** Starts moving from the present position to the workspace shown. */
static void _view_start(view_t *view_ptr)
{
    if (0 >= view_ptr->dw_ptr->cfg_ptr->live.duration_ms ||
        !view_ptr->wlr_output_ptr->enabled) {
        _view_settle(view_ptr);
        return;
    }
    if (0 == view_ptr->start_nsec) {
        wlmtk_util_connect_listener_signal(
            &view_ptr->wlr_output_ptr->events.frame,
            &view_ptr->frame_listener,
            _handle_frame);
    }
    view_ptr->held = false;
    view_ptr->from = view_ptr->position;
    view_ptr->start_nsec = bs_mono_nsec();
    _view_show(view_ptr);
    wlr_output_schedule_frame(view_ptr->wlr_output_ptr);
}

/** Adds the view of an output. */
static view_t *_view_create(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr)
{
    view_t *view_ptr = logged_calloc(1, sizeof(*view_ptr));
    if (NULL == view_ptr) return NULL;
    view_ptr->dw_ptr = dw_ptr;
    view_ptr->wlr_output_ptr = wlr_output_ptr;
    wlmtk_util_connect_listener_signal(
        &wlr_output_ptr->events.destroy,
        &view_ptr->destroy_listener,
        _handle_output_destroy);
    bs_dllist_push_back(&dw_ptr->views, &view_ptr->dlnode);
    return view_ptr;
}

/** Has a view for every output, or one for all if the workspaces span them. */
static void _create_views(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    struct wlr_output_layout_output *lo_ptr;
    wl_list_for_each(
        lo_ptr, &dw_ptr->server_ptr->wlr_output_layout_ptr->outputs, link) {
        if (NULL == _view(dw_ptr, lo_ptr->output)) {
            _view_create(dw_ptr, lo_ptr->output);
        }
    }
}

/** Removes the view of an output. */
static void _view_destroy(view_t *view_ptr)
{
    _view_settle(view_ptr);
    wlmtk_util_disconnect_listener(&view_ptr->destroy_listener);
    bs_dllist_remove(&view_ptr->dw_ptr->views, &view_ptr->dlnode);
    free(view_ptr);
}

/** The order of the workspaces is about to change: No animation goes on. */
static void _settle_all(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    for (bs_dllist_node_t *n = dw_ptr->views.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        _view_settle(BS_CONTAINER_OF(n, view_t, dlnode));
    }
}

/** The workspaces shown are where they belong, without any animation. */
static void _sync_views(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    for (bs_dllist_node_t *n = dw_ptr->views.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        view_t *view_ptr = BS_CONTAINER_OF(n, view_t, dlnode);
        view_ptr->shown_ptr = wlmtk_desktop_get_shown_workspace(
            dw_ptr->server_ptr->desktop_ptr, view_ptr->wlr_output_ptr);
        _view_settle(view_ptr);
    }
}

/* == Coming and going ===================================================== */

/** Argument for @ref _is_workspace. */
typedef struct {
    /** The workspace to look for. May be gone. */
    const wlmtk_workspace_t   *workspace_ptr;
    /** Whether the desktop has it. */
    bool                      found;
} lookup_t;

/** Iterator for @ref _drop_stale_entries. */
static void _is_workspace(bs_dllist_node_t *dlnode_ptr, void *ud_ptr)
{
    lookup_t *lookup_ptr = ud_ptr;
    lookup_ptr->found |=
        wlmtk_workspace_from_dlnode(dlnode_ptr) == lookup_ptr->workspace_ptr;
}

/** Forgets about workspaces that were removed by someone else. */
static void _drop_stale_entries(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    for (bs_dllist_node_t *n = dw_ptr->entries.head_ptr; NULL != n;) {
        entry_t *entry_ptr = BS_CONTAINER_OF(n, entry_t, dlnode);
        n = n->next_ptr;
        lookup_t lookup = { .workspace_ptr = entry_ptr->workspace_ptr };
        wlmtk_desktop_for_each_workspace(
            dw_ptr->server_ptr->desktop_ptr, _is_workspace, &lookup);
        if (!lookup.found) _entry_destroy(dw_ptr, entry_ptr);
    }
}

/**
 * Has the workspaces without output go to one: To their own if it is there,
 * otherwise before the empty one at the end of the current output.
 */
static void _house(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    if (dw_ptr->spanning) return;
    wlmtk_desktop_t *desktop_ptr = dw_ptr->server_ptr->desktop_ptr;
    struct wlr_output_layout *layout_ptr =
        dw_ptr->server_ptr->wlr_output_layout_ptr;
    struct wlr_output *fallback_ptr = wlmtk_workspace_get_wlr_output(
        wlmtk_desktop_get_current_workspace(desktop_ptr));
    if (NULL == fallback_ptr) fallback_ptr = wlmbe_primary_output(layout_ptr);

    group_t group = _group(dw_ptr, NULL);
    struct wlr_output_layout_output *lo_ptr;
    wl_list_for_each(lo_ptr, &layout_ptr->outputs, link) {
        group_t other = _group(dw_ptr, lo_ptr->output);
        for (int i = 0; i < other.size && group.size < WORKSPACES_MAX; ++i) {
            entry_t *entry_ptr = _entry(dw_ptr, other.workspaces[i]);
            // Added while no output was there: It has no home yet.
            if (NULL != entry_ptr && NULL != entry_ptr->home_name_ptr &&
                0 != strcmp(entry_ptr->home_name_ptr, lo_ptr->output->name)) {
                group.workspaces[group.size++] = other.workspaces[i];
            }
        }
    }

    for (int i = 0; i < group.size; ++i) {
        wlmtk_workspace_t *workspace_ptr = group.workspaces[i];
        entry_t *entry_ptr = _entry(dw_ptr, workspace_ptr);
        struct wlr_output *home_ptr = NULL != entry_ptr ?
            _output_named(dw_ptr, entry_ptr->home_name_ptr) : fallback_ptr;
        struct wlr_output *at_ptr = wlmtk_workspace_get_wlr_output(
            workspace_ptr);
        if (NULL == home_ptr && NULL != at_ptr) continue;

        if (NULL == entry_ptr) {
            _adopt(dw_ptr, workspace_ptr, home_ptr);
        } else if (NULL != home_ptr) {
            // Back home: Before the empty one that came meanwhile.
            group_t home = _group(dw_ptr, home_ptr);
            wlmtk_desktop_set_workspace_output(
                desktop_ptr, workspace_ptr, home_ptr);
            for (int h = 0; h < home.size; ++h) {
                entry_t *e = _entry(dw_ptr, home.workspaces[h]);
                if (!_empty(home.workspaces[h]) ||
                    (NULL != e && e->named)) continue;
                wlmtk_desktop_move_workspace(
                    desktop_ptr, workspace_ptr, home.workspaces[h]);
                break;
            }
            if (entry_ptr->was_shown) {
                wlmtk_desktop_show_workspace(desktop_ptr, workspace_ptr);
            }
            entry_ptr->was_shown = false;
        } else {
            group_t target = _group(dw_ptr, fallback_ptr);
            if (NULL == entry_ptr->home_name_ptr &&
                !_set_home(entry_ptr, fallback_ptr)) continue;
            wlmtk_desktop_set_workspace_output(
                desktop_ptr, workspace_ptr, fallback_ptr);
            if (0 < target.size && _empty(target.workspaces[target.size - 1])) {
                wlmtk_desktop_move_workspace(
                    desktop_ptr, workspace_ptr,
                    target.workspaces[target.size - 1]);
            }
        }
    }
    if (0 < group.size) _sync_views(dw_ptr);
}

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmaker_dynamic_workspaces_t *wlmaker_dynamic_workspaces_create(
    wlmaker_server_t *server_ptr,
    const wz_config *cfg_ptr,
    wlmaker_scroll_t *scroll_ptr)
{
    wlmaker_dynamic_workspaces_t *dw_ptr = logged_calloc(1, sizeof(*dw_ptr));
    if (NULL == dw_ptr) return NULL;
    dw_ptr->server_ptr = server_ptr;
    dw_ptr->cfg_ptr = cfg_ptr;
    dw_ptr->scroll_ptr = scroll_ptr;

    wlmtk_desktop_events_t *e = wlmtk_desktop_events(server_ptr->desktop_ptr);
    wlmtk_util_connect_listener_signal(
        &e->window_mapped,
        &dw_ptr->window_mapped_listener,
        _handle_window_mapped);
    wlmtk_util_connect_listener_signal(
        &e->workspace_changed,
        &dw_ptr->workspace_changed_listener,
        _handle_workspace_changed);
    return dw_ptr;
}

/** Forgets outputs, workspaces and the names from before. */
static void _clear(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    while (NULL != dw_ptr->views.head_ptr) {
        _view_destroy(
            BS_CONTAINER_OF(dw_ptr->views.head_ptr, view_t, dlnode));
    }
    while (NULL != dw_ptr->entries.head_ptr) {
        _entry_destroy(
            dw_ptr,
            BS_CONTAINER_OF(dw_ptr->entries.head_ptr, entry_t, dlnode));
    }
    while (0 < dw_ptr->names_size) free(dw_ptr->names[--dw_ptr->names_size]);
}

/** Forgets the names of workspaces on other outputs. */
static void _forget(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    while (NULL != dw_ptr->remembered.head_ptr) {
        remembered_t *r = BS_CONTAINER_OF(
            bs_dllist_pop_front(&dw_ptr->remembered), remembered_t, dlnode);
        free(r->name_ptr);
        free(r);
    }
}

/* ------------------------------------------------------------------------- */
void wlmaker_dynamic_workspaces_destroy(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    if (NULL == dw_ptr) return;
    wlmtk_util_disconnect_listener(&dw_ptr->workspace_changed_listener);
    wlmtk_util_disconnect_listener(&dw_ptr->window_mapped_listener);
    _clear(dw_ptr);
    _forget(dw_ptr);
    free(dw_ptr);
}

/**
 * Has the windows on the other outputs go to workspaces there, of the same
 * numbers as the spanning ones they are in.
 *
 * @param dw_ptr
 * @param spanning_ptr
 * @param shown               Index of the workspace shown.
 * @param primary_ptr         The output that gets the spanning workspaces.
 */
static void _spread(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    const group_t *spanning_ptr,
    int shown,
    struct wlr_output *primary_ptr)
{
    struct wlr_output_layout_output *lo_ptr;
    wl_list_for_each(
        lo_ptr, &dw_ptr->server_ptr->wlr_output_layout_ptr->outputs, link) {
        if (lo_ptr->output == primary_ptr) continue;
        for (int i = 0; i < spanning_ptr->size; ++i) {
            wlmtk_workspace_t *workspace_ptr = _workspace_numbered(
                dw_ptr, lo_ptr->output, i + 1);
            if (NULL == workspace_ptr) break;
            _transfer_windows(
                spanning_ptr->workspaces[i], workspace_ptr, lo_ptr->output);
        }
        wlmtk_workspace_t *workspace_ptr = _workspace_numbered(
            dw_ptr, lo_ptr->output, shown + 1);
        if (NULL != workspace_ptr) {
            wlmtk_desktop_show_workspace(
                dw_ptr->server_ptr->desktop_ptr, workspace_ptr);
        }
    }
}

/* ------------------------------------------------------------------------- */
void wlmaker_dynamic_workspaces_enter(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    wlmtk_desktop_t *desktop_ptr = dw_ptr->server_ptr->desktop_ptr;
    struct wlr_output_layout *layout_ptr =
        dw_ptr->server_ptr->wlr_output_layout_ptr;
    wlmtk_workspace_t *current_ptr = wlmtk_desktop_get_current_workspace(
        desktop_ptr);
    struct wlr_output *primary_ptr = wlmbe_primary_output(layout_ptr);
    if (dw_ptr->active || NULL == current_ptr || NULL == primary_ptr) return;

    group_t spanning = _group(dw_ptr, NULL);
    int shown = _index(&spanning, current_ptr);
    if (0 > shown) return;
    wlmtk_window_t *active_ptr = wlmtk_workspace_get_activated_window(
        current_ptr);
    for (int i = 0; i < spanning.size; ++i) {
        const char *name_ptr;
        int number;
        wlmtk_workspace_get_details(
            spanning.workspaces[i], &name_ptr, &number);
        dw_ptr->names[i] = logged_strdup(name_ptr);
        if (NULL == dw_ptr->names[i]) break;
        dw_ptr->names_size = i + 1;
    }
    dw_ptr->active = true;
    dw_ptr->spanning = dw_ptr->cfg_ptr->live.joined;

    _create_views(dw_ptr);
    if (dw_ptr->spanning) {
        primary_ptr = NULL;
    } else {
        _spread(dw_ptr, &spanning, shown, primary_ptr);
    }
    for (int i = 0; i < spanning.size; ++i) {
        entry_t *entry_ptr = _adopt(
            dw_ptr, spanning.workspaces[i], primary_ptr);
        if (NULL != entry_ptr) {
            entry_ptr->named = i < dw_ptr->names_size &&
                _is_name(dw_ptr->names[i], i + 1);
        }
    }
    if (dw_ptr->spanning) {
        _sync_views(dw_ptr);
        return;
    }
    for (bs_dllist_node_t *n = dw_ptr->remembered.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        remembered_t *r = BS_CONTAINER_OF(n, remembered_t, dlnode);
        struct wlr_output *o = _output_named(dw_ptr, r->output_name);
        wlmtk_workspace_t *workspace_ptr = NULL == o ? NULL :
            _workspace_numbered(dw_ptr, o, r->number);
        if (NULL == workspace_ptr) continue;
        _entry(dw_ptr, workspace_ptr)->named =
            wlmtk_desktop_set_workspace_name(
                desktop_ptr, workspace_ptr, r->name_ptr);
    }
    _forget(dw_ptr);

    if (NULL != active_ptr) {
        wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(
            active_ptr);
        wlmtk_desktop_switch_to_workspace(desktop_ptr, workspace_ptr);
        wlmtk_workspace_activate_window(workspace_ptr, active_ptr);
    }
    _sync_views(dw_ptr);
}

/** Has all windows in the workspaces of one output, and removes the others. */
static void _gather(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *primary_ptr)
{
    wlmtk_desktop_t *desktop_ptr = dw_ptr->server_ptr->desktop_ptr;
    struct wlr_output_layout *layout_ptr =
        dw_ptr->server_ptr->wlr_output_layout_ptr;
    wlmtk_workspace_t *current_ptr = wlmtk_desktop_get_current_workspace(
        desktop_ptr);
    wlmtk_window_t *active_ptr = wlmtk_workspace_get_activated_window(
        current_ptr);
    const char *name_ptr;
    int shown;
    wlmtk_workspace_get_details(current_ptr, &name_ptr, &shown);

    struct wlr_output_layout_output *lo_ptr;
    wl_list_for_each(lo_ptr, &layout_ptr->outputs, link) {
        if (lo_ptr->output == primary_ptr) continue;
        group_t group = _group(dw_ptr, lo_ptr->output);
        for (int i = 0; i < group.size; ++i) {
            entry_t *entry_ptr = _entry(dw_ptr, group.workspaces[i]);
            if (NULL != entry_ptr && entry_ptr->named) {
                size_t size = strlen(lo_ptr->output->name) + 1;
                remembered_t *r = logged_calloc(1, sizeof(*r) + size);
                if (NULL != r) {
                    int number;
                    wlmtk_workspace_get_details(
                        group.workspaces[i], &name_ptr, &number);
                    r->number = number;
                    r->name_ptr = logged_strdup(name_ptr);
                    memcpy(r->output_name, lo_ptr->output->name, size);
                    bs_dllist_push_back(&dw_ptr->remembered, &r->dlnode);
                }
            }
            if (_empty(group.workspaces[i])) continue;
            wlmtk_workspace_t *to_ptr = _workspace_numbered(
                dw_ptr, primary_ptr, i + 1);
            if (NULL == to_ptr) {
                // Out of workspaces: With the windows of the last one.
                group_t primary = _group(dw_ptr, primary_ptr);
                if (0 == primary.size) {
                    bs_log(BS_ERROR, "No workspace on %s for the windows of %s",
                           primary_ptr->name, lo_ptr->output->name);
                    continue;
                }
                to_ptr = primary.workspaces[primary.size - 1];
            }
            _transfer_windows(group.workspaces[i], to_ptr, NULL);
        }
    }
    current_ptr = _workspace_numbered(dw_ptr, primary_ptr, shown);
    if (NULL != active_ptr) {
        current_ptr = wlmtk_window_get_workspace(active_ptr);
    }
    if (NULL != current_ptr) {
        wlmtk_desktop_switch_to_workspace(desktop_ptr, current_ptr);
    }
    if (NULL != active_ptr) {
        wlmtk_workspace_activate_window(current_ptr, active_ptr);
    }
    wl_list_for_each(lo_ptr, &layout_ptr->outputs, link) {
        if (lo_ptr->output == primary_ptr) continue;
        group_t group = _group(dw_ptr, lo_ptr->output);
        for (int i = 0; i < group.size; ++i) {
            // Windows left there (no workspace took them) keep theirs.
            if (_empty(group.workspaces[i])) _remove(dw_ptr, group.workspaces[i]);
        }
    }
}

/* ------------------------------------------------------------------------- */
void wlmaker_dynamic_workspaces_leave(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    wlmtk_desktop_t *desktop_ptr = dw_ptr->server_ptr->desktop_ptr;
    struct wlr_output_layout *layout_ptr =
        dw_ptr->server_ptr->wlr_output_layout_ptr;
    struct wlr_output *primary_ptr = wlmbe_primary_output(layout_ptr);
    if (!dw_ptr->active || NULL == primary_ptr) return;

    _house(dw_ptr);
    _settle_all(dw_ptr);
    if (dw_ptr->spanning) {
        primary_ptr = NULL;
    } else {
        _gather(dw_ptr, primary_ptr);
    }

    // As many as before, unless more are in use.
    while (_group(dw_ptr, primary_ptr).size < dw_ptr->names_size) {
        if (NULL == _append(dw_ptr, primary_ptr)) break;
    }
    group_t group = _group(dw_ptr, primary_ptr);
    while (group.size > dw_ptr->names_size) {
        wlmtk_workspace_t *workspace_ptr = group.workspaces[group.size - 1];
        entry_t *entry_ptr = _entry(dw_ptr, workspace_ptr);
        if (!_empty(workspace_ptr) || wlmtk_workspace_shown(workspace_ptr) ||
            (NULL != entry_ptr && entry_ptr->named)) break;
        _remove(dw_ptr, workspace_ptr);
        --group.size;
    }
    for (int i = 0; i < group.size; ++i) {
        entry_t *entry_ptr = _entry(dw_ptr, group.workspaces[i]);
        if (i < dw_ptr->names_size && !_is_name(dw_ptr->names[i], i + 1) &&
            (NULL == entry_ptr || !entry_ptr->named)) {
            wlmtk_desktop_set_workspace_name(
                desktop_ptr, group.workspaces[i], dw_ptr->names[i]);
        }
        wlmtk_desktop_set_workspace_output(
            desktop_ptr, group.workspaces[i], NULL);
    }
    dw_ptr->active = false;
    _clear(dw_ptr);
    dw_ptr->spanning = false;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dynamic_workspaces_active(
    const wlmaker_dynamic_workspaces_t *dw_ptr)
{
    return dw_ptr->active;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dynamic_workspaces_as_configured(
    const wlmaker_dynamic_workspaces_t *dw_ptr)
{
    const wz_scroll_live *live_ptr = &dw_ptr->cfg_ptr->live;
    return dw_ptr->active == (bool)live_ptr->dynamic &&
        (!dw_ptr->active || dw_ptr->spanning == (bool)live_ptr->joined);
}

/**
 * Adds and removes workspaces, so that there is an empty one at the end.
 *
 * @param dw_ptr
 * @param wlr_output_ptr      The output they are on. NULL: Spanning all.
 * @param view_ptr            What shows them.
 */
static void _refresh_group(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr,
    const view_t *view_ptr)
{
    bool moving = NULL != view_ptr &&
        (view_ptr->held || 0 != view_ptr->start_nsec);
    group_t group = _group(dw_ptr, wlr_output_ptr);
    bool changed = false;
    bool spare = false;
    // The last empty one stays, or the one shown if it is among those.
    for (int i = group.size - 1; 0 <= i; --i) {
        wlmtk_workspace_t *workspace_ptr = group.workspaces[i];
        bool used = !_disposable(dw_ptr, workspace_ptr);
        if (used) {
            if (!spare) {
                _append(dw_ptr, wlr_output_ptr);
                changed = true;
            }
            spare = true;
        } else if (!spare && 0 < i &&
                   wlmtk_workspace_shown(group.workspaces[i - 1]) &&
                   _disposable(dw_ptr, group.workspaces[i - 1]) &&
                   !moving) {
            _remove(dw_ptr, workspace_ptr);
            changed = true;
        } else if (!spare) {
            spare = true;
        } else if (!moving && !wlmtk_workspace_shown(workspace_ptr)) {
            _remove(dw_ptr, workspace_ptr);
            changed = true;
        }
    }
    if (0 == group.size) {
        _append(dw_ptr, wlr_output_ptr);
        changed = true;
    }
    if (changed) _renumber(dw_ptr, wlr_output_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_dynamic_workspaces_refresh(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    struct wl_list *outputs_ptr =
        &dw_ptr->server_ptr->wlr_output_layout_ptr->outputs;
    if (!dw_ptr->active || wl_list_empty(outputs_ptr)) return;

    _drop_stale_entries(dw_ptr);
    bool had_view = NULL != dw_ptr->views.head_ptr;
    _create_views(dw_ptr);
    if (dw_ptr->spanning) {
        if (!had_view) _sync_views(dw_ptr);
        _refresh_group(dw_ptr, NULL, _view(dw_ptr, NULL));
        return;
    }
    _house(dw_ptr);
    struct wlr_output_layout_output *lo_ptr;
    wl_list_for_each(lo_ptr, outputs_ptr, link) {
        _refresh_group(
            dw_ptr, lo_ptr->output, _view(dw_ptr, lo_ptr->output));
    }
}

/* ------------------------------------------------------------------------- */
void wlmaker_dynamic_workspaces_outputs_changed(
    wlmaker_dynamic_workspaces_t *dw_ptr)
{
    if (!dw_ptr->active) return;
    for (bs_dllist_node_t *n = dw_ptr->views.head_ptr; NULL != n;) {
        view_t *view_ptr = BS_CONTAINER_OF(n, view_t, dlnode);
        n = n->next_ptr;
        if (_present(dw_ptr, view_ptr->wlr_output_ptr)) continue;
        if (dw_ptr->spanning) {
            _view_destroy(view_ptr);
            continue;
        }

        group_t group = _group(dw_ptr, view_ptr->wlr_output_ptr);
        for (int i = 0; i < group.size; ++i) {
            entry_t *entry_ptr = _entry(dw_ptr, group.workspaces[i]);
            if (NULL != entry_ptr) {
                entry_ptr->was_shown = wlmtk_workspace_shown(
                    group.workspaces[i]);
            }
        }
        _view_destroy(view_ptr);
        for (int i = 0; i < group.size; ++i) {
            wlmtk_desktop_set_workspace_output(
                dw_ptr->server_ptr->desktop_ptr, group.workspaces[i], NULL);
        }
    }
    if (!wl_list_empty(
            &dw_ptr->server_ptr->wlr_output_layout_ptr->outputs)) {
        _house(dw_ptr);
    }
}

/**
 * Returns the current workspace, if it is a dynamic one with a place among
 * others. NULL otherwise.
 */
static wlmtk_workspace_t *_current(wlmaker_dynamic_workspaces_t *dw_ptr)
{
    if (!dw_ptr->active) return NULL;
    wlmtk_workspace_t *current_ptr = wlmtk_desktop_get_current_workspace(
        dw_ptr->server_ptr->desktop_ptr);
    return dw_ptr->spanning ||
        NULL != wlmtk_workspace_get_wlr_output(current_ptr) ?
        current_ptr : NULL;
}

/* ------------------------------------------------------------------------- */
wlmtk_workspace_t *wlmaker_dynamic_workspaces_insert(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    bool below)
{
    wlmtk_workspace_t *current_ptr = _current(dw_ptr);
    if (NULL == current_ptr) return NULL;
    return wlmaker_dynamic_workspaces_insert_before(
        dw_ptr, wlmtk_workspace_get_wlr_output(current_ptr),
        below ? wlmtk_desktop_neighbor_workspace(current_ptr, true) :
        current_ptr);
}

/* ------------------------------------------------------------------------- */
wlmtk_workspace_t *wlmaker_dynamic_workspaces_insert_before(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr,
    wlmtk_workspace_t *before_ptr)
{
    if (!dw_ptr->active) return NULL;
    if (dw_ptr->spanning) wlr_output_ptr = NULL;
    _settle_all(dw_ptr);
    wlmtk_workspace_t *workspace_ptr = _append(dw_ptr, wlr_output_ptr);
    if (NULL == workspace_ptr) return NULL;
    wlmtk_desktop_move_workspace(
        dw_ptr->server_ptr->desktop_ptr, workspace_ptr, before_ptr);
    _renumber(dw_ptr, wlr_output_ptr);
    _sync_views(dw_ptr);
    return workspace_ptr;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dynamic_workspaces_reorder(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    bool down)
{
    wlmtk_workspace_t *current_ptr = _current(dw_ptr);
    if (NULL == current_ptr) return false;
    wlmtk_workspace_t *other_ptr = wlmtk_desktop_neighbor_workspace(
        current_ptr, down);
    if (NULL == other_ptr) return false;
    _settle_all(dw_ptr);
    wlmtk_desktop_move_workspace(
        dw_ptr->server_ptr->desktop_ptr,
        down ? other_ptr : current_ptr,
        down ? current_ptr : other_ptr);
    wlmtk_workspace_t *moved[] = { current_ptr, other_ptr };
    for (int i = 0; i < 2; ++i) {
        entry_t *entry_ptr = _entry(dw_ptr, moved[i]);
        if (NULL == entry_ptr || !entry_ptr->named) {
            _name_by_number(dw_ptr, moved[i]);
        }
    }
    return true;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dynamic_workspaces_to_output(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr)
{
    wlmtk_workspace_t *current_ptr = _current(dw_ptr);
    if (NULL == current_ptr || dw_ptr->spanning) return false;
    struct wlr_output *from_ptr = wlmtk_workspace_get_wlr_output(current_ptr);
    if (NULL == wlr_output_ptr || from_ptr == wlr_output_ptr) return false;
    wlmtk_desktop_t *desktop_ptr = dw_ptr->server_ptr->desktop_ptr;
    wlmtk_workspace_t *shown_ptr = wlmtk_desktop_get_shown_workspace(
        desktop_ptr, wlr_output_ptr);
    // The output left behind has one to show.
    if (2 > _group(dw_ptr, from_ptr).size &&
        NULL == _append(dw_ptr, from_ptr)) return false;

    wlmtk_workspace_t *next_ptr = wlmtk_desktop_neighbor_workspace(
        current_ptr, false);
    if (NULL == next_ptr) {
        next_ptr = wlmtk_desktop_neighbor_workspace(current_ptr, true);
    }
    _settle_all(dw_ptr);
    _adopt(dw_ptr, current_ptr, wlr_output_ptr);
    wlmtk_desktop_show_workspace(desktop_ptr, next_ptr);
    if (NULL != shown_ptr) {
        wlmtk_desktop_move_workspace(
            desktop_ptr, current_ptr,
            wlmtk_desktop_neighbor_workspace(shown_ptr, true));
    }
    wlmtk_desktop_switch_to_workspace(desktop_ptr, current_ptr);
    _sync_views(dw_ptr);
    return true;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dynamic_workspaces_set_name(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    const char *name_ptr)
{
    wlmtk_workspace_t *current_ptr = _current(dw_ptr);
    if (NULL == current_ptr) return false;
    entry_t *entry_ptr = _entry(dw_ptr, current_ptr);
    if (NULL == entry_ptr) return false;
    if (NULL == name_ptr || '\0' == *name_ptr) {
        entry_ptr->named = false;
        _name_by_number(dw_ptr, current_ptr);
        return true;
    }
    if (!wlmtk_desktop_set_workspace_name(
            dw_ptr->server_ptr->desktop_ptr, current_ptr, name_ptr)) {
        return false;
    }
    entry_ptr->named = true;
    return true;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dynamic_workspaces_is_named(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    wlmtk_workspace_t *workspace_ptr)
{
    entry_t *entry_ptr = _entry(dw_ptr, workspace_ptr);
    if (NULL != entry_ptr) return entry_ptr->named;
    const char *name_ptr;
    int number;
    wlmtk_workspace_get_details(workspace_ptr, &name_ptr, &number);
    return _is_name(name_ptr, number);
}

/* ------------------------------------------------------------------------- */
double wlmaker_dynamic_workspaces_position(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr)
{
    view_t *view_ptr = dw_ptr->active ? _view(dw_ptr, wlr_output_ptr) : NULL;
    return NULL != view_ptr ? view_ptr->position : -1;
}

/* ------------------------------------------------------------------------- */
void wlmaker_dynamic_workspaces_set_overview(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    bool overview)
{
    dw_ptr->overview = overview;
    for (bs_dllist_node_t *n = dw_ptr->views.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        _view_show(BS_CONTAINER_OF(n, view_t, dlnode));
    }
}

/* ------------------------------------------------------------------------- */
void wlmaker_dynamic_workspaces_drag(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr,
    double offset)
{
    view_t *view_ptr = _view(dw_ptr, wlr_output_ptr);
    if (NULL == view_ptr) return;
    if (!view_ptr->held) {
        if (0 != view_ptr->start_nsec) {
            wlmtk_util_disconnect_listener(&view_ptr->frame_listener);
            view_ptr->start_nsec = 0;
        }
        view_ptr->held = true;
        view_ptr->held_from = view_ptr->position;
    }
    int last = _view_group(view_ptr).size - 1;
    view_ptr->position = BS_MAX(
        0, BS_MIN(view_ptr->held_from + offset, last));
    _view_show(view_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmaker_dynamic_workspaces_drop(
    wlmaker_dynamic_workspaces_t *dw_ptr,
    struct wlr_output *wlr_output_ptr,
    double offset)
{
    view_t *view_ptr = _view(dw_ptr, wlr_output_ptr);
    if (NULL == view_ptr || !view_ptr->held) return;
    group_t group = _view_group(view_ptr);
    long i = lround(view_ptr->held_from + offset);
    i = BS_MAX(0, BS_MIN(i, group.size - 1));
    view_ptr->shown_ptr = group.workspaces[i];
    wlmtk_desktop_switch_to_workspace(
        dw_ptr->server_ptr->desktop_ptr, group.workspaces[i]);
    _view_start(view_ptr);
}

/* == Handlers ============================================================= */

/* ------------------------------------------------------------------------- */
/**
 * Handles @ref wlmtk_desktop_events_t::window_mapped: A workspace that is
 * used on another output than its own stays there.
 */
void _handle_window_mapped(struct wl_listener *listener_ptr, void *data_ptr)
{
    wlmaker_dynamic_workspaces_t *dw_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_dynamic_workspaces_t, window_mapped_listener);
    wlmtk_workspace_t *workspace_ptr = wlmtk_window_get_workspace(data_ptr);
    if (!dw_ptr->active || NULL == workspace_ptr) return;
    entry_t *entry_ptr = _entry(dw_ptr, workspace_ptr);
    struct wlr_output *o = wlmtk_workspace_get_wlr_output(workspace_ptr);
    if (NULL != entry_ptr && !entry_ptr->named && NULL != o) {
        _set_home(entry_ptr, o);
    }
}

/* ------------------------------------------------------------------------- */
/** Handles @ref wlmtk_desktop_events_t::workspace_changed: Slides. */
void _handle_workspace_changed(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_dynamic_workspaces_t *dw_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_dynamic_workspaces_t,
        workspace_changed_listener);
    if (!dw_ptr->active) return;
    for (bs_dllist_node_t *n = dw_ptr->views.head_ptr;
         NULL != n;
         n = n->next_ptr) {
        view_t *view_ptr = BS_CONTAINER_OF(n, view_t, dlnode);
        wlmtk_workspace_t *shown_ptr = wlmtk_desktop_get_shown_workspace(
            dw_ptr->server_ptr->desktop_ptr, view_ptr->wlr_output_ptr);
        bool moving = view_ptr->held || 0 != view_ptr->start_nsec;
        if (shown_ptr != view_ptr->shown_ptr) {
            view_ptr->shown_ptr = shown_ptr;
            _view_start(view_ptr);
        } else if (!moving) {
            group_t group = _view_group(view_ptr);
            view_ptr->position = BS_MAX(0, _index(&group, shown_ptr));
        }
    }
}

/* ------------------------------------------------------------------------- */
/** Handles the output's `frame`: The next step of the animation. */
void _handle_frame(struct wl_listener *listener_ptr, __UNUSED__ void *data_ptr)
{
    view_t *view_ptr = BS_CONTAINER_OF(listener_ptr, view_t, frame_listener);
    double done = (bs_mono_nsec() - view_ptr->start_nsec) / 1e6 /
        BS_MAX(1, view_ptr->dw_ptr->cfg_ptr->live.duration_ms);
    if (1.0 <= done) {
        _view_settle(view_ptr);
        return;
    }
    group_t group = _view_group(view_ptr);
    double to = BS_MAX(0, _index(&group, view_ptr->shown_ptr));
    view_ptr->position = to + (view_ptr->from - to) * pow(1.0 - done, 3);
    _view_show(view_ptr);
    wlr_output_schedule_frame(view_ptr->wlr_output_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles the output's `destroy`: Its signals are gone. */
void _handle_output_destroy(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    view_t *view_ptr = BS_CONTAINER_OF(listener_ptr, view_t, destroy_listener);
    wlmaker_dynamic_workspaces_t *dw_ptr = view_ptr->dw_ptr;
    group_t group = _group(dw_ptr, view_ptr->wlr_output_ptr);
    _view_destroy(view_ptr);
    // Spanning workspaces get another view at the next refresh.
    for (int i = 0; i < group.size; ++i) {
        wlmtk_desktop_set_workspace_output(
            dw_ptr->server_ptr->desktop_ptr, group.workspaces[i], NULL);
    }
}

#endif  // WLMAKER_HAVE_ZONES

/* == End of dynamic_workspaces.c ========================================== */
