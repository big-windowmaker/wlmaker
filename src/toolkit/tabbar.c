/* ========================================================================= */
/**
 * @file tabbar.c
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
#include "tabbar.h"

#include <cairo.h>
#include <linux/input-event-codes.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-protocol.h>
#define WLR_USE_UNSTABLE
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_pointer.h>
#undef WLR_USE_UNSTABLE

#include "buffer.h"
#include "gfxbuf.h"
#include "input.h"
#include "primitives.h"
#include "util.h"

/* == Declarations ========================================================= */

/** State of the tab bar. */
struct _wlmtk_tabbar_t {
    /** Superclass: Buffer. */
    wlmtk_buffer_t            super_buffer;

    /** The tabs. `titles_ptr` is not used. */
    wlmtk_tabs_t              tabs;
    /** Our copy of the titles: One block, each title ends with a NUL. */
    char                      *titles_ptr;
    /** Size of that block. */
    size_t                    titles_size;

    /** Style: The title bar's. */
    const struct wlmtk_titlebar_style *style_ptr;
    /** Width of the bar. */
    unsigned                  width;
    /** Whether the window is activated. */
    bool                      activated;

    /** Whether the left button is down, since pressed on a tab. */
    bool                      pressed;
    /** The tab being dragged. */
    size_t                    pressed_tab;

    /** Listener for @ref wlmtk_element_events_t::pointer_motion. */
    struct wl_listener        pointer_motion_listener;
    /** Listener for @ref wlmtk_element_events_t::pointer_leave. */
    struct wl_listener        pointer_leave_listener;
};

static void _wlmtk_tabbar_element_destroy(wlmtk_element_t *element_ptr);
static bool _wlmtk_tabbar_element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr);
static bool _wlmtk_tabbar_element_pointer_axis(
    wlmtk_element_t *element_ptr,
    struct wlr_pointer_axis_event *wlr_pointer_axis_event_ptr);
static void _wlmtk_tabbar_handle_pointer_motion(
    struct wl_listener *listener_ptr,
    void *data_ptr);
static void _wlmtk_tabbar_handle_pointer_leave(
    struct wl_listener *listener_ptr,
    void *data_ptr);

static int _wlmtk_tabbar_tab_x(const wlmtk_tabbar_t *tabbar_ptr, size_t tab);
static size_t _wlmtk_tabbar_tab_at(const wlmtk_tabbar_t *tabbar_ptr, double x);
static bool _wlmtk_tabbar_redraw(wlmtk_tabbar_t *tabbar_ptr);

/* == Data ================================================================= */

/** Extension to the superclass element's virtual method table. */
static const wlmtk_element_vmt_t _wlmtk_tabbar_element_vmt = {
    .destroy = _wlmtk_tabbar_element_destroy,
    .pointer_button = _wlmtk_tabbar_element_pointer_button,
    .pointer_axis = _wlmtk_tabbar_element_pointer_axis,
};

/* == Exported methods ===================================================== */

/* ------------------------------------------------------------------------- */
wlmtk_tabbar_t *wlmtk_tabbar_create(
    const struct wlmtk_titlebar_style *style_ptr)
{
    wlmtk_tabbar_t *tabbar_ptr = logged_calloc(1, sizeof(wlmtk_tabbar_t));
    if (NULL == tabbar_ptr) return NULL;
    tabbar_ptr->style_ptr = style_ptr;

    if (!wlmtk_buffer_init(&tabbar_ptr->super_buffer)) {
        free(tabbar_ptr);
        return NULL;
    }
    wlmtk_element_t *element_ptr = wlmtk_tabbar_element(tabbar_ptr);
    wlmtk_element_extend(element_ptr, &_wlmtk_tabbar_element_vmt);
    wlmtk_util_connect_listener_signal(
        &element_ptr->events.pointer_motion,
        &tabbar_ptr->pointer_motion_listener,
        _wlmtk_tabbar_handle_pointer_motion);
    wlmtk_util_connect_listener_signal(
        &element_ptr->events.pointer_leave,
        &tabbar_ptr->pointer_leave_listener,
        _wlmtk_tabbar_handle_pointer_leave);
    return tabbar_ptr;
}

