/* ========================================================================= */
/**
 * @file overview.h
 *
 * What a swipe on a touchpad (or a drag with the middle button) moves in the
 * scrolling mode: sideways the strip, up and down the workspaces.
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
#ifndef __WLMAKER_OVERVIEW_H__
#define __WLMAKER_OVERVIEW_H__

#include <stdbool.h>

#include "dynamic_workspaces.h"
#include "scroll.h"
#include "server.h"
#include "wz-config.h"
#include "wz-theme.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

/**
 * Forward declaration: The overview of the scrolling. It shows the workspaces
 * of each output one below the other, zoomed out, with their windows: Drawn
 * from the windows' own buffers, as they update.
 */
typedef struct _wlmaker_overview_t wlmaker_overview_t;

/**
 * Creates the overview, closed.
 *
 * @param server_ptr
 * @param cfg_ptr             Configuration. Must outlive it, as the others.
 * @param theme_ptr           For the color of the highlight.
 * @param scroll_ptr
 * @param dynamic_ptr
 *
 * @return NULL on error.
 */
wlmaker_overview_t *wlmaker_overview_create(
    wlmaker_server_t *server_ptr,
    const wz_config *cfg_ptr,
    const wz_theme *theme_ptr,
    wlmaker_scroll_t *scroll_ptr,
    wlmaker_dynamic_workspaces_t *dynamic_ptr);

/** Destroys the overview. */
void wlmaker_overview_destroy(wlmaker_overview_t *overview_ptr);

/**
 * Opens or closes the overview, animated. It opens only while the scrolling
 * is active and the overview enabled.
 *
 * @return Whether it is open, or opening, then.
 */
bool wlmaker_overview_set(wlmaker_overview_t *overview_ptr, bool open);

/** @return Whether the overview is open, or opening. */
bool wlmaker_overview_is_open(const wlmaker_overview_t *overview_ptr);

/** Closes the overview at once, if open. */
void wlmaker_overview_close(wlmaker_overview_t *overview_ptr);

/**
 * The overview follows a gesture, opening if closed.
 *
 * @param overview_ptr
 * @param delta               Change of the progress: 1 is from closed to open.
 */
void wlmaker_overview_drag(wlmaker_overview_t *overview_ptr, double delta);

/**
 * The gesture ended: Opens or closes, whichever is nearer.
 *
 * @param overview_ptr
 * @param delta               Change of the progress that the speed adds.
 */
void wlmaker_overview_drag_end(wlmaker_overview_t *overview_ptr, double delta);

/** What the overview shows changed: It is drawn again, if open. */
void wlmaker_overview_mark(wlmaker_overview_t *overview_ptr);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // __WLMAKER_OVERVIEW_H__
/* == End of overview.h ==================================================== */
