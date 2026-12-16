/* ========================================================================= */
/**
 * @file dock_position.c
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

#include "dock_position.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WLR_USE_UNSTABLE
#include <wlr/util/edges.h>
#undef WLR_USE_UNSTABLE

/* == Declarations ========================================================= */

/** Names of edges, as in the state file. */
static const bspl_enum_desc_t _wlmaker_dock_place_edges[] = {
    BSPL_ENUM("TOP", WLR_EDGE_TOP),
    BSPL_ENUM("BOTTOM", WLR_EDGE_BOTTOM),
    BSPL_ENUM("LEFT", WLR_EDGE_LEFT),
    BSPL_ENUM("RIGHT", WLR_EDGE_RIGHT),
    BSPL_ENUM_SENTINEL(),
};

/** Mask of the horizontal sides. */
static const uint32_t _wlmaker_dock_place_horizontal =
    WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
/** Mask of the vertical sides. */
static const uint32_t _wlmaker_dock_place_vertical_sides =
    WLR_EDGE_TOP | WLR_EDGE_BOTTOM;

/** A dragged tile this close to a side snaps to it, in pixels. */
static const int _wlmaker_dock_place_snap = 16;

static int _wlmaker_dock_place_drag_axis(
    int start, int room, bool at_side, int position);
static bool _wlmaker_dock_place_drop_axis(
    int room, int tile, int size, int position, bool far, int *distance_ptr);
static int _wlmaker_dock_place_distance(
    bspl_dict_t *dict_ptr, const char *key_ptr);

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_place_vertical(wlmaker_dock_place_t place)
{
    return 0 != (place.edge & _wlmaker_dock_place_horizontal);
}

/* ------------------------------------------------------------------------- */
uint32_t wlmaker_dock_place_corner(wlmaker_dock_place_t place)
{
    return place.edge | place.anchor;
}

/* ------------------------------------------------------------------------- */
wlmaker_dock_place_t wlmaker_dock_place_from_corner(
    uint32_t corner, bool vertical)
{
    uint32_t h = corner & _wlmaker_dock_place_horizontal;
    uint32_t v = corner & _wlmaker_dock_place_vertical_sides;
    if (vertical) return (wlmaker_dock_place_t){ .edge = h, .anchor = v };
    return (wlmaker_dock_place_t){ .edge = v, .anchor = h };
}

/* ------------------------------------------------------------------------- */
wlmaker_dock_place_t wlmaker_dock_place_flip(
    wlmaker_dock_place_t place, uint32_t flip)
{
    if (place.edge & flip) {
        place.edge ^= flip;
        place.inset = 0;
    } else {
        place.anchor ^= flip;
        place.offset = 0;
    }
    return place;
}

/* ------------------------------------------------------------------------- */
struct wlr_box wlmaker_dock_place_box(
    wlmaker_dock_place_t place,
    const struct wlr_box *area_ptr,
    int length,
    int depth)
{
    bool vertical = wlmaker_dock_place_vertical(place);
    uint32_t corner = wlmaker_dock_place_corner(place);
    int dx = vertical ? place.inset : place.offset;
    int dy = vertical ? place.offset : place.inset;
    struct wlr_box box = {
        .x = area_ptr->x + dx,
        .y = area_ptr->y + dy,
        .width = vertical ? depth : length,
        .height = vertical ? length : depth };
    if (corner & WLR_EDGE_RIGHT) {
        box.x = area_ptr->x + area_ptr->width - dx - box.width;
    }
    if (corner & WLR_EDGE_BOTTOM) {
        box.y = area_ptr->y + area_ptr->height - dy - box.height;
    }
    return box;
}

/* ------------------------------------------------------------------------- */
void wlmaker_dock_place_drag(
    const struct wlr_box *area_ptr,
    int tile,
    bool vertical,
    bool at_edge,
    int *x_ptr,
    int *y_ptr)
{
    *x_ptr = _wlmaker_dock_place_drag_axis(
        area_ptr->x, area_ptr->width - tile, at_edge && vertical, *x_ptr);
    *y_ptr = _wlmaker_dock_place_drag_axis(
        area_ptr->y, area_ptr->height - tile, at_edge && !vertical, *y_ptr);
}

