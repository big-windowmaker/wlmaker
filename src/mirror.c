/* ========================================================================= */
/**
 * @file mirror.c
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

#include "mirror.h"

#include <libbase/libbase.h>
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <wayland-server-core.h>

#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/util/transform.h>
#undef WLR_USE_UNSTABLE

#include "toolkit/toolkit.h"

/* == Declarations ========================================================= */

/** Mirrors a rectangle or a buffer of the source. */
typedef struct {
    /** Back-link. */
    wlmaker_mirror_t          *mirror_ptr;
    /** The rectangle of the mirror. NULL if this is a buffer. */
    struct wlr_scene_rect     *rect_ptr;
    /** The buffer of the mirror. NULL if this is a rectangle. */
    struct wlr_scene_buffer   *buffer_ptr;

    /** The mirrored buffer node. NULL if none. */
    struct wlr_scene_buffer   *source_ptr;
    /** The surface it shows. NULL if none. */
    struct wlr_surface        *surface_ptr;
    /** What it had last. Locked: No other buffer gets the same address. */
    struct wlr_buffer         *content_ptr;
    /** Listener for `destroy` of @ref leaf_t::source_ptr. */
    struct wl_listener        source_destroy_listener;
    /** Listener for `commit` of @ref leaf_t::surface_ptr. */
    struct wl_listener        commit_listener;
    /** Listener for `frame_done` of @ref leaf_t::buffer_ptr. */
    struct wl_listener        frame_done_listener;
} leaf_t;

/** State of the mirror. */
struct _wlmaker_mirror_t {
    /** Holds the leaves' nodes. NULL if destroyed along with the parent. */
    struct wlr_scene_tree     *tree_ptr;
    /** Listener for `destroy` of @ref _wlmaker_mirror_t::tree_ptr. */
    struct wl_listener        tree_destroy_listener;
    /** See @ref wlmaker_mirror_create. */
    void (*changed)(void *ud_ptr);
    /** Argument to @ref _wlmaker_mirror_t::changed. */
    void                      *ud_ptr;
    /** The leaves, from the bottom. */
    leaf_t                    **leaves_ptr;
    /** Number of leaves. */
    size_t                    size;
    /** Number of elements at @ref _wlmaker_mirror_t::leaves_ptr. */
    size_t                    allocated;
};

/** Where an update is. */
typedef struct {
    /** The mirror. */
    wlmaker_mirror_t          *mirror_ptr;
    /** See @ref wlmaker_mirror_update. */
    double                    x;
    /** See @ref wlmaker_mirror_update. */
    double                    y;
    /** See @ref wlmaker_mirror_update. */
    double                    scale_x;
    /** See @ref wlmaker_mirror_update. */
    double                    scale_y;
    /** See @ref wlmaker_mirror_update. */
    const struct wlr_box      *clip_ptr;
    /** The next leaf. */
    size_t                    next;
} update_t;

static void _walk(
    update_t *update_ptr,
    const struct wlr_scene_tree *tree_ptr,
    int x,
    int y);
static leaf_t *_leaf(
    wlmaker_mirror_t *mirror_ptr,
    size_t i,
    bool is_rect);
static void _leaf_destroy(leaf_t *leaf_ptr);
static void _leaf_set_source(
    leaf_t *leaf_ptr,
    struct wlr_scene_buffer *source_ptr);
static void _truncate(wlmaker_mirror_t *mirror_ptr, size_t size);

