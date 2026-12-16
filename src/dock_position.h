/* ========================================================================= */
/**
 * @file dock_position.h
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
#ifndef __WLMAKER_DOCK_POSITION_H__
#define __WLMAKER_DOCK_POSITION_H__

#include <stdbool.h>
#include <stdint.h>

#include <libbase/libbase.h>
#include <libbase/plist.h>
#define WLR_USE_UNSTABLE
#include <wlr/util/box.h>
#undef WLR_USE_UNSTABLE

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

/**
 * Where a dock (the Dock, or the Clip) is placed: Its edge, the anchor along
 * that edge, and how far its first tile is from both. Edge and anchor also
 * tell in which direction the dock grows: Away from them.
 */
typedef struct {
    /** Edge: WLR_EDGE_LEFT, _RIGHT (vertical dock), _TOP or _BOTTOM. */
    uint32_t                  edge;
    /** Anchor: Adjacent to the edge. */
    uint32_t                  anchor;
    /** Distance from the anchor, in pixels. */
    int                       offset;
    /** Distance from the edge, in pixels. */
    int                       inset;
} wlmaker_dock_place_t;

/** @return Whether the dock at `place` is vertical (at a left/right edge). */
bool wlmaker_dock_place_vertical(wlmaker_dock_place_t place);

/** @return The corner of `place`, as a bitmask of two `enum wlr_edges`. */
uint32_t wlmaker_dock_place_corner(wlmaker_dock_place_t place);

/**
 * Computes the place for a corner, keeping the dock's orientation.
 *
 * @param corner              Bitmask of one of WLR_EDGE_LEFT, _RIGHT and one
 *                            of WLR_EDGE_TOP, _BOTTOM.
 * @param vertical
 *
 * @return The place.
 */
wlmaker_dock_place_t wlmaker_dock_place_from_corner(
    uint32_t corner, bool vertical);

/**
 * Moves the place to the other side, or the other end: All the way there.
 *
 * @param place
 * @param flip                WLR_EDGE_LEFT | _RIGHT, or _TOP | _BOTTOM.
 *
 * @return The place.
 */
wlmaker_dock_place_t wlmaker_dock_place_flip(
    wlmaker_dock_place_t place, uint32_t flip);

/**
 * Computes the box of a dock at `place`. With `length` and `depth` the size
 * of a tile, that is the box of its first tile.
 *
 * @param place
 * @param area_ptr            Area that the place's distances refer to.
 * @param length              Along the edge, in pixels.
 * @param depth               Away from the edge, in pixels.
 *
 * @return The box.
 */
struct wlr_box wlmaker_dock_place_box(
    wlmaker_dock_place_t place,
    const struct wlr_box *area_ptr,
    int length,
    int depth);

/**
 * Keeps the first tile of a dragged dock within `area_ptr`, and snaps it to
 * the sides when close.
 *
 * @param area_ptr
 * @param tile                Size of the tile.
 * @param vertical
 * @param at_edge             Whether the dock always is at an edge (the Dock):
 *                            At that of the half the tile is in.
 * @param x_ptr               Position of the tile. Updated.
 * @param y_ptr               Position of the tile. Updated.
 */
void wlmaker_dock_place_drag(
    const struct wlr_box *area_ptr,
    int tile,
    bool vertical,
    bool at_edge,
    int *x_ptr,
    int *y_ptr);

/**
 * Computes the place for a dock whose first tile is dropped at `x`, `y`: That
 * very position, when the dock fits there. It keeps its edge and anchor,
 * unless the tile is at the other side, or only there is room for the dock.
 *
 * @param from                Place the dock was dragged from.
 * @param area_ptr
 * @param tile                Size of the tile.
 * @param length              See @ref wlmaker_dock_place_box.
 * @param depth               See @ref wlmaker_dock_place_box.
 * @param x
 * @param y
 *
 * @return The place.
 */
wlmaker_dock_place_t wlmaker_dock_place_drop(
    wlmaker_dock_place_t from,
    const struct wlr_box *area_ptr,
    int tile,
    int length,
    int depth,
    int x,
    int y);

/**
 * Moves the place towards its edge and anchor, as far as needed to have the
 * dock within `area_ptr`.
 *
 * @param place
 * @param area_ptr
 * @param length              See @ref wlmaker_dock_place_box.
 * @param depth               See @ref wlmaker_dock_place_box.
 *
 * @return The place.
 */
wlmaker_dock_place_t wlmaker_dock_place_fit(
    wlmaker_dock_place_t place,
    const struct wlr_box *area_ptr,
    int length,
    int depth);

/**
 * Moves the place by the shortest way that has the dock off `other_ptr`.
 *
 * @param place_ptr           Updated on success.
 * @param area_ptr
 * @param length              See @ref wlmaker_dock_place_box.
 * @param depth               See @ref wlmaker_dock_place_box.
 * @param at_edge             Whether to move only along the edge.
 * @param other_ptr           Box of the other dock.
 *
 * @return false if there is no room for it.
 */
bool wlmaker_dock_place_avoid(
    wlmaker_dock_place_t *place_ptr,
    const struct wlr_box *area_ptr,
    int length,
    int depth,
    bool at_edge,
    const struct wlr_box *other_ptr);

/**
 * Reads `Edge`, `Anchor`, `Offset` and `Inset` from a section of the state.
 * Without the latter two, the dock is in the corner.
 *
 * @param dict_ptr
 * @param place_ptr
 *
 * @return true if edge and anchor were found and valid.
 */
bool wlmaker_dock_place_decode(
    bspl_dict_t *dict_ptr,
    wlmaker_dock_place_t *place_ptr);

/**
 * Creates a dict with all values of `place`, for storing.
 *
 * @param place
 *
 * @return The dict, or NULL on error.
 */
bspl_dict_t *wlmaker_dock_place_encode(wlmaker_dock_place_t place);

/**
 * @return Path of the file where the compositor publishes how launchers and
 *     dock-apps share the Dock and the Clip, for `wlmdock` (which leaves
 *     room for the dock-apps among its launchers) and other clients. In
 *     `$XDG_RUNTIME_DIR`, for the Wayland display `display_ptr`. NULL on
 *     error. To be free()-d.
 */
char *wlmaker_dock_layout_fname(const char *display_ptr);

/** Unit test cases. */
extern const bs_test_set_t wlmaker_dock_position_test_set;

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif /* __WLMAKER_DOCK_POSITION_H__ */
/* == End of dock_position.h =============================================== */