/* ------------------------------------------------------------------------- */
wlmaker_dock_place_t wlmaker_dock_place_drop(
    wlmaker_dock_place_t from,
    const struct wlr_box *area_ptr,
    int tile,
    int length,
    int depth,
    int x,
    int y)
{
    bool vertical = wlmaker_dock_place_vertical(from);
    int across = vertical ? x - area_ptr->x : y - area_ptr->y;
    int along = vertical ? y - area_ptr->y : x - area_ptr->x;
    int across_room = vertical ? area_ptr->width : area_ptr->height;
    int along_room = vertical ? area_ptr->height : area_ptr->width;
    uint32_t h = _wlmaker_dock_place_horizontal;
    uint32_t v = _wlmaker_dock_place_vertical_sides;

    wlmaker_dock_place_t place = from;
    if (_wlmaker_dock_place_drop_axis(
            across_room, tile, depth, across,
            0 != (from.edge & (WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM)),
            &place.inset)) place.edge ^= vertical ? h : v;
    if (_wlmaker_dock_place_drop_axis(
            along_room, tile, length, along,
            0 != (from.anchor & (WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM)),
            &place.offset)) place.anchor ^= vertical ? v : h;
    return wlmaker_dock_place_fit(place, area_ptr, length, depth);
}

/* ------------------------------------------------------------------------- */
wlmaker_dock_place_t wlmaker_dock_place_fit(
    wlmaker_dock_place_t place,
    const struct wlr_box *area_ptr,
    int length,
    int depth)
{
    bool vertical = wlmaker_dock_place_vertical(place);
    int along_room = vertical ? area_ptr->height : area_ptr->width;
    int across_room = vertical ? area_ptr->width : area_ptr->height;
    place.offset = BS_MAX(0, BS_MIN(place.offset, along_room - length));
    place.inset = BS_MAX(0, BS_MIN(place.inset, across_room - depth));
    return place;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_place_avoid(
    wlmaker_dock_place_t *place_ptr,
    const struct wlr_box *area_ptr,
    int length,
    int depth,
    bool at_edge,
    const struct wlr_box *other_ptr)
{
    struct wlr_box box = wlmaker_dock_place_box(
        *place_ptr, area_ptr, length, depth);
    struct wlr_box overlap;
    if (!wlr_box_intersection(&overlap, &box, other_ptr)) return true;

    // To the left, right, above and below the other one.
    const struct { int dx, dy; } moves[4] = {
        { other_ptr->x - (box.x + box.width), 0 },
        { other_ptr->x + other_ptr->width - box.x, 0 },
        { 0, other_ptr->y - (box.y + box.height) },
        { 0, other_ptr->y + other_ptr->height - box.y } };
    bool vertical = wlmaker_dock_place_vertical(*place_ptr);
    uint32_t corner = wlmaker_dock_place_corner(*place_ptr);
    int best = INT_MAX;
    wlmaker_dock_place_t place = *place_ptr;
    for (size_t i = 0; i < 4; ++i) {
        if (at_edge && vertical == (0 != moves[i].dx)) continue;
        int distance = abs(moves[i].dx + moves[i].dy);
        if (distance >= best) continue;
        int dx = (corner & WLR_EDGE_RIGHT) ? -moves[i].dx : moves[i].dx;
        int dy = (corner & WLR_EDGE_BOTTOM) ? -moves[i].dy : moves[i].dy;
        wlmaker_dock_place_t p = *place_ptr;
        p.inset += vertical ? dx : dy;
        p.offset += vertical ? dy : dx;
        wlmaker_dock_place_t fit = wlmaker_dock_place_fit(
            p, area_ptr, length, depth);
        if (fit.inset != p.inset || fit.offset != p.offset) continue;
        best = distance;
        place = p;
    }
    *place_ptr = place;
    return INT_MAX != best;
}

/* ------------------------------------------------------------------------- */
bool wlmaker_dock_place_decode(
    bspl_dict_t *dict_ptr,
    wlmaker_dock_place_t *place_ptr)
{
    if (NULL == dict_ptr) return false;
    int edge, anchor;
    const char *e = bspl_dict_get_string_value(dict_ptr, "Edge");
    const char *a = bspl_dict_get_string_value(dict_ptr, "Anchor");
    if (NULL == e || NULL == a ||
        !bspl_enum_name_to_value(_wlmaker_dock_place_edges, e, &edge) ||
        !bspl_enum_name_to_value(_wlmaker_dock_place_edges, a, &anchor)) {
        return false;
    }
    wlmaker_dock_place_t p = {
        .edge = edge,
        .anchor = anchor,
        .offset = _wlmaker_dock_place_distance(dict_ptr, "Offset"),
        .inset = _wlmaker_dock_place_distance(dict_ptr, "Inset") };
    // The anchor must be adjacent to the edge.
    if (wlmaker_dock_place_vertical(p) ==
        (0 != (p.anchor & _wlmaker_dock_place_horizontal))) return false;
    *place_ptr = p;
    return true;
}

/* ------------------------------------------------------------------------- */
bspl_dict_t *wlmaker_dock_place_encode(wlmaker_dock_place_t place)
{
    const char *e = NULL, *a = NULL;
    if (!bspl_enum_value_to_name(_wlmaker_dock_place_edges, place.edge, &e) ||
        !bspl_enum_value_to_name(_wlmaker_dock_place_edges, place.anchor, &a)) {
        return NULL;
    }
    bspl_dict_t *dict_ptr = bspl_dict_create();
    if (NULL == dict_ptr) return NULL;
    char offset[16], inset[16];
    snprintf(offset, sizeof(offset), "%d", place.offset);
    snprintf(inset, sizeof(inset), "%d", place.inset);
    const struct { const char *key_ptr, *value_ptr; } values[] = {
        { "Edge", e },
        { "Anchor", a },
        { "Offset", offset },
        { "Inset", inset } };
    bool rv = true;
    for (size_t i = 0; rv && i < sizeof(values) / sizeof(values[0]); ++i) {
        bspl_string_t *s_ptr = bspl_string_create(values[i].value_ptr);
        rv = NULL != s_ptr && bspl_dict_add(
            dict_ptr, values[i].key_ptr, bspl_object_from_string(s_ptr));
        if (NULL != s_ptr) bspl_string_unref(s_ptr);
    }
    if (!rv) {
        bspl_dict_unref(dict_ptr);
        dict_ptr = NULL;
    }
    return dict_ptr;
}

/* ------------------------------------------------------------------------- */
char *wlmaker_dock_layout_fname(const char *display_ptr)
{
    const char *dir_ptr = getenv("XDG_RUNTIME_DIR");
    if (NULL == dir_ptr || '\0' == *dir_ptr) return NULL;
    if (NULL == display_ptr || '\0' == *display_ptr) display_ptr = "wayland-0";
    // An absolute WAYLAND_DISPLAY: Its name.
    const char *slash_ptr = strrchr(display_ptr, '/');
    if (NULL != slash_ptr) display_ptr = slash_ptr + 1;
    return bs_strdupf("%s/wlmaker-docks-%s.plist", dir_ptr, display_ptr);
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/**
 * See @ref wlmaker_dock_place_drag, for one axis.
 *
 * @param start               Of the area.
 * @param room                How far the tile can be from `start`.
 * @param at_side             Whether it must be at either side.
 * @param position
 *
 * @return The position.
 */
int _wlmaker_dock_place_drag_axis(
    int start, int room, bool at_side, int position)
{
    int distance = position - start;
    int snap = at_side ? room / 2 : _wlmaker_dock_place_snap;
    if (distance <= snap) return start;
    if (at_side || room - distance <= snap) return start + BS_MAX(0, room);
    return position;
}

/* ------------------------------------------------------------------------- */
/**
 * See @ref wlmaker_dock_place_drop, for one axis.
 *
 * @param room                Size of the area.
 * @param tile
 * @param size                Size of the dock.
 * @param position            Of the tile, from the area's start.
 * @param far                 Whether the dock is at the area's far side.
 * @param distance_ptr        Distance from the dock's side. Set.
 *
 * @return Whether the dock goes to the other side.
 */
bool _wlmaker_dock_place_drop_axis(
    int room, int tile, int size, int position, bool far, int *distance_ptr)
{
    int far_position = room - tile - position;
    int distance = far ? far_position : position;
    int other = far ? position : far_position;
    bool flip = (0 >= other && 0 < distance) ||
        (distance + size > room && other + size <= room);
    *distance_ptr = flip ? other : distance;
    return flip;
}

/* ------------------------------------------------------------------------- */
/** @return The distance stored at `key_ptr`. 0 if there is none. */
int _wlmaker_dock_place_distance(
    bspl_dict_t *dict_ptr, const char *key_ptr)
{
    const char *s_ptr = bspl_dict_get_string_value(dict_ptr, key_ptr);
    uint64_t value;
    if (NULL == s_ptr || !bs_strconvert_uint64(s_ptr, &value, 10) ||
        UINT16_MAX < value) return 0;
    return value;
}

/* == Unit tests =========================================================== */

static void test_flip(bs_test_t *test_ptr);
static void test_drag(bs_test_t *test_ptr);
static void test_drop(bs_test_t *test_ptr);
static void test_fit(bs_test_t *test_ptr);
static void test_avoid(bs_test_t *test_ptr);
static void test_codec(bs_test_t *test_ptr);

/** Test cases. */
static const bs_test_case_t _wlmaker_dock_position_test_cases[] = {
    { true, "flip", test_flip },
    { true, "drag", test_drag },
    { true, "drop", test_drop },
    { true, "fit", test_fit },
    { true, "avoid", test_avoid },
    { true, "codec", test_codec },
    BS_TEST_CASE_SENTINEL()
};

const bs_test_set_t wlmaker_dock_position_test_set = BS_TEST_SET(
    true, "dock_position", _wlmaker_dock_position_test_cases);

/** Area of the tests: An output right of another, with a shelf at the top. */
static const struct wlr_box _test_area = {
    .x = 1000, .y = 100, .width = 800, .height = 600 };

/** Verifies all values of a place. */
#define _TEST_VERIFY_PLACE(_test_ptr, _edge, _anchor, _offset, _inset, _p) { \
        wlmaker_dock_place_t _place = (_p);                             \
        BS_TEST_VERIFY_EQ(_test_ptr, (uint32_t)(_edge), _place.edge);   \
        BS_TEST_VERIFY_EQ(_test_ptr, (uint32_t)(_anchor), _place.anchor); \
        BS_TEST_VERIFY_EQ(_test_ptr, _offset, _place.offset);           \
        BS_TEST_VERIFY_EQ(_test_ptr, _inset, _place.inset);             \
    }

/* ------------------------------------------------------------------------- */
/** To the other side or end: The distance from the kept one stays. */
void test_flip(bs_test_t *test_ptr)
{
    wlmaker_dock_place_t p = { WLR_EDGE_LEFT, WLR_EDGE_TOP, 30, 40 };
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_RIGHT, WLR_EDGE_TOP, 30, 0,
        wlmaker_dock_place_flip(p, WLR_EDGE_LEFT | WLR_EDGE_RIGHT));
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_LEFT, WLR_EDGE_BOTTOM, 0, 40,
        wlmaker_dock_place_flip(p, WLR_EDGE_TOP | WLR_EDGE_BOTTOM));
}

