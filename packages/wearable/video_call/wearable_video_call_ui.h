// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/packages/wearable.
 *
 * Luna video call UI (240x240 round LCD): device list, outgoing call, incoming
 * ring and in-call status, driven by the shared video call core.
 */
#ifndef WEARABLE_VIDEO_CALL_UI_H
#define WEARABLE_VIDEO_CALL_UI_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Create the video call UI on the launcher app root.
 * @param launcher_main Root object handed to the app entry.
 * @return 0 on success, negative on invalid arguments or build failure.
 */
int wearable_video_call_ui_create(lv_obj_t *launcher_main);

/**
 * @brief Tear the UI down and release the call core (app destroy symbol).
 * @details Ends any call in progress, stops the nebula service (Luna policy)
 *          and returns keypad focus to the launcher home.
 */
void wearable_video_call_ui_destroy(void);

#ifdef __cplusplus
}
#endif

#endif /* WEARABLE_VIDEO_CALL_UI_H */
