/* ========================================================================= */
/**
 * @file tabbar.h
 *
 * A row of tabs above a window's title bar, for windows that share a place:
 * One of them is shown, the others are behind it.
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
#ifndef __WLMTK_TABBAR_H__
#define __WLMTK_TABBAR_H__

#include <libbase/libbase.h>
#include <stdbool.h>
#include <stddef.h>

#include "element.h"
#include "style.h"

/** Forward declaration: Tab bar. */
typedef struct _wlmtk_tabbar_t wlmtk_tabbar_t;

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

/** The tabs, and what to do with them. */
typedef struct {
    /** Titles of the tabs. Are copied. */
    const char *const         *titles_ptr;
    /** Number of tabs. */
    size_t                    count;
    /** The tab of the window having the bar. */
    size_t                    current;
    /** A tab was clicked. The bar may be destroyed by that call. */
    void (*select)(void *ud_ptr, size_t tab);
    /** A tab was dragged to another's place. Same here. */
    void (*move)(void *ud_ptr, size_t tab, size_t to);
    /** Argument to the calls. */
    void                      *ud_ptr;
} wlmtk_tabs_t;

/**
 * Creates a tab bar.
 *
 * @param style_ptr           The title bar's style: The bar is as high, and
 *                            has the same colors and font.
 *
 * @return The tab bar, or NULL on error.
 */
wlmtk_tabbar_t *wlmtk_tabbar_create(
    const struct wlmtk_titlebar_style *style_ptr);

/** Destroys the tab bar. */
void wlmtk_tabbar_destroy(wlmtk_tabbar_t *tabbar_ptr);

/**
 * Sets the tabs.
 *
 * @param tabbar_ptr
 * @param tabs_ptr
 *
 * @return false on error. The bar has no tabs then.
 */
bool wlmtk_tabbar_set_tabs(
    wlmtk_tabbar_t *tabbar_ptr,
    const wlmtk_tabs_t *tabs_ptr);

/** Sets the width, and draws the bar if it changes. */
bool wlmtk_tabbar_set_width(wlmtk_tabbar_t *tabbar_ptr, unsigned width);

/** Sets whether the window is activated: The current tab shows it. */
void wlmtk_tabbar_set_activated(wlmtk_tabbar_t *tabbar_ptr, bool activated);

/** Sets the style. @return false on error. */
bool wlmtk_tabbar_set_style(
    wlmtk_tabbar_t *tabbar_ptr,
    const struct wlmtk_titlebar_style *style_ptr);

/** @return The superclass element. */
wlmtk_element_t *wlmtk_tabbar_element(wlmtk_tabbar_t *tabbar_ptr);

/** Unit tests. */
extern const bs_test_set_t wlmtk_tabbar_test_set;

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // __WLMTK_TABBAR_H__
/* == End of tabbar.h ====================================================== */