/* ------------------------------------------------------------------------- */
/** The dragged tile stays on the output, and snaps to the sides. */
void test_drag(bs_test_t *test_ptr)
{
    int x, y;

    // Free: Stays there.
    x = 1200; y = 300;
    wlmaker_dock_place_drag(&_test_area, 64, true, false, &x, &y);
    BS_TEST_VERIFY_EQ(test_ptr, 1200, x);
    BS_TEST_VERIFY_EQ(test_ptr, 300, y);

    // Close to a corner, then beyond the opposite one.
    x = 1016; y = 110;
    wlmaker_dock_place_drag(&_test_area, 64, true, false, &x, &y);
    BS_TEST_VERIFY_EQ(test_ptr, 1000, x);
    BS_TEST_VERIFY_EQ(test_ptr, 100, y);
    x = 1790; y = 900;
    wlmaker_dock_place_drag(&_test_area, 64, true, false, &x, &y);
    BS_TEST_VERIFY_EQ(test_ptr, 1800 - 64, x);
    BS_TEST_VERIFY_EQ(test_ptr, 700 - 64, y);

    // At an edge: The one of the half it is in.
    x = 1300; y = 300;
    wlmaker_dock_place_drag(&_test_area, 64, true, true, &x, &y);
    BS_TEST_VERIFY_EQ(test_ptr, 1000, x);
    BS_TEST_VERIFY_EQ(test_ptr, 300, y);
    x = 1500;
    wlmaker_dock_place_drag(&_test_area, 64, true, true, &x, &y);
    BS_TEST_VERIFY_EQ(test_ptr, 1800 - 64, x);
    x = 1500; y = 300;
    wlmaker_dock_place_drag(&_test_area, 64, false, true, &x, &y);
    BS_TEST_VERIFY_EQ(test_ptr, 1500, x);
    BS_TEST_VERIFY_EQ(test_ptr, 100, y);
}