/* ------------------------------------------------------------------------- */
void wlmtk_tabbar_destroy(wlmtk_tabbar_t *tabbar_ptr)
{
    wlmtk_util_disconnect_listener(&tabbar_ptr->pointer_leave_listener);
    wlmtk_util_disconnect_listener(&tabbar_ptr->pointer_motion_listener);
    wlmtk_buffer_fini(&tabbar_ptr->super_buffer);
    free(tabbar_ptr->titles_ptr);
    free(tabbar_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmtk_tabbar_set_tabs(
    wlmtk_tabbar_t *tabbar_ptr,
    const wlmtk_tabs_t *tabs_ptr)
{
    size_t size = 0;
    for (size_t i = 0; i < tabs_ptr->count; ++i) {
        size += strlen(tabs_ptr->titles_ptr[i]) + 1;
    }
    char *titles_ptr = logged_malloc(size);
    if (NULL == titles_ptr) {
        tabbar_ptr->tabs = (wlmtk_tabs_t){};
        return false;
    }
    char *to_ptr = titles_ptr;
    for (size_t i = 0; i < tabs_ptr->count; ++i) {
        to_ptr = stpcpy(to_ptr, tabs_ptr->titles_ptr[i]) + 1;
    }

    bool same = tabs_ptr->count == tabbar_ptr->tabs.count &&
        tabs_ptr->current == tabbar_ptr->tabs.current &&
        size == tabbar_ptr->titles_size &&
        0 == memcmp(titles_ptr, tabbar_ptr->titles_ptr, size);
    free(tabbar_ptr->titles_ptr);
    tabbar_ptr->titles_ptr = titles_ptr;
    tabbar_ptr->titles_size = size;
    tabbar_ptr->tabs = *tabs_ptr;
    tabbar_ptr->tabs.titles_ptr = NULL;
    return same || _wlmtk_tabbar_redraw(tabbar_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmtk_tabbar_set_width(wlmtk_tabbar_t *tabbar_ptr, unsigned width)
{
    if (tabbar_ptr->width == width) return true;
    tabbar_ptr->width = width;
    return _wlmtk_tabbar_redraw(tabbar_ptr);
}

/* ------------------------------------------------------------------------- */
void wlmtk_tabbar_set_activated(wlmtk_tabbar_t *tabbar_ptr, bool activated)
{
    if (tabbar_ptr->activated == activated) return;
    tabbar_ptr->activated = activated;
    _wlmtk_tabbar_redraw(tabbar_ptr);
}

/* ------------------------------------------------------------------------- */
bool wlmtk_tabbar_set_style(
    wlmtk_tabbar_t *tabbar_ptr,
    const struct wlmtk_titlebar_style *style_ptr)
{
    tabbar_ptr->style_ptr = style_ptr;
    return _wlmtk_tabbar_redraw(tabbar_ptr);
}

/* ------------------------------------------------------------------------- */
wlmtk_element_t *wlmtk_tabbar_element(wlmtk_tabbar_t *tabbar_ptr)
{
    return &tabbar_ptr->super_buffer.super_element;
}

/* == Local (static) methods =============================================== */

/* ------------------------------------------------------------------------- */
/** Virtual dtor, wraps to ours. */
void _wlmtk_tabbar_element_destroy(wlmtk_element_t *element_ptr)
{
    wlmtk_tabbar_destroy(BS_CONTAINER_OF(
        element_ptr, wlmtk_tabbar_t, super_buffer.super_element));
}

/* ------------------------------------------------------------------------- */
/** A click selects the tab, and a tab can be dragged to another place. */
bool _wlmtk_tabbar_element_pointer_button(
    wlmtk_element_t *element_ptr,
    const wlmtk_button_event_t *button_event_ptr)
{
    wlmtk_tabbar_t *tabbar_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_tabbar_t, super_buffer.super_element);
    if (BTN_LEFT != button_event_ptr->button ||
        0 == tabbar_ptr->tabs.count) return true;

    size_t tab = _wlmtk_tabbar_tab_at(
        tabbar_ptr, element_ptr->last_pointer_motion_event.x);
    switch (button_event_ptr->type) {
    case WLMTK_BUTTON_DOWN:
        tabbar_ptr->pressed = true;
        tabbar_ptr->pressed_tab = tab;
        break;
    case WLMTK_BUTTON_UP:
        tabbar_ptr->pressed = false;
        break;
    case WLMTK_BUTTON_CLICK:
        if (tab != tabbar_ptr->tabs.current) {
            tabbar_ptr->tabs.select(tabbar_ptr->tabs.ud_ptr, tab);
        }
        break;
    default:
        break;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/** The scroll wheel goes to the tab beside. */
bool _wlmtk_tabbar_element_pointer_axis(
    wlmtk_element_t *element_ptr,
    struct wlr_pointer_axis_event *wlr_pointer_axis_event_ptr)
{
    wlmtk_tabbar_t *tabbar_ptr = BS_CONTAINER_OF(
        element_ptr, wlmtk_tabbar_t, super_buffer.super_element);
    if (WL_POINTER_AXIS_SOURCE_WHEEL != wlr_pointer_axis_event_ptr->source) {
        return false;
    }
    const wlmtk_tabs_t *tabs_ptr = &tabbar_ptr->tabs;
    if (0 < wlr_pointer_axis_event_ptr->delta &&
        tabs_ptr->current + 1 < tabs_ptr->count) {
        tabs_ptr->select(tabs_ptr->ud_ptr, tabs_ptr->current + 1);
    } else if (0 > wlr_pointer_axis_event_ptr->delta && 0 < tabs_ptr->current) {
        tabs_ptr->select(tabs_ptr->ud_ptr, tabs_ptr->current - 1);
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/** With the button down, the tab goes where the pointer is. */
void _wlmtk_tabbar_handle_pointer_motion(
    struct wl_listener *listener_ptr,
    void *data_ptr)
{
    wlmtk_tabbar_t *tabbar_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_tabbar_t, pointer_motion_listener);
    const wlmtk_pointer_motion_event_t *event_ptr = data_ptr;
    if (!tabbar_ptr->pressed || 0 == tabbar_ptr->tabs.count) return;
    size_t from = tabbar_ptr->pressed_tab;
    size_t to = _wlmtk_tabbar_tab_at(tabbar_ptr, event_ptr->x);
    if (to == from || from >= tabbar_ptr->tabs.count) return;
    tabbar_ptr->pressed_tab = to;
    tabbar_ptr->tabs.move(tabbar_ptr->tabs.ud_ptr, from, to);
}

/* ------------------------------------------------------------------------- */
/** Outside the bar, a drag ends. */
void _wlmtk_tabbar_handle_pointer_leave(
    struct wl_listener *listener_ptr,
    __UNUSED__ void *data_ptr)
{
    wlmtk_tabbar_t *tabbar_ptr = BS_CONTAINER_OF(
        listener_ptr, wlmtk_tabbar_t, pointer_leave_listener);
    tabbar_ptr->pressed = false;
}

/* ------------------------------------------------------------------------- */
/** @return Where the tab begins. For the count of tabs: Where they all end. */
int _wlmtk_tabbar_tab_x(const wlmtk_tabbar_t *tabbar_ptr, size_t tab)
{
    return (int)(tab * tabbar_ptr->width / tabbar_ptr->tabs.count);
}

/* ------------------------------------------------------------------------- */
/** @return The tab at `x`, the nearest one if outside. */
size_t _wlmtk_tabbar_tab_at(const wlmtk_tabbar_t *tabbar_ptr, double x)
{
    size_t tab = 0;
    while (tab + 1 < tabbar_ptr->tabs.count &&
           _wlmtk_tabbar_tab_x(tabbar_ptr, tab + 1) <= x) ++tab;
    return tab;
}

/* ------------------------------------------------------------------------- */
/** Draws the bar, once it has tabs and a width. */
bool _wlmtk_tabbar_redraw(wlmtk_tabbar_t *tabbar_ptr)
{
    const struct wlmtk_titlebar_style *style_ptr = tabbar_ptr->style_ptr;
    if (0 == tabbar_ptr->width || 0 == tabbar_ptr->tabs.count) return true;

    struct wlr_buffer *wlr_buffer_ptr = bs_gfxbuf_create_wlr_buffer(
        tabbar_ptr->width, style_ptr->height);
    if (NULL == wlr_buffer_ptr) return false;
    cairo_t *cairo_ptr = cairo_create_from_wlr_buffer(wlr_buffer_ptr);
    if (NULL == cairo_ptr) {
        wlr_buffer_drop(wlr_buffer_ptr);
        return false;
    }

    const char *title_ptr = tabbar_ptr->titles_ptr;
    for (size_t i = 0; i < tabbar_ptr->tabs.count; ++i) {
        int x = _wlmtk_tabbar_tab_x(tabbar_ptr, i);
        int width = _wlmtk_tabbar_tab_x(tabbar_ptr, i + 1) - x;
        bool current = i == tabbar_ptr->tabs.current;
        bool activated = current && tabbar_ptr->activated;

        cairo_save(cairo_ptr);
        cairo_translate(cairo_ptr, x, 0);
        cairo_rectangle(cairo_ptr, 0, 0, width, style_ptr->height);
        cairo_clip(cairo_ptr);
        wlmaker_primitives_cairo_fill_at(
            cairo_ptr, 0, 0, width, style_ptr->height,
            activated ? &style_ptr->focussed_fill : &style_ptr->blurred_fill);
        if (!current) {
            // Behind the current one: A little darker, and not raised.
            cairo_set_source_rgba(cairo_ptr, 0, 0, 0, 0.1);
            cairo_paint(cairo_ptr);
        }
        wlmaker_primitives_draw_bezel_at(
            cairo_ptr, 0, 0, width, style_ptr->height,
            style_ptr->bezel_width, current);
        wlmaker_primitives_draw_justified_window_title(
            cairo_ptr, &style_ptr->font, title_ptr,
            activated ?
            style_ptr->focussed_text_color : style_ptr->blurred_text_color,
            width, style_ptr->justify);
        cairo_restore(cairo_ptr);
        title_ptr += strlen(title_ptr) + 1;
    }
    cairo_destroy(cairo_ptr);

    wlmtk_buffer_set(&tabbar_ptr->super_buffer, wlr_buffer_ptr);
    wlr_buffer_drop(wlr_buffer_ptr);
    return true;
}

/* == Unit tests =========================================================== */

static void test_tabs(bs_test_t *test_ptr);

/** Test cases. */
static const bs_test_case_t _wlmtk_tabbar_test_cases[] = {
    { true, "tabs", test_tabs },
    BS_TEST_CASE_SENTINEL()
};

const bs_test_set_t wlmtk_tabbar_test_set = BS_TEST_SET(
    true, "tabbar", _wlmtk_tabbar_test_cases);

/** What the callbacks were given. */
struct _wlmtk_tabbar_test_calls {
    /** Number of calls to `select`. */
    int                       selects;
    /** Number of calls to `move`. */
    int                       moves;
    /** The tab. */
    size_t                    tab;
    /** Where it was dragged to. */
    size_t                    to;
};

/* ------------------------------------------------------------------------- */
/** Implements @ref wlmtk_tabs_t::select. */
static void _wlmtk_tabbar_test_select(void *ud_ptr, size_t tab)
{
    struct _wlmtk_tabbar_test_calls *calls_ptr = ud_ptr;
    calls_ptr->selects++;
    calls_ptr->tab = tab;
}

/* ------------------------------------------------------------------------- */
/** Implements @ref wlmtk_tabs_t::move. */
static void _wlmtk_tabbar_test_move(void *ud_ptr, size_t tab, size_t to)
{
    struct _wlmtk_tabbar_test_calls *calls_ptr = ud_ptr;
    calls_ptr->moves++;
    calls_ptr->tab = tab;
    calls_ptr->to = to;
}

/* ------------------------------------------------------------------------- */
/** Clicks, wheel and drags on the tabs. */
void test_tabs(bs_test_t *test_ptr)
{
    static const struct wlmtk_titlebar_style style = {
        .height = 22, .bezel_width = 1, .font = { .face = "sans", .size = 12 }
    };
    static const char *const titles[] = { "one", "two", "three" };
    struct _wlmtk_tabbar_test_calls calls = {};
    wlmtk_tabs_t tabs = {
        .titles_ptr = titles, .count = 3, .current = 1,
        .select = _wlmtk_tabbar_test_select, .move = _wlmtk_tabbar_test_move,
        .ud_ptr = &calls
    };
    wlmtk_tabbar_t *t = wlmtk_tabbar_create(&style);
    BS_TEST_VERIFY_NEQ_OR_RETURN(test_ptr, NULL, t);
    wlmtk_element_t *e = wlmtk_tabbar_element(t);
    wlmtk_element_set_visible(e, true);
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_tabbar_set_tabs(t, &tabs));
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_tabbar_set_width(t, 100));
    struct wlr_box box = wlmtk_element_get_dimensions_box(e);
    BS_TEST_VERIFY_EQ(test_ptr, 100, box.width);
    BS_TEST_VERIFY_EQ(test_ptr, 22, box.height);

    // The same tabs once more: Not drawn again.
    struct wlr_buffer *wlr_buffer_ptr = t->super_buffer.wlr_buffer_ptr;
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_tabbar_set_tabs(t, &tabs));
    BS_TEST_VERIFY_EQ(test_ptr, wlr_buffer_ptr, t->super_buffer.wlr_buffer_ptr);

    // A click on the current tab, then one on the last.
    wlmtk_button_event_t b = { .button = BTN_LEFT };
    for (int x = 50; x < 100; x += 49) {
        wlmtk_pointer_motion_event_t m = { .x = x, .y = 5 };
        wlmtk_element_pointer_motion(e, &m);
        b.type = WLMTK_BUTTON_DOWN;
        BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_element_pointer_button(e, &b));
        b.type = WLMTK_BUTTON_UP;
        wlmtk_element_pointer_button(e, &b);
        b.type = WLMTK_BUTTON_CLICK;
        wlmtk_element_pointer_button(e, &b);
    }
    BS_TEST_VERIFY_EQ(test_ptr, 1, calls.selects);
    BS_TEST_VERIFY_EQ(test_ptr, 2, calls.tab);

    // The wheel goes by one, from the current tab.
    struct wlr_pointer_axis_event a = {
        .source = WL_POINTER_AXIS_SOURCE_WHEEL, .delta = -15
    };
    BS_TEST_VERIFY_TRUE(test_ptr, wlmtk_element_pointer_axis(e, &a));
    BS_TEST_VERIFY_EQ(test_ptr, 2, calls.selects);
    BS_TEST_VERIFY_EQ(test_ptr, 0, calls.tab);

    // Dragging the last one to the front. Without the button: Nothing.
    b.type = WLMTK_BUTTON_DOWN;
    wlmtk_element_pointer_button(e, &b);
    wlmtk_pointer_motion_event_t m = { .x = 90, .y = 5 };
    wlmtk_element_pointer_motion(e, &m);
    BS_TEST_VERIFY_EQ(test_ptr, 0, calls.moves);
    m.x = 3;
    wlmtk_element_pointer_motion(e, &m);
    BS_TEST_VERIFY_EQ(test_ptr, 1, calls.moves);
    BS_TEST_VERIFY_EQ(test_ptr, 2, calls.tab);
    BS_TEST_VERIFY_EQ(test_ptr, 0, calls.to);
    b.type = WLMTK_BUTTON_UP;
    wlmtk_element_pointer_button(e, &b);
    m.x = 90;
    wlmtk_element_pointer_motion(e, &m);
    BS_TEST_VERIFY_EQ(test_ptr, 1, calls.moves);

    wlmtk_element_destroy(e);
}

/* == End of tabbar.c ====================================================== */
