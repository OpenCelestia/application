// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Lifecycle coordinator for the shared dashcam core: drives loop recording and
 * the RTSP server using fw_video_config.json stream roles (per-form values in
 * dashcam_platform.h). UI-agnostic: preview objects/timers are owned by the
 * per-form UI modules (Luna wearable / Nova tablet).
 */
#ifndef APPLICATION_DASHCAM_CORE_H
#define APPLICATION_DASHCAM_CORE_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the dashcam pipeline (record + rtsp) on a worker thread.
 * @details Blocking bring-up (card mount, recorder open, RTSP listen) never
 *          runs on the LVGL thread; preview starts separately on LVGL thread.
 * @return 0 on success, negative on failure.
 */
int dashcam_core_start(void);

/** Stop the pipeline (joins the start worker, flushes the current segment). */
void dashcam_core_stop(void);

int dashcam_core_is_running(void);

/** @return 1 while async pipeline bring-up thread is still running. */
int dashcam_core_is_starting(void);

/**
 * @brief Enable/disable loop recording while the app stays open.
 * @details Preview and RTSP remain running; only the main-stream recorder
 *          is paused/resumed (touch REC button / physical ENTER key).
 */
void dashcam_core_set_active(int active);

/** @return 1 when recording is enabled (not manually paused). */
int dashcam_core_is_active(void);

#ifdef __cplusplus
}
#endif

#endif /* APPLICATION_DASHCAM_CORE_H */
