// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Dashcam still capture: picture-channel MJPEG (role=picture) →
 * <dashcam root>/Photo/*.jpg. Runs off the LVGL thread (capture blocks).
 */
#ifndef APPLICATION_DASHCAM_CAPTURE_H
#define APPLICATION_DASHCAM_CAPTURE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Trigger a snap on a worker thread (non-blocking for LVGL).
 * @return 0 if queued/started, -1 if busy or app not ready.
 */
int dashcam_capture_trigger(void);

/** @return 1 while a snap worker is running (includes post-restore settle). */
int dashcam_capture_busy(void);

/** @return 1 when not busy and camera VIDEO_RECORD pipeline has settled. */
int dashcam_capture_ready(void);

/** Wait until snap worker finishes (exit path). */
void dashcam_capture_wait_idle(void);

/**
 * @brief Load the embedded sub JPEG appended after a snapshot (NOVAJPG2).
 * @param path  Photo file path.
 * @param data  malloc'd sub JPEG buffer (caller frees via system_free).
 * @param size  Sub JPEG length in bytes.
 * @param width/height  Sub image dimensions (may be NULL).
 * @return 0 when a sub image exists, negative otherwise.
 */
int dashcam_capture_photo_load_sub(const char *path, void **data, size_t *size,
                                   unsigned *width, unsigned *height);

#ifdef __cplusplus
}
#endif

#endif /* APPLICATION_DASHCAM_CAPTURE_H */
