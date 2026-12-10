/* ========================================================================= */
/**
 * @file swipe.h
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
#ifndef __WLMAKER_SWIPE_H__
#define __WLMAKER_SWIPE_H__

#include <stdbool.h>

#include "dynamic_workspaces.h"
#include "input/manager.h"
#include "overview.h"
#include "scroll.h"
#include "server.h"
#include "wz-config.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

/** Forward declaration: State of a swipe. */
typedef struct _wlmaker_swipe_t wlmaker_swipe_t;

/**
 * Creates the handling of swipes.
 *
 * @param server_ptr
 * @param cfg_ptr             Configuration. Must outlive it, as the others.
 * @param scroll_ptr
 * @param dynamic_ptr
 * @param overview_ptr
 *
 * @return NULL on error.
 */
wlmaker_swipe_t *wlmaker_swipe_create(
    wlmaker_server_t *server_ptr,
    const wz_config *cfg_ptr,
    wlmaker_scroll_t *scroll_ptr,
    wlmaker_dynamic_workspaces_t *dynamic_ptr,
    wlmaker_overview_t *overview_ptr);

/** Destroys the handling of swipes. */
void wlmaker_swipe_destroy(wlmaker_swipe_t *swipe_ptr);

/**
 * Handles an event of a swipe.
 *
 * @param swipe_ptr
 * @param event_ptr
 *
 * @return See @ref wlmim_swipe_filter_t.
 */
bool wlmaker_swipe_handle(
    wlmaker_swipe_t *swipe_ptr,
    const wlmim_swipe_t *event_ptr);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // __WLMAKER_SWIPE_H__
/* == End of swipe.h ======================================================= */
