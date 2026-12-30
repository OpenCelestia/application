// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/services/uvc.
 *
 * UVC server: init and run UVC thread (h264/h265/mjpeg). Requires WiFi driver closed when in use.
 */
#ifndef APPLICATION_UVC_SERVER_H
#define APPLICATION_UVC_SERVER_H

#include "multimedia.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start UVC gadget streaming from a camera stream.
 * @param m Opened multimedia handle (caller owns the lifetime).
 * @param stream_idx Camera stream index to feed into the UVC gadget
 *                   (e.g. the record-role stream for live video output).
 * @return 0 on success, negative error code on failure.
 * @details Configures the UVC gadget via /usr/sbin/uvc.sh using the stream's
 *          encode parameters, registers a broadcast client on the stream and
 *          spawns the UVC control/streaming threads.
 */
int app_uvc_init(multimedia_t *m, int stream_idx);

/**
 * @brief Stop UVC streaming and release the camera stream client.
 * @details Joins the UVC threads, closes the V4L2 output device, unregisters
 *          the broadcast client and tears the configfs gadget down.
 * @return 0 on success, negative error code on failure.
 */
int app_uvc_exit(void);

/**
 * @brief Whether UVC streaming is currently active.
 * @return 1 active, 0 inactive.
 */
int app_uvc_is_running(void);

#ifdef __cplusplus
}
#endif

#endif /* APPLICATION_UVC_SERVER_H */
