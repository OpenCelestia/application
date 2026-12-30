// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Luna video call parameters.
 */
#ifndef APPLICATION_VIDEO_CALL_PLATFORM_H
#define APPLICATION_VIDEO_CALL_PLATFORM_H

/* nebula is loaded on first use to save memory. It references zxing_scan_qrcode without a
 * DT_NEEDED entry, so libzxing has to be loaded first. */
#define VIDEO_CALL_NEBULA_SO_PATH           "libnebula_protocol.so"
#define VIDEO_CALL_PRELOAD_SO               "libzxing.so"

/* Name shown in the peer's device list. */
#define VIDEO_CALL_DEVICE_NAME              "luna"
/* fw_video_config.json role of the stream pushed to the peer. */
#define VIDEO_CALL_UPLINK_ROLE              "dashcam_rtsp"
/* PCM WAV, 8k/16k mono 16-bit. */
#define VIDEO_CALL_RING_FILE                "/usr/apps/video_call/res/Ring.wav"

/* Budgets in ms. */
#define VIDEO_CALL_CONNECT_TIMEOUT_MS       5000    /* TCP connect */
#define VIDEO_CALL_LINK_TIMEOUT_MS          5000    /* peer's answer to the link request */
#define VIDEO_CALL_CONNECT_WATCHDOG_MS      30000   /* whole attempt, audio open included */
#define VIDEO_CALL_RING_TIMEOUT_MS          30000   /* no answer / missed call */
#define VIDEO_CALL_NOTICE_MS                2000    /* ended-call notice on screen */

#define VIDEO_CALL_MAX_DEVICES              8

#endif /* APPLICATION_VIDEO_CALL_PLATFORM_H */
