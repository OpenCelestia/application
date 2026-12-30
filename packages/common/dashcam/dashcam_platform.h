// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Per-form parameters for the shared dashcam core (packages/common/dashcam).
 * Defaults match the Luna wearable build; the Nova tablet build overrides the
 * values below via Makefile -D flags (see packages/{wearable,tablet}/Makefile).
 *
 * Keep this file free of any LVGL / launcher includes: the core modules built
 * from this directory are shared by both GUI forms and must stay UI-agnostic.
 */
#ifndef APPLICATION_DASHCAM_PLATFORM_H
#define APPLICATION_DASHCAM_PLATFORM_H

/* Mount point that holds the dashcam tree.
 * Luna: TF card managed by the storage service (default mount /mnt/tfcard).
 * Nova: SD card mounted at /mnt by rootfs mount_install.sh. */
#ifndef DASHCAM_STORAGE_MOUNT
#define DASHCAM_STORAGE_MOUNT       "/mnt/tfcard"
#endif

/* Root directory created under the mount (dedicated dashcam-only tree; never
 * shared with the camera album so loop-segment cleanup cannot touch other
 * apps' files). */
#ifndef DASHCAM_STORAGE_ROOT_NAME
#define DASHCAM_STORAGE_ROOT_NAME   "Dashcam"
#endif

/* 1 = use the framework storage service (tfcard hotplug status + mount).
 * 0 = plain POSIX mount checks against DASHCAM_STORAGE_MOUNT. Nova uses 0:
 * its SD is non-removable and already mounted by mount_install.sh, so the
 * tfcard service's own mount/monitor logic must not run on top of it. */
#ifndef DASHCAM_USE_STORAGE_SERVICE
#define DASHCAM_USE_STORAGE_SERVICE 1
#endif

/* fw_video_config.json stream role feeding the recorder main H.264 track.
 * Luna: dedicated "dashcam" role (1080p). Nova phase 1: reuse "main" until a
 * dedicated dashcam stream is added to the Nova video config. */
#ifndef DASHCAM_ROLE_RECORD
#define DASHCAM_ROLE_RECORD         "dashcam"
#endif

/* Secondary snapshot role appended to photos (NOVAJPG2 footer, camera-app
 * format) so the album can show a small sub JPEG instead of decoding the 8MP
 * original (a 23 MB DMA decode buffer is not allocatable). NULL = single
 * capture only (Luna). Nova: "picture_bg" (800x480 MJPEG). */
#ifndef DASHCAM_ROLE_PICTURE_SUB
#define DASHCAM_ROLE_PICTURE_SUB    NULL
#endif

/* Second H.264 track recorded into the same MP4 for lightweight on-device
 * playback (player->set_video_track(1)); NULL = single-track recording.
 * Luna: none. Nova: "preview_bg" (800x480 sub stream). */
#ifndef DASHCAM_ROLE_RECORD_SUB
#define DASHCAM_ROLE_RECORD_SUB     NULL
#endif

/* Free-space floor (MiB) enforced before each segment by deleting the oldest
 * loop segments. Must cover the largest segment plus headroom: Luna single
 * track ~30 MB/min; Nova dual track ~75 MB/min (3-min segment ~225 MB). */
#ifndef DASHCAM_MIN_FREE_MB
#define DASHCAM_MIN_FREE_MB         300
#endif

/* RTSP live channel filter (0 = vs0/main, 1 = vs1/sub). Luna: 1 (sub-only).
 * Nova phase 1: 0 (vs0) until a dashcam_rtsp stream exists in video config. */
#ifndef DASHCAM_RTSP_LIVE_CHANNEL
#define DASHCAM_RTSP_LIVE_CHANNEL   1
#endif

#endif /* APPLICATION_DASHCAM_PLATFORM_H */
