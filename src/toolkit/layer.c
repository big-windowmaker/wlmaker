/* ========================================================================= */
/**
 * @file layer.c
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

#include "layer.h"

#include <libbase/libbase.h>
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wayland-util.h>  // IWYU pragma: keep
#define WLR_USE_UNSTABLE
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/edges.h>
#undef WLR_USE_UNSTABLE

#include "container.h"
#include "output_tracker.h"
#include "panel.h"
#include "test.h"  // IWYU pragma: keep

/* == Declarations ========================================================= */

/** State of a layer, covering multiple outputs. */
struct _wlmtk_layer_t {
    /** Super class of the layer. */
    wlmtk_container_t         super_container;
    /** Tracks the outputs. */
    wlmtk_output_tracker_t    *output_tracker_ptr;

    /** The output layout. */
    struct wlr_output_layout  *wlr_output_layout_ptr;
    /** Set in @ref wlmtk_layer_destroy: Panels are not moved to an output. */
    bool                      destroying;
};

/** State of the layer on the given output. */
struct _wlmtk_layer_output_t {
    /** Panels. Holds nodes at @ref wlmtk_panel_t::dlnode. */
    bs_dllist_t               panels;

    /** Back-link to the layer. */
    wlmtk_layer_t             *layer_ptr;
    /** The output. TODO(kaeser@gubbe.ch): Remove after refactor. */
    struct wlr_output         *wlr_output_ptr;
};

static void _wlmtk_layer_output_remove_dlnode_panel(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr);
static void _wlmtk_layer_output_add_panel(
    wlmtk_layer_output_t *layer_output_ptr,
    wlmtk_panel_t *panel_ptr);
static void _wlmtk_layer_output_remove_panel(
    wlmtk_layer_output_t *layer_output_ptr,
    wlmtk_panel_t *panel_ptr);

static void *_wlmtk_layer_output_create(
    struct wlr_output *wlr_output_ptr,
    void *ud_ptr);
static void _wlmtk_layer_output_update(
    struct wlr_output *wlr_output_ptr,
    void *ud_ptr,
    void *output_ptr);
static void _wlmtk_layer_output_destroy(
    struct wlr_output *wlr_output_ptr,
    void *ud_ptr,
    void *output_ptr);

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmtk_layer_t *wlmtk_layer_create(
    struct wlr_output_layout *wlr_output_layout_ptr)
{
    wlmtk_layer_t *layer_ptr = logged_calloc(1, sizeof(wlmtk_layer_t));
    if (NULL == layer_ptr) return NULL;
    layer_ptr->wlr_output_layout_ptr = wlr_output_layout_ptr;

    if (!wlmtk_container_init(&layer_ptr->super_container)) {
        wlmtk_layer_destroy(layer_ptr);
        return NULL;
    }

    layer_ptr->wlr_output_layout_ptr = wlr_output_layout_ptr;
    layer_ptr->output_tracker_ptr = wlmtk_output_tracker_create(
        wlr_output_layout_ptr,
        layer_ptr,
        _wlmtk_layer_output_create,
        _wlmtk_layer_output_update,
        _wlmtk_layer_output_destroy);

    return layer_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_layer_destroy(wlmtk_layer_t *layer_ptr)
{
    layer_ptr->destroying = true;
    if (NULL != layer_ptr->output_tracker_ptr) {
        wlmtk_output_tracker_destroy(layer_ptr->output_tracker_ptr);
        layer_ptr->output_tracker_ptr = NULL;
    }

    BS_ASSERT(bs_dllist_empty(&layer_ptr->super_container.elements));
    wlmtk_container_fini(&layer_ptr->super_container);
    free(layer_ptr);
}

/* ------------------------------------------------------------------------- */
wlmtk_element_t *wlmtk_layer_element(wlmtk_layer_t *layer_ptr)
{
    return &layer_ptr->super_container.super_element;
}

/* ------------------------------------------------------------------------- */
bool wlmtk_layer_add_panel(
    wlmtk_layer_t *layer_ptr,
    wlmtk_panel_t *panel_ptr,
    struct wlr_output *wlr_output_ptr)
{
    BS_ASSERT(NULL == wlmtk_panel_get_layer(panel_ptr));

    wlmtk_layer_output_t *layer_output_ptr = wlmtk_output_tracker_get_output(
        layer_ptr->output_tracker_ptr,
        wlr_output_ptr);
    if (NULL == layer_output_ptr) {
        bs_log(BS_WARNING, "Layer %p does not contain output %p",
               layer_ptr, wlr_output_ptr);
        return false;
    }

    wlmtk_container_add_element(
        &layer_ptr->super_container,
        wlmtk_panel_element(panel_ptr));
    wlmtk_panel_set_layer(panel_ptr, layer_ptr);
    _wlmtk_layer_output_add_panel(layer_output_ptr, panel_ptr);

