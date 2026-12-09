// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/packages/tablet.
 *
 * Settings > Bluetooth diagnostics page. Status (stack/transport/HCI ready)
 * and start/stop go exclusively through net->ble (network_t.ble ops) —
 * no HAL headers, no vendor (atbm) access, no in-process BLE host here.
 */
#ifndef APPLICATION_TABLET_SETTING_BLE_H
#define APPLICATION_TABLET_SETTING_BLE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "tablet_common.h"

/** @brief Create the Bluetooth diagnostics page inside a settings tab.
 *  @param parent Tab content object hosting the page.
 *  @return LV_RESULT_OK on success, LV_RESULT_INVALID if parent is NULL. */
lv_result_t tablet_setting_ble_create(lv_obj_t *parent);

/** @brief Destroy the diagnostics page; stops the advertiser process and the
 *         BLE controller if this page started them.
 *  @return LV_RESULT_OK. */
lv_result_t tablet_setting_ble_close(void);

#ifdef __cplusplus
}
#endif

#endif /* APPLICATION_TABLET_SETTING_BLE_H */
