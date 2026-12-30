// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Luna pull-down task bar: opaque overlay over the clock face with a date top
 * bar and a 2x2 shortcut grid (Wi-Fi tile populated, three slots reserved).
 */
#ifndef WEARABLE_SHADE_H
#define WEARABLE_SHADE_H

#include "gui_shell.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Create the shade (pull-down task bar) on the given screen-level parent.
 *        The shade stays hidden until wearable_shade_open().
 * @param parent Active LVGL screen (same parent the home launcher uses).
 * @return 0 on success, -1 on failure.
 */
int wearable_shade_create(lv_obj_t *parent);

/** Slide the shade in from the top (refreshes date and Wi-Fi state first). */
void wearable_shade_open(void);

/** Slide the shade out; gestures reach the launcher again immediately. */
void wearable_shade_close(void);

/** Non-zero while the shade is shown (or animating). */
int wearable_shade_is_open(void);

/**
 * @brief Route a gesture while the shade is open.
 *        SWIPE_UP closes the shade; everything else is swallowed.
 * @return 1 always (gesture consumed while the shade covers the screen).
 */
int wearable_shade_on_gesture(gui_shell_gesture_t gesture);

/** Re-read Wi-Fi state and update the button (call after provisioning closes). */
void wearable_shade_refresh(void);

#ifdef __cplusplus
}
#endif

#endif /* WEARABLE_SHADE_H */
