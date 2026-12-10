/* ========================================================================= */
/**
 * @file mirror.h
 *
 * Shows a part of the scene graph a second time, scaled and clipped, from the
 * same buffers. The original may be disabled, as is the case for the windows
 * while the overview is open: Its clients are told to draw through the mirror.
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
#ifndef __WLMAKER_MIRROR_H__
#define __WLMAKER_MIRROR_H__

struct wlr_box;
struct wlr_scene_node;
struct wlr_scene_tree;

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

/** Forward declaration: A mirror. */
typedef struct _wlmaker_mirror_t wlmaker_mirror_t;

/**
 * Creates a mirror, showing nothing.
 *
 * @param parent_ptr
 * @param changed             Called when a client changed what is mirrored:
 *                            @ref wlmaker_mirror_update is due.
 * @param ud_ptr              Argument to `changed`.
 *
 * @return NULL on error.
 */
wlmaker_mirror_t *wlmaker_mirror_create(
    struct wlr_scene_tree *parent_ptr,
    void (*changed)(void *ud_ptr),
    void *ud_ptr);

/** Destroys the mirror. */
void wlmaker_mirror_destroy(wlmaker_mirror_t *mirror_ptr);

/**
 * @return The mirror's own node, to stack it. NULL if its parent is gone: The
 *     mirror is of no use then, and is to be destroyed.
 */
struct wlr_scene_node *wlmaker_mirror_node(wlmaker_mirror_t *mirror_ptr);

/**
 * Has the mirror show the present state of a node and what is below it.
 *
 * @param mirror_ptr
 * @param source_ptr          Its own position, and whether it is enabled, do
 *                            not matter.
 * @param x                   Where the origin of the node is shown, relative
 *                            to the mirror's parent.
 * @param y
 * @param scale_x
 * @param scale_y
 * @param clip_ptr            Nothing is shown outside. Relative to the
 *                            mirror's parent.
 */
void wlmaker_mirror_update(
    wlmaker_mirror_t *mirror_ptr,
    const struct wlr_scene_node *source_ptr,
    double x,
    double y,
    double scale_x,
    double scale_y,
    const struct wlr_box *clip_ptr);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // __WLMAKER_MIRROR_H__
/* == End of mirror.h ====================================================== */