    struct wlr_box extents;
    wlr_output_layout_get_box(
        layer_ptr->wlr_output_layout_ptr,
        wlr_output_ptr,
        &extents);
    wlmtk_layer_reconfigure_output(
        layer_output_ptr->layer_ptr,
        layer_output_ptr->wlr_output_ptr,
        &extents);
    return true;
}

/* ------------------------------------------------------------------------- */
void wlmtk_layer_remove_panel(wlmtk_layer_t *layer_ptr,
                              wlmtk_panel_t *panel_ptr)
{
    BS_ASSERT(layer_ptr == wlmtk_panel_get_layer(panel_ptr));

    wlmtk_layer_output_t *layer_output_ptr = BS_ASSERT_NOTNULL(
        wlmtk_panel_get_layer_output(panel_ptr));
    _wlmtk_layer_output_remove_panel(layer_output_ptr, panel_ptr);

    wlmtk_panel_set_layer(panel_ptr, NULL);
    wlmtk_container_remove_element(
        &layer_ptr->super_container,
        wlmtk_panel_element(panel_ptr));

    struct wlr_box extents;
    wlr_output_layout_get_box(
        layer_ptr->wlr_output_layout_ptr,
        layer_output_ptr->wlr_output_ptr,
        &extents);
    wlmtk_layer_reconfigure_output(
        layer_output_ptr->layer_ptr,
        layer_output_ptr->wlr_output_ptr,
        &extents);
}

/* ------------------------------------------------------------------------- */
void wlmtk_layer_reconfigure_output(
    wlmtk_layer_t *layer_ptr,
    struct wlr_output *wlr_output_ptr,
    struct wlr_box *usable_area_ptr)
{
    // Two passes, like Window Maker: First the panels spanning a full edge
    // of the output with an exclusive zone (eg. a shelf across the bottom),
    // then the others (eg. the Clip and Dock), within what remains.
    wlmtk_layer_reconfigure_output_pass(
        layer_ptr, wlr_output_ptr, usable_area_ptr, NULL);
    const struct wlr_box dock_area = *usable_area_ptr;
    wlmtk_layer_reconfigure_output_pass(
        layer_ptr, wlr_output_ptr, usable_area_ptr, &dock_area);
}

/* ------------------------------------------------------------------------- */
void wlmtk_layer_reconfigure_output_pass(
    wlmtk_layer_t *layer_ptr,
    struct wlr_output *wlr_output_ptr,
    struct wlr_box *usable_area_ptr,
    const struct wlr_box *dock_area_ptr)
{
    wlmtk_layer_output_t *layer_output_ptr = wlmtk_output_tracker_get_output(
        layer_ptr->output_tracker_ptr,
        wlr_output_ptr);
    if (NULL == layer_output_ptr) {
        bs_log(BS_WARNING, "Layer %p does not contain output %p",
               layer_ptr, wlr_output_ptr);
        return;
    }

    struct wlr_box full_extents;
    wlr_output_layout_get_box(
        layer_ptr->wlr_output_layout_ptr,
        wlr_output_ptr,
        &full_extents);

    // In the order the panels were added: The result does not depend on
    // which client mapped first.
    for (bs_dllist_node_t *dlnode_ptr = layer_output_ptr->panels.head_ptr;
         dlnode_ptr != NULL;
         dlnode_ptr = dlnode_ptr->next_ptr) {
        wlmtk_panel_t *panel_ptr = wlmtk_panel_from_dlnode(dlnode_ptr);
        if (wlmtk_panel_spans_full_edge(panel_ptr) ==
            (NULL != dock_area_ptr)) continue;

        struct wlr_box new_usable_area = *usable_area_ptr;
        struct wlr_box panel_dimensions;
        if (NULL != dock_area_ptr && panel_ptr->docked) {
            struct wlr_box area = *dock_area_ptr;
            panel_dimensions = wlmtk_panel_compute_dimensions(
                panel_ptr, dock_area_ptr, &area);
            // Docks at the same edge share the zone: The larger one counts.
            // No overlap: The zones leave nothing, as when subtracted.
            if (!wlr_box_intersection(
                    &new_usable_area, usable_area_ptr, &area)) {
                new_usable_area.x = area.x;
                new_usable_area.y = area.y;
            }
        } else {
            panel_dimensions = wlmtk_panel_compute_dimensions(
                panel_ptr, &full_extents, &new_usable_area);
        }

        if (wlmtk_panel_element(panel_ptr)->visible) {
            *usable_area_ptr = new_usable_area;
        }

        wlmtk_panel_request_size(
            panel_ptr,
            panel_dimensions.width,
            panel_dimensions.height);
        wlmtk_element_set_position(
            wlmtk_panel_element(panel_ptr),
            panel_dimensions.x + panel_ptr->drag_x,
            panel_dimensions.y + panel_ptr->drag_y);
    }
}

/* ------------------------------------------------------------------------- */
void wlmtk_layer_subtract_full_edge(
    wlmtk_layer_t *layer_ptr,
    struct wlr_output *wlr_output_ptr,
    struct wlr_box *area_ptr)
{
    wlmtk_layer_output_t *layer_output_ptr = wlmtk_output_tracker_get_output(
        layer_ptr->output_tracker_ptr,
        wlr_output_ptr);
    if (NULL == layer_output_ptr) return;
    for (bs_dllist_node_t *dlnode_ptr = layer_output_ptr->panels.head_ptr;
         dlnode_ptr != NULL;
         dlnode_ptr = dlnode_ptr->next_ptr) {
        wlmtk_panel_t *panel_ptr = wlmtk_panel_from_dlnode(dlnode_ptr);
        if (!wlmtk_panel_spans_full_edge(panel_ptr) ||
            !wlmtk_panel_element(panel_ptr)->visible) continue;
        const struct wlr_box area = *area_ptr;
        wlmtk_panel_compute_dimensions(panel_ptr, &area, area_ptr);
    }
}

/* ------------------------------------------------------------------------- */
bool wlmtk_layer_has_output(
    wlmtk_layer_t *layer_ptr,
    struct wlr_output *wlr_output_ptr)
{
    return NULL != wlmtk_output_tracker_get_output(
        layer_ptr->output_tracker_ptr, wlr_output_ptr);
}

/* ------------------------------------------------------------------------- */
struct wlr_output *wlmtk_layer_output_get_wlr_output(
    wlmtk_layer_output_t *layer_output_ptr)
{
    return layer_output_ptr->wlr_output_ptr;
}

/* ------------------------------------------------------------------------- */
// TODO(kaeser@gubbe.ch): Remove.
void wlmtk_layer_output_reconfigure(
    wlmtk_layer_output_t *layer_output_ptr)
{
    struct wlr_box usable_area;
    wlr_output_layout_get_box(
        layer_output_ptr->layer_ptr->wlr_output_layout_ptr,
        layer_output_ptr->wlr_output_ptr,
        &usable_area);


    wlmtk_layer_reconfigure_output(
        layer_output_ptr->layer_ptr,
        layer_output_ptr->wlr_output_ptr,
        &usable_area);
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/** Removes `dlnode_ptr`'s panel from the layer output and destroys it. */
void _wlmtk_layer_output_remove_dlnode_panel(
    bs_dllist_node_t *dlnode_ptr,
    void *ud_ptr)
{
    wlmtk_layer_t *layer_ptr = ud_ptr;
    wlmtk_panel_t *panel_ptr = wlmtk_panel_from_dlnode(dlnode_ptr);

    wlmtk_layer_remove_panel(
        BS_ASSERT_NOTNULL(wlmtk_panel_get_layer(panel_ptr)),
        panel_ptr);

    // A panel of a layer surface is destroyed with its output.
    wlmtk_element_t *element_ptr = wlmtk_panel_element(panel_ptr);
    if (NULL != element_ptr->vmt.destroy) {
        wlmtk_element_destroy(element_ptr);
        return;
    }

    // The others (docks, drawers, the zones, the task list, X11 overlays) have
    // no destroy: They belong to who made them, and stay. On an output still
    // in the layout, as the Clip moves itself; or out of the layer, if none
    // remains (or the layer goes away), for their owner to take or put back.
    if (NULL == layer_ptr || layer_ptr->destroying ||
        NULL == layer_ptr->wlr_output_layout_ptr) return;
    struct wlr_output *wlr_output_ptr = wlr_output_layout_get_center_output(
        layer_ptr->wlr_output_layout_ptr);
    if (NULL != wlr_output_ptr) {
        wlmtk_layer_add_panel(layer_ptr, panel_ptr, wlr_output_ptr);
    }
}

/* ------------------------------------------------------------------------- */
/** Adds the panel to the output. */
void _wlmtk_layer_output_add_panel(
    wlmtk_layer_output_t *layer_output_ptr,
    wlmtk_panel_t *panel_ptr)
{
    wlmtk_panel_set_layer_output(panel_ptr, layer_output_ptr);
    bs_dllist_push_back(
        &layer_output_ptr->panels,
        wlmtk_dlnode_from_panel(panel_ptr));
}

/* ------------------------------------------------------------------------- */
/** Removes the panel from the output. */
void _wlmtk_layer_output_remove_panel(
    wlmtk_layer_output_t *layer_output_ptr,
    wlmtk_panel_t *panel_ptr)
{
    BS_ASSERT(layer_output_ptr == wlmtk_panel_get_layer_output(panel_ptr));
    bs_dllist_remove(
        &layer_output_ptr->panels,
        wlmtk_dlnode_from_panel(panel_ptr));
    wlmtk_panel_set_layer_output(panel_ptr, NULL);
}

/* ------------------------------------------------------------------------- */
/** Creates a layer output for `wlr_output_ptr`. */
void *_wlmtk_layer_output_create(
    struct wlr_output *wlr_output_ptr,
    void *ud_ptr)
{
    wlmtk_layer_t *layer_ptr = ud_ptr;
    wlmtk_layer_output_t *layer_output_ptr = logged_calloc(
        1, sizeof(wlmtk_layer_output_t));
    if (NULL == layer_output_ptr) return NULL;
    layer_output_ptr->layer_ptr = layer_ptr;
    layer_output_ptr->wlr_output_ptr = wlr_output_ptr;

    return layer_output_ptr;
}

/* ------------------------------------------------------------------------- */
/** Reconfigures the layer, if the extents of this output changed. */
void _wlmtk_layer_output_update(
    struct wlr_output *wlr_output_ptr,
    void *ud_ptr,
    __UNUSED__ void *output_ptr)
{
    wlmtk_layer_t *layer_ptr = ud_ptr;

    struct wlr_box new_extents;
    wlr_output_layout_get_box(
        layer_ptr->wlr_output_layout_ptr,
        wlr_output_ptr,
        &new_extents);
    wlmtk_layer_reconfigure_output(
        layer_ptr, wlr_output_ptr, &new_extents);
}

/* ------------------------------------------------------------------------- */
/** Output is removed. Unlink all panels, and destroy the layer output. */
void _wlmtk_layer_output_destroy(
    __UNUSED__ struct wlr_output *wlr_output_ptr,
    void *ud_ptr,
    void *output_ptr)
{
    wlmtk_layer_output_t *layer_output_ptr = output_ptr;

    bs_dllist_for_each(
        &layer_output_ptr->panels,
        _wlmtk_layer_output_remove_dlnode_panel,
        ud_ptr);
    free(layer_output_ptr);
}

/* == Unit tests =========================================================== */

static void test_multi_output(bs_test_t *test_ptr);
static void test_layout(bs_test_t *test_ptr);
static void test_full_edge(bs_test_t *test_ptr);
static void test_docked(bs_test_t *test_ptr);
static void test_panel_without_destroy(bs_test_t *test_ptr);

/** Test cases */
static const bs_test_case_t _wlmtk_layer_test_cases[] = {
    { 1, "multi_output", test_multi_output },
    { 1, "layout", test_layout },
    { 1, "full_edge", test_full_edge },
    { 1, "docked", test_docked },
    { 1, "panel_without_destroy", test_panel_without_destroy },
    BS_TEST_CASE_SENTINEL()
};

const bs_test_set_t wlmtk_layer_test_set = BS_TEST_SET(
    true, "layer", _wlmtk_layer_test_cases);

/* ------------------------------------------------------------------------- */
/** Tests adding + removing outputs, and updates to panel positions. */
void test_multi_output(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);

    wlmtk_layer_t *layer_ptr = wlmtk_layer_create(wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, layer_ptr);

    // First output. Add to the layout + update the layer right away.
    struct wlr_output o1 = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlr_output_layout_add(wlr_output_layout_ptr, &o1, 10, 20);

    // Add panel to the first output, and verify global positioning.
    wlmtk_panel_positioning_t p1 = {
        .desired_width = 100, .desired_height = 50 };
    wlmtk_fake_panel_t *fp1_ptr = wlmtk_fake_panel_create(&p1);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fp1_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&fp1_ptr->panel), true);
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_layer_add_panel(layer_ptr, &fp1_ptr->panel, &o1));

    // Position: 10 (output) + 1024/2 (half output width) - 50 (half panel).
    BS_TEST_VERIFY_EQ(test_ptr, 472, wlmtk_panel_element(&fp1_ptr->panel)->x);
    // Position: 20 (output) + 768/2 (half output height) - 25 (half panel).
    BS_TEST_VERIFY_EQ(test_ptr, 379, wlmtk_panel_element(&fp1_ptr->panel)->y);

    // Explicitly remove first panel.
    wlmtk_layer_remove_panel(layer_ptr, &fp1_ptr->panel);
    wlmtk_fake_panel_destroy(fp1_ptr);

    // Second output. Do not add to layout yet.
    struct wlr_output o2 = { .width = 640, .height = 480, .scale = 2.0 };
    wlmtk_test_wlr_output_init(&o2);

    // Attempt to add panel to the second output. Must fail.
    wlmtk_panel_positioning_t p2 = {
        .desired_width = 72,
        .desired_height = 36,
        .anchor = WLR_EDGE_RIGHT,
        .exclusive_zone = 42
    };
    wlmtk_fake_panel_t *fp2_ptr = wlmtk_fake_panel_create(&p2);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fp2_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&fp2_ptr->panel), true);
    BS_TEST_VERIFY_FALSE(
        test_ptr,
        wlmtk_layer_add_panel(layer_ptr, &fp2_ptr->panel, &o2));

    // Now: Add second output.
    wlr_output_layout_add(wlr_output_layout_ptr, &o2, 400, 200);
    struct wlr_box area;
    wlr_output_layout_get_box(
        wlr_output_layout_ptr, &o2, &area);
    wlmtk_layer_reconfigure_output(layer_ptr, &o2, &area);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 400, 200, 320, 240, area);

    // Adding the panel must now work.
    BS_TEST_VERIFY_TRUE(
        test_ptr,
        wlmtk_layer_add_panel(layer_ptr, &fp2_ptr->panel, &o2));
    // Position: 400 (output) + 640/2 (half panel) - 72 - 40 (half panel).
    BS_TEST_VERIFY_EQ(test_ptr, 648, wlmtk_panel_element(&fp2_ptr->panel)->x);
    // Position: 200 (output) + 480/4 (half scaled output) - 18 (half panel).
    BS_TEST_VERIFY_EQ(test_ptr, 302, wlmtk_panel_element(&fp2_ptr->panel)->y);
    // Output's remaining area must subtract that panel.
    wlr_output_layout_get_box(
        wlr_output_layout_ptr, &o2, &area);
    wlmtk_layer_reconfigure_output(layer_ptr, &o2, &area);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 400, 200, 278, 240, area);

    // Reposition the second output. Must reconfigure that panel's position.
    wlr_output_layout_add(wlr_output_layout_ptr, &o2, 500, 300);
    // Position: 500 (output) + 640/2 (half panel) - 72 (half panel).
    BS_TEST_VERIFY_EQ(test_ptr, 748, wlmtk_panel_element(&fp2_ptr->panel)->x );
    // Position: 300 (output) + 480/4 (half scaled output) - 18 (half panel).
    BS_TEST_VERIFY_EQ(test_ptr, 402, wlmtk_panel_element(&fp2_ptr->panel)->y);
    wlr_output_layout_get_box(
        wlr_output_layout_ptr, &o2, &area);
    wlmtk_layer_reconfigure_output(layer_ptr, &o2, &area);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 500, 300, 278, 240, area);

    wlr_output_layout_remove(wlr_output_layout_ptr, &o1);

    // We leave the second output + panel in. Must be destroyed in layer dtor.
    wlmtk_layer_destroy(layer_ptr);

    wlr_output_layout_remove(wlr_output_layout_ptr, &o2);
    wlr_output_layout_destroy(wlr_output_layout_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * A panel without destroy (a dock's, the zones') belongs to who made it: When
 * its output goes away, it moves to an output still in the layout, and is
 * only taken out of the layer when none remains.
 */
void test_panel_without_destroy(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    wlmtk_layer_t *layer_ptr = wlmtk_layer_create(wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, layer_ptr);

    struct wlr_output o1 = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&o1);
    wlr_output_layout_add(wlr_output_layout_ptr, &o1, 0, 0);
    struct wlr_output o2 = { .width = 800, .height = 600, .scale = 1 };
    wlmtk_test_wlr_output_init(&o2);
    wlr_output_layout_add(wlr_output_layout_ptr, &o2, 1024, 0);

    wlmtk_panel_positioning_t p = { .desired_width = 100, .desired_height = 50 };
    wlmtk_fake_panel_t *fp_ptr = wlmtk_fake_panel_create(&p);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, fp_ptr);
    wlmtk_element_t *e_ptr = wlmtk_panel_element(&fp_ptr->panel);
    e_ptr->vmt.destroy = NULL;
    BS_TEST_VERIFY_TRUE(
        test_ptr, wlmtk_layer_add_panel(layer_ptr, &fp_ptr->panel, &o1));

    // Its output goes away: On the other output now, centered there.
    wlr_output_layout_remove(wlr_output_layout_ptr, &o1);
    BS_TEST_VERIFY_EQ(test_ptr, layer_ptr,
                      wlmtk_panel_get_layer(&fp_ptr->panel));
    BS_TEST_VERIFY_NEQ(test_ptr, NULL,
                       wlmtk_panel_get_layer_output(&fp_ptr->panel));
    // Position: 1024 (output) + 800/2 (half output) - 50 (half panel).
    BS_TEST_VERIFY_EQ(test_ptr, 1374, e_ptr->x);

    // No output remains: Out of the layer, and still there.
    wlr_output_layout_remove(wlr_output_layout_ptr, &o2);
    BS_TEST_VERIFY_EQ(test_ptr, NULL, wlmtk_panel_get_layer(&fp_ptr->panel));
    BS_TEST_VERIFY_EQ(test_ptr, NULL,
                      wlmtk_panel_get_layer_output(&fp_ptr->panel));

    wlmtk_layer_destroy(layer_ptr);
    wlmtk_fake_panel_destroy(fp_ptr);
    wlr_output_layout_destroy(wlr_output_layout_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/** Tests panel layout with multiple panels. */
void test_layout(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);

    wlmtk_layer_t *layer_ptr = wlmtk_layer_create(wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, layer_ptr);

    // Adds a left-bounded panel with an exclusive zone.
    wlmtk_panel_positioning_t pos = {
        .desired_width = 100,
        .desired_height = 50,
        .exclusive_zone = 40,
        .anchor = WLR_EDGE_LEFT
    };
    wlmtk_fake_panel_t *fp1_ptr = wlmtk_fake_panel_create(&pos);
    BS_ASSERT_NOTNULL(fp1_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&fp1_ptr->panel), true);

    wlmtk_layer_add_panel(layer_ptr, &fp1_ptr->panel, &output);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_panel_element(&fp1_ptr->panel)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 359, wlmtk_panel_element(&fp1_ptr->panel)->y);
    BS_TEST_VERIFY_EQ(test_ptr, 100, fp1_ptr->requested_width);
    BS_TEST_VERIFY_EQ(test_ptr, 50, fp1_ptr->requested_height);
    struct wlr_box area;
    wlr_output_layout_get_box(
        wlr_output_layout_ptr, &output, &area);
    wlmtk_layer_reconfigure_output(layer_ptr, &output, &area);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 40, 0, 984, 768, area);

    // Next panel spans the full left edge, with an exclusive zone: It is
    // arranged first, at the edge. It is invisible => later panels won't
    // shift, but it still will be positioned.
    pos.anchor = WLR_EDGE_LEFT | WLR_EDGE_TOP | WLR_EDGE_BOTTOM;
    pos.desired_height = 0;
    wlmtk_fake_panel_t *fp2_ptr = wlmtk_fake_panel_create(&pos);
    wlmtk_element_set_visible(wlmtk_panel_element(&fp2_ptr->panel), false);
    BS_ASSERT_NOTNULL(fp2_ptr);
    wlmtk_layer_add_panel(layer_ptr, &fp2_ptr->panel, &output);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_panel_element(&fp2_ptr->panel)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_panel_element(&fp2_ptr->panel)->y);
    BS_TEST_VERIFY_EQ(test_ptr, 100, fp2_ptr->requested_width);
    BS_TEST_VERIFY_EQ(test_ptr, 768, fp2_ptr->requested_height);
    wlr_output_layout_get_box(
        wlr_output_layout_ptr, &output, &area);
    wlmtk_layer_reconfigure_output(layer_ptr, &output, &area);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 40, 0, 984, 768, area);

    // Next panel: Same size and position, since the former is invisible.
    // Visible, it takes the edge: The first panel moves out of its zone.
    wlmtk_fake_panel_t *fp3_ptr = wlmtk_fake_panel_create(&pos);
    wlmtk_element_set_visible(wlmtk_panel_element(&fp3_ptr->panel), true);
    BS_ASSERT_NOTNULL(fp3_ptr);
    wlmtk_layer_add_panel(layer_ptr, &fp3_ptr->panel, &output);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_panel_element(&fp3_ptr->panel)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_panel_element(&fp3_ptr->panel)->y);
    BS_TEST_VERIFY_EQ(test_ptr, 100, fp3_ptr->requested_width);
    BS_TEST_VERIFY_EQ(test_ptr, 768, fp3_ptr->requested_height);
    wlr_output_layout_get_box(
        wlr_output_layout_ptr, &output, &area);
    wlmtk_layer_reconfigure_output(layer_ptr, &output, &area);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 80, 0, 944, 768, area);
    BS_TEST_VERIFY_EQ(test_ptr, 40, wlmtk_panel_element(&fp1_ptr->panel)->x);

    wlmtk_layer_remove_panel(layer_ptr, &fp3_ptr->panel);
    wlmtk_fake_panel_destroy(fp3_ptr);

    wlmtk_layer_remove_panel(layer_ptr, &fp2_ptr->panel);
    wlmtk_fake_panel_destroy(fp2_ptr);

    wlmtk_layer_remove_panel(layer_ptr, &fp1_ptr->panel);
    wlmtk_fake_panel_destroy(fp1_ptr);

    wlmtk_layer_destroy(layer_ptr);

    wlr_output_layout_remove(wlr_output_layout_ptr, &output);
    wlr_output_layout_destroy(wlr_output_layout_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * A Clip-like panel on the left, then a shelf across the full bottom edge:
 * The shelf spans the whole width, and its zone is taken first.
 */
void test_full_edge(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1280, .height = 800, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);
    wlmtk_layer_t *layer_ptr = wlmtk_layer_create(wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, layer_ptr);

    // The Clip: Top-left, 64 wide and tall, exclusive on the left.
    wlmtk_panel_positioning_t clip_pos = {
        .desired_width = 64, .desired_height = 64, .exclusive_zone = 64,
        .anchor = WLR_EDGE_LEFT | WLR_EDGE_TOP,
        .exclusive_edge = WLR_EDGE_LEFT };
    wlmtk_fake_panel_t *clip_ptr = wlmtk_fake_panel_create(&clip_pos);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, clip_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&clip_ptr->panel), true);
    wlmtk_layer_add_panel(layer_ptr, &clip_ptr->panel, &output);
    // A Dock: Top-right, exclusive on the right.
    wlmtk_panel_positioning_t dock_pos = clip_pos;
    dock_pos.anchor = WLR_EDGE_RIGHT | WLR_EDGE_TOP;
    dock_pos.exclusive_edge = WLR_EDGE_RIGHT;
    wlmtk_fake_panel_t *dock_ptr = wlmtk_fake_panel_create(&dock_pos);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, dock_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&dock_ptr->panel), true);
    wlmtk_layer_add_panel(layer_ptr, &dock_ptr->panel, &output);

    // The shelf: Full width at the bottom, 48 tall.
    wlmtk_panel_positioning_t shelf_pos = {
        .desired_width = 0, .desired_height = 48, .exclusive_zone = 48,
        .anchor = WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT };
    wlmtk_fake_panel_t *shelf_ptr = wlmtk_fake_panel_create(&shelf_pos);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, shelf_ptr);
    wlmtk_element_set_visible(wlmtk_panel_element(&shelf_ptr->panel), true);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_panel_spans_full_edge(&shelf_ptr->panel));
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_panel_spans_full_edge(&clip_ptr->panel));
    wlmtk_layer_add_panel(layer_ptr, &shelf_ptr->panel, &output);

    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_panel_element(&shelf_ptr->panel)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 752, wlmtk_panel_element(&shelf_ptr->panel)->y);
    BS_TEST_VERIFY_EQ(test_ptr, 1280, shelf_ptr->requested_width);
    BS_TEST_VERIFY_EQ(test_ptr, 48, shelf_ptr->requested_height);
    // Clip and Dock stay at the top corners, above the shelf's zone.
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_panel_element(&clip_ptr->panel)->x);
    BS_TEST_VERIFY_EQ(test_ptr, 0, wlmtk_panel_element(&clip_ptr->panel)->y);
    BS_TEST_VERIFY_EQ(test_ptr, 1216, wlmtk_panel_element(&dock_ptr->panel)->x);
    struct wlr_box area = { .width = 1280, .height = 800 };
    wlmtk_layer_reconfigure_output(layer_ptr, &output, &area);
    BS_TEST_VERIFY_EQ(test_ptr, 64, area.x);
    BS_TEST_VERIFY_EQ(test_ptr, 0, area.y);
    BS_TEST_VERIFY_EQ(test_ptr, 1280 - 128, area.width);
    BS_TEST_VERIFY_EQ(test_ptr, 800 - 48, area.height);

    // A full-height panel on the left, with zone 0: Not a full-edge panel.
    shelf_pos.exclusive_zone = 0;
    wlmtk_fake_panel_t *p_ptr = wlmtk_fake_panel_create(&shelf_pos);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, p_ptr);
    BS_TEST_VERIFY_FALSE(test_ptr, wlmtk_panel_spans_full_edge(&p_ptr->panel));
    wlmtk_fake_panel_destroy(p_ptr);

    wlmtk_layer_remove_panel(layer_ptr, &shelf_ptr->panel);
    wlmtk_fake_panel_destroy(shelf_ptr);
    wlmtk_layer_remove_panel(layer_ptr, &dock_ptr->panel);
    wlmtk_fake_panel_destroy(dock_ptr);
    wlmtk_layer_remove_panel(layer_ptr, &clip_ptr->panel);
    wlmtk_fake_panel_destroy(clip_ptr);
    wlmtk_layer_destroy(layer_ptr);
    wlr_output_layout_remove(wlr_output_layout_ptr, &output);
    wlr_output_layout_destroy(wlr_output_layout_ptr);
    wl_display_destroy(display_ptr);
}