/* ------------------------------------------------------------------------- */
/** Dropped, the first tile stays where it is, with the dock on the output. */
void test_drop(bs_test_t *test_ptr)
{
    wlmaker_dock_place_t from = { WLR_EDGE_LEFT, WLR_EDGE_TOP, 0, 0 };

    // Room for it: Keeps growing to the bottom right.
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_LEFT, WLR_EDGE_TOP, 200, 300,
        wlmaker_dock_place_drop(
            from, &_test_area, 64, 256, 128, 1300, 300));
    // No room below, but above.
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_LEFT, WLR_EDGE_BOTTOM, 136, 300,
        wlmaker_dock_place_drop(
            from, &_test_area, 64, 256, 128, 1300, 500));
    // Not at the right, but at the left.
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_RIGHT, WLR_EDGE_TOP, 200, 36,
        wlmaker_dock_place_drop(
            from, &_test_area, 64, 256, 128, 1700, 300));
    // In the other corner: Anchored there, though there is room.
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_RIGHT, WLR_EDGE_BOTTOM, 0, 0,
        wlmaker_dock_place_drop(
            from, &_test_area, 64, 64, 64, 1800 - 64, 700 - 64));
    // Room neither above nor below: Moves up, as far as needed.
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_LEFT, WLR_EDGE_TOP, 88, 0,
        wlmaker_dock_place_drop(
            from, &_test_area, 64, 512, 64, 1000, 350));

    // A horizontal one stays horizontal.
    from = (wlmaker_dock_place_t){ WLR_EDGE_BOTTOM, WLR_EDGE_RIGHT, 0, 0 };
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_TOP, WLR_EDGE_RIGHT, 336, 0,
        wlmaker_dock_place_drop(
            from, &_test_area, 64, 256, 64, 1400, 100));
}