static void _handle_tree_destroy(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_source_destroy(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _handle_commit(struct wl_listener *listener_ptr, void *data_ptr);
static void _handle_frame_done(
    struct wl_listener *listener_ptr,
    void *data_ptr);

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmaker_mirror_t *wlmaker_mirror_create(
    struct wlr_scene_tree *parent_ptr,
    void (*changed)(void *ud_ptr),
    void *ud_ptr)
{
    wlmaker_mirror_t *mirror_ptr = logged_calloc(1, sizeof(*mirror_ptr));
    if (NULL == mirror_ptr) return NULL;
    mirror_ptr->changed = changed;
    mirror_ptr->ud_ptr = ud_ptr;
    mirror_ptr->tree_ptr = wlr_scene_tree_create(parent_ptr);
    if (NULL == mirror_ptr->tree_ptr) {
        free(mirror_ptr);
        return NULL;
    }
    wlmtk_util_connect_listener_signal(
        &mirror_ptr->tree_ptr->node.events.destroy,
        &mirror_ptr->tree_destroy_listener,
        _handle_tree_destroy);
    return mirror_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmaker_mirror_destroy(wlmaker_mirror_t *mirror_ptr)
{
    if (NULL == mirror_ptr) return;
    if (NULL != mirror_ptr->tree_ptr) {
        wlr_scene_node_destroy(&mirror_ptr->tree_ptr->node);
    }
    free(mirror_ptr->leaves_ptr);
    free(mirror_ptr);
}

/* ------------------------------------------------------------------------- */
struct wlr_scene_node *wlmaker_mirror_node(wlmaker_mirror_t *mirror_ptr)
{
    return NULL != mirror_ptr->tree_ptr ? &mirror_ptr->tree_ptr->node : NULL;
}

/* ------------------------------------------------------------------------- */
void wlmaker_mirror_update(
    wlmaker_mirror_t *mirror_ptr,
    const struct wlr_scene_node *source_ptr,
    double x,
    double y,
    double scale_x,
    double scale_y,
    const struct wlr_box *clip_ptr)
{
    if (NULL == mirror_ptr->tree_ptr) return;
    update_t update = {
        .mirror_ptr = mirror_ptr,
        .x = x,
        .y = y,
        .scale_x = scale_x,
        .scale_y = scale_y,
        .clip_ptr = clip_ptr
    };
    if (NULL != source_ptr && WLR_SCENE_NODE_TREE == source_ptr->type) {
        _walk(&update,
              BS_CONTAINER_OF(source_ptr, const struct wlr_scene_tree, node),
              0, 0);
    }
    _truncate(mirror_ptr, update.next);
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/** Returns the box a part of the source is shown at. */
static struct wlr_box _scaled(
    const update_t *update_ptr,
    int x,
    int y,
    int width,
    int height)
{
    struct wlr_box box = {
        .x = (int)lround(update_ptr->x + x * update_ptr->scale_x),
        .y = (int)lround(update_ptr->y + y * update_ptr->scale_y)
    };
    box.width = (int)lround(
        update_ptr->x + (x + width) * update_ptr->scale_x) - box.x;
    box.height = (int)lround(
        update_ptr->y + (y + height) * update_ptr->scale_y) - box.y;
    return box;
}

/* ------------------------------------------------------------------------- */
/** Updates the leaf mirroring a rectangle. */
static void _update_rect(
    const update_t *update_ptr,
    leaf_t *leaf_ptr,
    const struct wlr_scene_rect *source_ptr,
    int x,
    int y)
{
    struct wlr_box box = _scaled(
        update_ptr, x, y, source_ptr->width, source_ptr->height);
    bool shown = wlr_box_intersection(&box, &box, update_ptr->clip_ptr);
    wlr_scene_node_set_enabled(&leaf_ptr->rect_ptr->node, shown);
    if (!shown) return;
    wlr_scene_node_set_position(&leaf_ptr->rect_ptr->node, box.x, box.y);
    wlr_scene_rect_set_size(leaf_ptr->rect_ptr, box.width, box.height);
    wlr_scene_rect_set_color(leaf_ptr->rect_ptr, source_ptr->color);
}

/* ------------------------------------------------------------------------- */
/**
 * Returns the part of the source's buffer that is shown.
 *
 * @param source_ptr
 * @param box_ptr             Where all of it would be.
 * @param shown_ptr           The part of this that is shown.
 */
static struct wlr_fbox _source_box(
    const struct wlr_scene_buffer *source_ptr,
    const struct wlr_box *box_ptr,
    const struct wlr_box *shown_ptr)
{
    struct wlr_fbox src = source_ptr->src_box;
    int width = source_ptr->buffer->width;
    int height = source_ptr->buffer->height;
    if (wlr_fbox_empty(&src)) {
        src = (struct wlr_fbox){ .width = width, .height = height };
    }
    if (wlr_box_equal(box_ptr, shown_ptr)) return src;

    // The box is in the buffer's coordinates, before its transform.
    wlr_fbox_transform(&src, &src, source_ptr->transform, width, height);
    double rx = src.width / box_ptr->width;
    double ry = src.height / box_ptr->height;
    src.x += (shown_ptr->x - box_ptr->x) * rx;
    src.y += (shown_ptr->y - box_ptr->y) * ry;
    src.width = shown_ptr->width * rx;
    src.height = shown_ptr->height * ry;
    wlr_output_transform_coords(source_ptr->transform, &width, &height);
    wlr_fbox_transform(
        &src, &src, wlr_output_transform_invert(source_ptr->transform),
        width, height);
    return src;
}

/* ------------------------------------------------------------------------- */
/** Updates the leaf mirroring a buffer. */
static void _update_buffer(
    const update_t *update_ptr,
    leaf_t *leaf_ptr,
    struct wlr_scene_buffer *source_ptr,
    int x,
    int y)
{
    _leaf_set_source(leaf_ptr, source_ptr);
    struct wlr_scene_buffer *buffer_ptr = leaf_ptr->buffer_ptr;
    int width = source_ptr->dst_width, height = source_ptr->dst_height;
    if (NULL != source_ptr->buffer && 0 == width && 0 == height) {
        width = source_ptr->buffer->width;
        height = source_ptr->buffer->height;
        wlr_output_transform_coords(source_ptr->transform, &width, &height);
    }
    struct wlr_box shown, box = _scaled(update_ptr, x, y, width, height);
    bool enabled = NULL != source_ptr->buffer &&
        wlr_box_intersection(&shown, &box, update_ptr->clip_ptr);
    wlr_scene_node_set_enabled(&buffer_ptr->node, enabled);
    if (!enabled) return;

    struct wlr_fbox src = _source_box(source_ptr, &box, &shown);
    wlr_scene_node_set_position(&buffer_ptr->node, shown.x, shown.y);
    wlr_scene_buffer_set_transform(buffer_ptr, source_ptr->transform);
    wlr_scene_buffer_set_dest_size(buffer_ptr, shown.width, shown.height);
    wlr_scene_buffer_set_source_box(buffer_ptr, &src);
    wlr_scene_buffer_set_opacity(buffer_ptr, source_ptr->opacity);
    wlr_scene_buffer_set_transfer_function(
        buffer_ptr, source_ptr->transfer_function);
    wlr_scene_buffer_set_primaries(buffer_ptr, source_ptr->primaries);
    wlr_scene_buffer_set_color_encoding(
        buffer_ptr, source_ptr->color_encoding);
    wlr_scene_buffer_set_color_range(buffer_ptr, source_ptr->color_range);
}

/* ------------------------------------------------------------------------- */
/** Updates the leaves for all that is below `tree_ptr`, which is at (x, y). */
void _walk(
    update_t *update_ptr,
    const struct wlr_scene_tree *tree_ptr,
    int x,
    int y)
{
    struct wlr_scene_node *node_ptr;
    wl_list_for_each(node_ptr, &tree_ptr->children, link) {
        if (!node_ptr->enabled) continue;
        int nx = x + node_ptr->x, ny = y + node_ptr->y;
        if (WLR_SCENE_NODE_TREE == node_ptr->type) {
            _walk(update_ptr,
                  BS_CONTAINER_OF(node_ptr, struct wlr_scene_tree, node),
                  nx, ny);
            continue;
        }
        bool is_rect = WLR_SCENE_NODE_RECT == node_ptr->type;
        leaf_t *leaf_ptr = _leaf(
            update_ptr->mirror_ptr, update_ptr->next, is_rect);
        if (NULL == leaf_ptr) return;
        ++update_ptr->next;
        if (is_rect) {
            _update_rect(update_ptr, leaf_ptr,
                         wlr_scene_rect_from_node(node_ptr), nx, ny);
        } else {
            _update_buffer(update_ptr, leaf_ptr,
                           wlr_scene_buffer_from_node(node_ptr), nx, ny);
        }
    }
}

/* ------------------------------------------------------------------------- */
/** Returns the leaf at `i`, adding it if needed. NULL if out of memory. */
leaf_t *_leaf(wlmaker_mirror_t *mirror_ptr, size_t i, bool is_rect)
{
    if (i < mirror_ptr->size) {
        leaf_t *leaf_ptr = mirror_ptr->leaves_ptr[i];
        if (is_rect == (NULL != leaf_ptr->rect_ptr)) return leaf_ptr;
        // The nodes are stacked in the order they were created.
        _truncate(mirror_ptr, i);
    }

    if (i >= mirror_ptr->allocated) {
        size_t allocated = 2 * mirror_ptr->allocated + 8;
        leaf_t **leaves_ptr = realloc(
            mirror_ptr->leaves_ptr, allocated * sizeof(*leaves_ptr));
        if (NULL == leaves_ptr) return NULL;
        mirror_ptr->leaves_ptr = leaves_ptr;
        mirror_ptr->allocated = allocated;
    }
    leaf_t *leaf_ptr = logged_calloc(1, sizeof(*leaf_ptr));
    if (NULL == leaf_ptr) return NULL;
    leaf_ptr->mirror_ptr = mirror_ptr;
    if (is_rect) {
        static const float black[4] = { 0, 0, 0, 1 };
        leaf_ptr->rect_ptr = wlr_scene_rect_create(
            mirror_ptr->tree_ptr, 0, 0, black);
    } else {
        leaf_ptr->buffer_ptr = wlr_scene_buffer_create(
            mirror_ptr->tree_ptr, NULL);
    }
    if (NULL == leaf_ptr->rect_ptr && NULL == leaf_ptr->buffer_ptr) {
        free(leaf_ptr);
        return NULL;
    }
    if (!is_rect) {
        wlmtk_util_connect_listener_signal(
            &leaf_ptr->buffer_ptr->events.frame_done,
            &leaf_ptr->frame_done_listener,
            _handle_frame_done);
    }
    mirror_ptr->leaves_ptr[i] = leaf_ptr;
    mirror_ptr->size = i + 1;
    return leaf_ptr;
}

/* ------------------------------------------------------------------------- */
/** Destroys a leaf. */
void _leaf_destroy(leaf_t *leaf_ptr)
{
    _leaf_set_source(leaf_ptr, NULL);
    if (NULL != leaf_ptr->buffer_ptr) {
        wlmtk_util_disconnect_listener(&leaf_ptr->frame_done_listener);
        wlr_scene_node_destroy(&leaf_ptr->buffer_ptr->node);
    } else {
        wlr_scene_node_destroy(&leaf_ptr->rect_ptr->node);
    }
    free(leaf_ptr);
}

/* ------------------------------------------------------------------------- */
/** Has the leaf mirror a buffer node, and its present buffer. NULL: None. */
void _leaf_set_source(leaf_t *leaf_ptr, struct wlr_scene_buffer *source_ptr)
{
    if (leaf_ptr->source_ptr != source_ptr) {
        if (NULL != leaf_ptr->surface_ptr) {
            wlmtk_util_disconnect_listener(&leaf_ptr->commit_listener);
            leaf_ptr->surface_ptr = NULL;
        }
        if (NULL != leaf_ptr->source_ptr) {
            wlmtk_util_disconnect_listener(
                &leaf_ptr->source_destroy_listener);
        }
        leaf_ptr->source_ptr = source_ptr;
        struct wlr_scene_surface *scene_surface_ptr = NULL;
        if (NULL != source_ptr) {
            wlmtk_util_connect_listener_signal(
                &source_ptr->node.events.destroy,
                &leaf_ptr->source_destroy_listener,
                _handle_source_destroy);
            scene_surface_ptr = wlr_scene_surface_try_from_buffer(source_ptr);
        }
        if (NULL != scene_surface_ptr) {
            leaf_ptr->surface_ptr = scene_surface_ptr->surface;
            wlmtk_util_connect_listener_signal(
                &leaf_ptr->surface_ptr->events.commit,
                &leaf_ptr->commit_listener,
                _handle_commit);
        }
    }

    struct wlr_buffer *content_ptr =
        NULL != source_ptr ? source_ptr->buffer : NULL;
    if (leaf_ptr->content_ptr == content_ptr) return;
    if (NULL != content_ptr) wlr_buffer_lock(content_ptr);
    if (NULL != leaf_ptr->content_ptr) {
        wlr_buffer_unlock(leaf_ptr->content_ptr);
    }
    leaf_ptr->content_ptr = content_ptr;
    if (NULL != leaf_ptr->buffer_ptr) {
        wlr_scene_buffer_set_buffer(leaf_ptr->buffer_ptr, content_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** Destroys the leaves from the one at `size`. */
void _truncate(wlmaker_mirror_t *mirror_ptr, size_t size)
{
    while (mirror_ptr->size > size) {
        _leaf_destroy(mirror_ptr->leaves_ptr[--mirror_ptr->size]);
    }
}

/* ------------------------------------------------------------------------- */
/** Handles `destroy` of the mirror's tree: Its leaves go first. */
void _handle_tree_destroy(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmaker_mirror_t *mirror_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmaker_mirror_t, tree_destroy_listener);
    wlmtk_util_disconnect_listener(&mirror_ptr->tree_destroy_listener);
    _truncate(mirror_ptr, 0);
    mirror_ptr->tree_ptr = NULL;
}

/* ------------------------------------------------------------------------- */
/** Handles `destroy` of the source: The leaf keeps what it last had. */
void _handle_source_destroy(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    leaf_t *leaf_ptr = BS_CONTAINER_OF(
        listener_ptr, leaf_t, source_destroy_listener);
    wlmtk_util_disconnect_listener(&leaf_ptr->source_destroy_listener);
    if (NULL != leaf_ptr->surface_ptr) {
        wlmtk_util_disconnect_listener(&leaf_ptr->commit_listener);
        leaf_ptr->surface_ptr = NULL;
    }
    leaf_ptr->source_ptr = NULL;
    leaf_ptr->mirror_ptr->changed(leaf_ptr->mirror_ptr->ud_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles `commit` of the surface: The client may draw into the same buffer. */
void _handle_commit(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    leaf_t *leaf_ptr = BS_CONTAINER_OF(listener_ptr, leaf_t, commit_listener);
    struct wlr_buffer *content_ptr = leaf_ptr->source_ptr->buffer;
    if (NULL != content_ptr && leaf_ptr->content_ptr == content_ptr) {
        wlr_scene_buffer_set_buffer_with_damage(
            leaf_ptr->buffer_ptr, content_ptr,
            &leaf_ptr->surface_ptr->buffer_damage);
    }
    leaf_ptr->mirror_ptr->changed(leaf_ptr->mirror_ptr->ud_ptr);
}

/* ------------------------------------------------------------------------- */
/** Handles `frame_done` of the mirror: The client may draw its next frame. */
void _handle_frame_done(struct wl_listener *listener_ptr, void *data_ptr)
{
    leaf_t *leaf_ptr = BS_CONTAINER_OF(
        listener_ptr, leaf_t, frame_done_listener);
    if (NULL == leaf_ptr->source_ptr) return;
    wlr_scene_buffer_send_frame_done(leaf_ptr->source_ptr, data_ptr);
}

/* == End of mirror.c ====================================================== */