/* ------------------------------------------------------------------------- */
/**
 * Docks at the same edge don't push each other, stay above a shelf, and are
 * shown at their drag offset.
 */
void test_docked(bs_test_t *test_ptr)
{
    struct wl_display *display_ptr = wl_display_create();
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, display_ptr);
    struct wlr_output_layout *wlr_output_layout_ptr =
        wlr_output_layout_create(display_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, wlr_output_layout_ptr);
    struct wlr_output output = { .width = 1024, .height = 768, .scale = 1 };
    wlmtk_test_wlr_output_init(&output);
    wlr_output_layout_add(wlr_output_layout_ptr, &output, 0, 0);
    wlmtk_layer_t *layer_ptr = wlmtk_layer_create(wlr_output_layout_ptr);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, layer_ptr);

    // A 64px and a 50px wide dock, at both ends of the left edge; more of the
    // second one next to it, without a zone; a shelf across the bottom; and
    // a panel that avoids the zones.
    static const wlmtk_panel_positioning_t positioning[5] = {
        { .desired_width = 64, .desired_height = 200, .exclusive_zone = 64,
          .anchor = WLR_EDGE_LEFT | WLR_EDGE_TOP,
          .exclusive_edge = WLR_EDGE_LEFT },
        { .desired_width = 50, .desired_height = 100, .exclusive_zone = 50,
          .anchor = WLR_EDGE_LEFT | WLR_EDGE_BOTTOM,
          .exclusive_edge = WLR_EDGE_LEFT },
        { .desired_width = 50, .desired_height = 100, .exclusive_zone = -1,
          .anchor = WLR_EDGE_LEFT | WLR_EDGE_BOTTOM, .margin_left = 50 },
        { .desired_height = 30, .exclusive_zone = 30,
          .anchor = WLR_EDGE_LEFT | WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM },
        { .desired_width = 10, .desired_height = 10,
          .anchor = WLR_EDGE_LEFT | WLR_EDGE_TOP },
    };
    wlmtk_fake_panel_t *fp[5];
    wlmtk_element_t *e[5];
    for (size_t i = 0; i < 5; ++i) {
        fp[i] = BS_ASSERT_NOTNULL(wlmtk_fake_panel_create(&positioning[i]));
        e[i] = wlmtk_panel_element(&fp[i]->panel);
        wlmtk_panel_set_docked(&fp[i]->panel, i < 3);
        wlmtk_element_set_visible(e[i], true);
        BS_TEST_VERIFY_TRUE(
            test_ptr,
            wlmtk_layer_add_panel(layer_ptr, &fp[i]->panel, &output));
    }
    BS_TEST_VERIFY_EQ(test_ptr, 0, e[0]->x);
    BS_TEST_VERIFY_EQ(test_ptr, 0, e[1]->x);
    BS_TEST_VERIFY_EQ(test_ptr, 768 - 30 - 100, e[1]->y);
    BS_TEST_VERIFY_EQ(test_ptr, 50, e[2]->x);
    BS_TEST_VERIFY_EQ(test_ptr, 768 - 30 - 100, e[2]->y);
    BS_TEST_VERIFY_EQ(test_ptr, 64, e[4]->x);

    struct wlr_box area = { .width = 1024, .height = 768 };
    wlmtk_layer_reconfigure_output(layer_ptr, &output, &area);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 64, 0, 960, 738, area);
    area = (struct wlr_box){ .width = 1024, .height = 768 };
    wlmtk_layer_subtract_full_edge(layer_ptr, &output, &area);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 0, 0, 1024, 738, area);

    // Dragged: Moves at once, and the next layout keeps it there.
    wlmtk_panel_set_drag_offset(&fp[0]->panel, 300, 20);
    BS_TEST_VERIFY_EQ(test_ptr, 300, e[0]->x);
    BS_TEST_VERIFY_EQ(test_ptr, 20, e[0]->y);
    area = (struct wlr_box){ .width = 1024, .height = 768 };
    wlmtk_layer_reconfigure_output(layer_ptr, &output, &area);
    WLMTK_TEST_VERIFY_WLRBOX_EQ(test_ptr, 64, 0, 960, 738, area);
    BS_TEST_VERIFY_EQ(test_ptr, 300, e[0]->x);
    BS_TEST_VERIFY_EQ(test_ptr, 20, e[0]->y);
    wlmtk_panel_set_drag_offset(&fp[0]->panel, 0, 0);
    BS_TEST_VERIFY_EQ(test_ptr, 0, e[0]->x);
    BS_TEST_VERIFY_EQ(test_ptr, 0, e[0]->y);

    wlmtk_layer_destroy(layer_ptr);
    wlr_output_layout_remove(wlr_output_layout_ptr, &output);
    wlr_output_layout_destroy(wlr_output_layout_ptr);
    wl_display_destroy(display_ptr);
}

/* == End of layer.c ======================================================= */