/* ------------------------------------------------------------------------- */
/** A dock that grew, or an output that shrank: Moves towards its corner. */
void test_fit(bs_test_t *test_ptr)
{
    wlmaker_dock_place_t p = { WLR_EDGE_RIGHT, WLR_EDGE_TOP, 500, 100 };
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_RIGHT, WLR_EDGE_TOP, 500, 100,
        wlmaker_dock_place_fit(p, &_test_area, 64, 64));
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_RIGHT, WLR_EDGE_TOP, 88, 100,
        wlmaker_dock_place_fit(p, &_test_area, 512, 64));
    _TEST_VERIFY_PLACE(
        test_ptr, WLR_EDGE_RIGHT, WLR_EDGE_TOP, 0, 0,
        wlmaker_dock_place_fit(p, &_test_area, 1000, 1000));
}

/* ------------------------------------------------------------------------- */
/** Two docks don't overlap. */
void test_avoid(bs_test_t *test_ptr)
{
    // At the left edge, 128 from the top, 256 long.
    struct wlr_box other = { .x = 1000, .y = 228, .width = 64, .height = 256 };
    wlmaker_dock_place_t p;

    // No overlap: Stays.
    p = (wlmaker_dock_place_t){ WLR_EDGE_LEFT, WLR_EDGE_TOP, 0, 0 };
    BS_TEST_VERIFY_TRUE(test_ptr, wlmaker_dock_place_avoid(
                            &p, &_test_area, 128, 64, false, &other));
    _TEST_VERIFY_PLACE(test_ptr, WLR_EDGE_LEFT, WLR_EDGE_TOP, 0, 0, p);

    // Up is the shortest. From the bottom, the distance grows.
    p = (wlmaker_dock_place_t){ WLR_EDGE_LEFT, WLR_EDGE_TOP, 20, 0 };
    BS_TEST_VERIFY_TRUE(test_ptr, wlmaker_dock_place_avoid(
                            &p, &_test_area, 128, 64, false, &other));
    _TEST_VERIFY_PLACE(test_ptr, WLR_EDGE_LEFT, WLR_EDGE_TOP, 0, 0, p);
    p = (wlmaker_dock_place_t){ WLR_EDGE_LEFT, WLR_EDGE_BOTTOM, 452, 0 };
    BS_TEST_VERIFY_TRUE(test_ptr, wlmaker_dock_place_avoid(
                            &p, &_test_area, 128, 64, false, &other));
    _TEST_VERIFY_PLACE(test_ptr, WLR_EDGE_LEFT, WLR_EDGE_BOTTOM, 472, 0, p);

    // No room above: Beside, or below for one that stays at the edge.
    p = (wlmaker_dock_place_t){ WLR_EDGE_LEFT, WLR_EDGE_TOP, 20, 0 };
    BS_TEST_VERIFY_TRUE(test_ptr, wlmaker_dock_place_avoid(
                            &p, &_test_area, 192, 64, false, &other));
    _TEST_VERIFY_PLACE(test_ptr, WLR_EDGE_LEFT, WLR_EDGE_TOP, 20, 64, p);
    p = (wlmaker_dock_place_t){ WLR_EDGE_LEFT, WLR_EDGE_TOP, 20, 0 };
    BS_TEST_VERIFY_TRUE(test_ptr, wlmaker_dock_place_avoid(
                            &p, &_test_area, 192, 64, true, &other));
    _TEST_VERIFY_PLACE(test_ptr, WLR_EDGE_LEFT, WLR_EDGE_TOP, 384, 0, p);

    // No room at that edge.
    p = (wlmaker_dock_place_t){ WLR_EDGE_LEFT, WLR_EDGE_TOP, 20, 0 };
    BS_TEST_VERIFY_FALSE(test_ptr, wlmaker_dock_place_avoid(
                             &p, &_test_area, 256, 64, true, &other));
    _TEST_VERIFY_PLACE(test_ptr, WLR_EDGE_LEFT, WLR_EDGE_TOP, 20, 0, p);
}

