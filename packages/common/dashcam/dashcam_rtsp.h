// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * RTSP server start/stop wrapper for the shared dashcam core. The live
 * channel filter (vs0 vs vs1) is per-form: see DASHCAM_RTSP_LIVE_CHANNEL in
 * dashcam_platform.h.
 */
#ifndef APPLICATION_DASHCAM_RTSP_H
#define APPLICATION_DASHCAM_RTSP_H

int dashcam_rtsp_start(void);
void dashcam_rtsp_stop(void);
int dashcam_rtsp_is_running(void);

#endif /* APPLICATION_DASHCAM_RTSP_H */
