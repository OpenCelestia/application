// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/packages/wearable.
 *
 * Luna video call app dynamic entry point, loaded by the launcher via dlopen.
 * Call logic lives in video_call_core.c; this form owns the 240x240 widgets,
 * the physical-key map and the LVGL timer.
 */
#define LOG_TAG "WEARABLE_VIDEO_CALL_ENTRY"

#include "app_main.h"
#include "log.h"
#include "lvgl.h"
#include "wearable_video_call_ui.h"

#define APP_ENTRY_EXPORT __attribute__((visibility("default"))) __attribute__((used))

APP_ENTRY_EXPORT int app_entry_start_video_call(lv_obj_t *main)
{
    if (!main)
        return -1;

    log_info("video call app entry (nebula dev-link, audio + uplink only)");

    /* The core posts TALK_OUT through the notification service and resizes the
     * uplink through the multimedia camera ops: both handles must exist. */
    if (!app_main_get_notification() || !app_main_get_multimedia()) {
        log_info("opening framework handles for video call");
        (void)app_main_open_framework_handles();
        if (!app_main_get_notification() || !app_main_get_multimedia()) {
            log_error("notification/multimedia open failed for video call");
            return -1;
        }
    }

    if (wearable_video_call_ui_create(main) != 0) {
        log_error("video call UI create failed");
        return -1;
    }

    log_info("video call app entry: UI created, parent=%p", (void *)main);
    return 0;
}

static int (*const s_keep_app_entry_video_call)(lv_obj_t *) = app_entry_start_video_call;
