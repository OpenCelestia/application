// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * AI detection switches and TF format. See ipc_cam_ai.c.
 */
#ifndef IPCAMERA_AI_H
#define IPCAMERA_AI_H

/** @return 1 when any detection is enabled in fw_ai_config.ini. */
int ipc_cam_ai_enabled(void);

/** Load the saved switches and start detection when it was left on. */
void ipc_cam_ai_init(void);

/** Phone changed the detection params. @return 0 when applied. */
int ipc_cam_ai_params_changed(int md_enable, int md_sens,
                              int human_enable, int human_sens);

/** Format the card with recording paused. @return 0 on success. */
int ipc_cam_ai_sd_format(void);

#endif /* IPCAMERA_AI_H */
