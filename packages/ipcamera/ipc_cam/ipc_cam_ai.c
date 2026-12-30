// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * AI detection switches and TF format requested by the phone: applies AI
 * params to the camera AI manager, formats with recording paused.
 */
#define LOG_TAG "IPCAMERA_AI"

#include "ipc_cam_ai.h"
#include "app_main.h"
#include "multimedia.h"
#include "ipc_cam_storage.h"
#include "ipc_cam_record.h"
#include "log.h"

#include <string.h>

#define IPC_CAM_AI_CFG_MAX    16

static media_ai_param_t s_ai_param;

int ipc_cam_ai_sd_format(void)
{
    int ret;

    ipc_cam_record_set_paused(1);
    ret = ipc_cam_storage_format();
    ipc_cam_record_set_paused(0);
    return ret;
}

/* Phone human detect maps to fw_ai_config.ini [ai_object_enable] body.
 * ai_manager_init only loads HAL models whose enable bit is set; a shipped
 * ini that leaves every object at 0 starts runtime with no inference. */
static void ipc_cam_ai_set_body_enable(int enable)
{
    multimedia_t *mm = (multimedia_t *)app_main_get_multimedia();
    media_ai_config_t cfg[IPC_CAM_AI_CFG_MAX];
    int mode_count = 0;
    int count;
    int i;
    int want = enable ? 1 : 0;
    int changed = 0;

    if (mm == NULL || mm->camera == NULL ||
        mm->camera->ai_get_config == NULL || mm->camera->ai_set_config == NULL)
        return;

    memset(cfg, 0, sizeof(cfg));
    count = mm->camera->ai_get_config(cfg, &mode_count);
    if (count <= 0)
        return;
    if (count > IPC_CAM_AI_CFG_MAX)
        count = IPC_CAM_AI_CFG_MAX;

    for (i = 0; i < count; i++) {
        if (cfg[i].type != MEDIA_AI_TARGET_HUMAN_SHAPE)
            continue;
        if (cfg[i].enable != want) {
            cfg[i].enable = want;
            changed = 1;
        }
    }
    if (!changed)
        return;
    if (mm->camera->ai_set_config(cfg) != 0)
        log_warn("ai_set_config body enable=%d failed", want);
    else
        log_info("human detect body enable=%d", want);
}

static int ipc_cam_ai_params_apply(const media_ai_param_t *param)
{
    multimedia_t *mm = (multimedia_t *)app_main_get_multimedia();
    int ai_idx = -1;

    if (mm == NULL || mm->camera == NULL || mm->camera->set_ai_enabled == NULL)
        return -1;
    if (param->human_enable &&
        (mm->camera->stream_index_by_role == NULL ||
         mm->camera->stream_index_by_role("ai", &ai_idx) != 0 || ai_idx < 0)) {
        log_warn("human detect refused: video config has no ai stream");
        return -1;
    }
    /* The ai stream is "always_on" in the video JSON, so toggling detection
     * does not touch the VI layout and preview/record do not hitch. */
    ipc_cam_ai_set_body_enable(param->human_enable);
    mm->camera->set_ai_enabled(param->human_enable ? 1 : 0);
    s_ai_param = *param;
    return 0;
}

int ipc_cam_ai_params_changed(int md_enable, int md_sens,
                              int human_enable, int human_sens)
{
    media_ai_param_t param = {
        .md_enable = md_enable,
        .md_sensitivity = md_sens,
        .human_enable = human_enable,
        .human_sensitivity = human_sens,
    };

    return ipc_cam_ai_params_apply(&param);
}

int ipc_cam_ai_enabled(void)
{
    return (s_ai_param.human_enable || s_ai_param.md_enable) ? 1 : 0;
}

void ipc_cam_ai_init(void)
{
    multimedia_t *mm = (multimedia_t *)app_main_get_multimedia();
    media_ai_param_t param;

    if (mm == NULL || mm->camera == NULL || mm->camera->ai_get_param == NULL ||
        mm->camera->ai_get_param(&param) != 0)
        return;
    log_info("boot AI params md=%d human=%d", param.md_enable, param.human_enable);
    (void)ipc_cam_ai_params_apply(&param);
}
