// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Luna Wi-Fi QR provisioning: scan a phone Wi-Fi QR code and connect.
 */
#ifndef WEARABLE_WIFI_PROVISION_H
#define WEARABLE_WIFI_PROVISION_H

#include "gui_shell.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Non-zero while any provisioning page is shown or tearing down. */
int wearable_wifi_provision_is_open(void);

/**
 * @brief Open the provisioning flow (scan page first).
 * @param parent Screen-level parent (same parent the shade uses).
 * @return 0 opened (or already open; while connecting the current attempt is
 *         cancelled and the flow returns to the scan page), -1 busy closing /
 *         invalid args.
 */
int wearable_wifi_provision_open(lv_obj_t *parent);

/**
 * @brief Route a gesture while provisioning is open.
 *        SWIPE_UP requests close; everything else is swallowed.
 * @return 1 always (gesture consumed while the flow covers the screen).
 */
int wearable_wifi_provision_on_gesture(gui_shell_gesture_t gesture);

#ifdef __cplusplus
}
#endif

#endif /* WEARABLE_WIFI_PROVISION_H */