/* ------------------------------------------------------------------------- */
/** Decodes and encodes places. */
void test_codec(bs_test_t *test_ptr)
{
    bspl_object_t *o = bspl_create_object_from_plist_string(
        "{ Edge = RIGHT; Anchor = BOTTOM; }");
    wlmaker_dock_place_t p = { .offset = 1, .inset = 2 };
    BS_TEST_VERIFY_TRUE(
        test_ptr, wlmaker_dock_place_decode(bspl_dict_from_object(o), &p));
    _TEST_VERIFY_PLACE(test_ptr, WLR_EDGE_RIGHT, WLR_EDGE_BOTTOM, 0, 0, p);
    bspl_object_unref(o);

    // The anchor must be adjacent.
    o = bspl_create_object_from_plist_string("{ Edge = RIGHT; Anchor = LEFT; }");
    BS_TEST_VERIFY_FALSE(
        test_ptr, wlmaker_dock_place_decode(bspl_dict_from_object(o), &p));
    bspl_object_unref(o);

    // Distances that are none: In the corner.
    o = bspl_create_object_from_plist_string(
        "{ Edge = LEFT; Anchor = TOP; Offset = \"-5\"; Inset = far; }");
    BS_TEST_VERIFY_TRUE(
        test_ptr, wlmaker_dock_place_decode(bspl_dict_from_object(o), &p));
    _TEST_VERIFY_PLACE(test_ptr, WLR_EDGE_LEFT, WLR_EDGE_TOP, 0, 0, p);
    bspl_object_unref(o);

    bspl_dict_t *d = wlmaker_dock_place_encode(
        (wlmaker_dock_place_t){ WLR_EDGE_LEFT, WLR_EDGE_TOP, 120, 7 });
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, d);
    BS_TEST_VERIFY_STREQ(test_ptr, "LEFT",
                         bspl_dict_get_string_value(d, "Edge"));
    BS_TEST_VERIFY_STREQ(test_ptr, "TOP",
                         bspl_dict_get_string_value(d, "Anchor"));
    BS_TEST_VERIFY_STREQ(test_ptr, "120",
                         bspl_dict_get_string_value(d, "Offset"));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmaker_dock_place_decode(d, &p));
    _TEST_VERIFY_PLACE(test_ptr, WLR_EDGE_LEFT, WLR_EDGE_TOP, 120, 7, p);
    bspl_dict_unref(d);
}

/* == End of dock_position.c =============================================== */
