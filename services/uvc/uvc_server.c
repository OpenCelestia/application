// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/services/uvc.
 *
 * UVC server: USB Video Class gadget server, frame capture, config and stream control.
 */
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOG_TAG "UVC_SERVER"

#include "system_config.h"
#include "log.h"
#include "multimedia.h"
#include "system_time.h"
#include "uvc_media_compat.h"
#include "uvc_server.h"
#include "uvc_video.h"

typedef struct {
    int main_width;
    int main_height;
    int video_code;         /* 0-h264, 1-h265 */
    int fps;
    int iHandleV;           /* video handle */
    int iHandleA;           /* audio handle */
    multimedia_t *multimedia;
    int iVideoType;         /* camera stream index feeding the gadget */
    int iAudioType;
    int running;
} uvc_device_info_t;

static uvc_device_info_t g_uvcDevice = {
    .iHandleV = -1,
    .iHandleA = -1,
    .iVideoType = -1,
    .iAudioType = -1,
};

/* Save frame data to file (for debug). */
int uvc_save_frame_to_file(fw_frame_info *pframe, const char *prefix)
{
    if (!pframe || !pframe->pData || pframe->uiDataLen <= 0) {
        log_info("Invalid frame data");
        return -1;
    }
    char filename[256];
    long long ts = system_get_sys_run_time64();
    snprintf(filename, sizeof(filename), "/mnt/%lld_%dx%d.h264",
             prefix ? prefix : "frame", ts, pframe->iWidth, pframe->iHeight);
    FILE *fp = fopen(filename, "wb");
    if (!fp) {
        log_info("Cannot create file: %s", filename);
        return -1;
    }
    size_t written = fwrite(pframe->pData, 1, pframe->uiDataLen, fp);
    if (written != pframe->uiDataLen) {
        log_info("Incomplete write: expected %u bytes, wrote %zu", (unsigned)pframe->uiDataLen, written);
        fclose(fp);
        return -1;
    }
    fclose(fp);
    log_info("Frame saved: %s (size=%u, %dx%d, %s)",
                 filename, (unsigned)pframe->uiDataLen, pframe->iWidth, pframe->iHeight,
                 pframe->frame_type == 1 ? "I" : "P");
    return 0;
}

/* Poll one encoded frame from the broadcast ring buffer. */
int app_uvc_get_frame_cb(int nHandle, fw_frame_info *pframe, void* pDataCbUser)
{
    (void)nHandle;
    (void)pDataCbUser;
    if (g_uvcDevice.iHandleV < 0 || !g_uvcDevice.multimedia || !g_uvcDevice.multimedia->camera)
        return -1;
    media_frame_info_t mf = {0};
    int ret = g_uvcDevice.multimedia->camera->stream_get_frame(g_uvcDevice.iHandleV, &mf);
    if (ret || mf.data_len <= 0)
        return -1;
    pframe->code_type = mf.code_type;
    pframe->frame_type = mf.frame_type;
    pframe->uiDataLen = mf.data_len;
    pframe->seq_no = mf.seq_no;
    pframe->u64Time = mf.timestamp;
    pframe->iWidth = mf.width;
    pframe->iHeight = mf.height;
    pframe->pData = mf.data;
    return 0;
}

/* Host renegotiated the format: re-apply WxH on the feeding stream.
 * Fires right after UVC_EVENT_STREAMON (uvc_video.c control thread), so it
 * doubles as the "session started" hook. */
int app_uvc_set_resolution_cb(int nHandle, int width, int height)
{
    log_warn("set resolution handle:%d, width:%d, height:%d", nHandle, width, height);
    if (!g_uvcDevice.multimedia || !g_uvcDevice.multimedia->camera) return -1;
    if (g_uvcDevice.iVideoType < 0) return -1;
    media_video_enc_param_t mvenc = {0};
    g_uvcDevice.multimedia->camera->stream_get_enc_param(g_uvcDevice.iVideoType, &mvenc);
    mvenc.width = width;
    mvenc.height = height;
    g_uvcDevice.multimedia->camera->stream_set_enc_param(g_uvcDevice.iVideoType, &mvenc);
    /* Ask the VENC for an immediate IDR so the drop-until-IDR startup in
     * uvc_video.c does not wait for the next GOP boundary (gop=90 @30fps
     * would be up to 3s of dropped frames). */
    if (g_uvcDevice.multimedia->camera->stream_force_i_frame)
        g_uvcDevice.multimedia->camera->stream_force_i_frame(g_uvcDevice.iVideoType);
    return 0;
}

/* Tear the configfs gadget down so a later uvc.sh run starts from a clean g1
 * (uvc.sh itself has no uninstall path). Idempotent: missing dirs are fine. */
static void app_uvc_gadget_cleanup(void)
{
    system(
        "G=/sys/kernel/config/usb_gadget/g1; "
        "[ -d \"$G\" ] || exit 0; "
        "echo \"\" > \"$G/UDC\" 2>/dev/null; "
        "find \"$G\" -type l -delete 2>/dev/null; "
        "find \"$G\" -depth -mindepth 1 -type d -exec rmdir {} + 2>/dev/null; "
        "rmmod usb_f_uvc 2>/dev/null; "
        "true");
}

int app_uvc_init(multimedia_t *m, int stream_idx)
{
    if (!m || !m->camera) {
        log_error("uvc: invalid multimedia handle");
        return -1;
    }
    if (stream_idx < 0) {
        log_error("uvc: invalid stream index %d", stream_idx);
        return -1;
    }
    if (g_uvcDevice.running) {
        log_warn("uvc: already running (stream=%d)", g_uvcDevice.iVideoType);
        return 0;
    }

    g_uvcDevice.multimedia = m;

    media_video_enc_param_t mvenc = {0};
    if (m->camera->stream_get_enc_param(stream_idx, &mvenc) != 0 ||
        mvenc.width <= 0 || mvenc.height <= 0) {
        /* Sensible defaults for the video-mode group if the query fails. */
        mvenc.width = 2080;
        mvenc.height = 1536;
        mvenc.framerate = 30;
        mvenc.codec = MEDIA_CODEC_VIDEO_H264;
        log_warn("uvc: stream_get_enc_param(%d) failed, defaults %dx%d@%d",
                 stream_idx, mvenc.width, mvenc.height, mvenc.framerate);
    }
    fw_video_enc_param venc = {0};
    venc.width = mvenc.width;
    venc.height = mvenc.height;
    venc.framerate = mvenc.framerate > 0 ? mvenc.framerate : 30;
    if (mvenc.codec == MEDIA_CODEC_VIDEO_H264) venc.code_type = UVC_CODEC_TYPE_H264;
    else if (mvenc.codec == MEDIA_CODEC_VIDEO_H265) venc.code_type = UVC_CODEC_TYPE_H265;
    else venc.code_type = UVC_CODEC_TYPE_MJPEG;

    log_warn("uvc: starting gadget, stream=%d %dx%d@%d codec=%d",
             stream_idx, venc.width, venc.height, venc.framerate, venc.code_type);

    /* Previous gadget instance may still be bound (no uninstall in uvc.sh). */
    app_uvc_gadget_cleanup();

    char cmd[512] = {0};
    switch (venc.code_type) {
        case UVC_CODEC_TYPE_H264:
            snprintf(cmd, sizeof(cmd), "/usr/sbin/uvc.sh framebased h264 %d %d %d",
                     venc.width, venc.height, venc.framerate);
            break;
        case UVC_CODEC_TYPE_MJPEG:
            snprintf(cmd, sizeof(cmd), "/usr/sbin/uvc.sh mjpeg m %d %d %d",
                     venc.width, venc.height, venc.framerate);
            break;
        case UVC_CODEC_TYPE_H265:
            snprintf(cmd, sizeof(cmd), "/usr/sbin/uvc.sh framebased h265 %d %d %d",
                     venc.width, venc.height, venc.framerate);
            break;
        default:
            snprintf(cmd, sizeof(cmd), "/usr/sbin/uvc.sh framebased h264 %d %d %d",
                     venc.width, venc.height, venc.framerate);
            break;
    }
    system(cmd);
    printf("%s_%d cmd=%s \n", __FUNCTION__, __LINE__, cmd);

    g_uvcDevice.iVideoType = stream_idx;
    g_uvcDevice.iHandleV = -1;
    g_uvcDevice.iHandleA = -1;
    g_uvcDevice.iAudioType = -1;

    int ret = m->camera->stream_reg_client(stream_idx, &g_uvcDevice.iHandleV, NULL, NULL);
    if (ret != 0 || g_uvcDevice.iHandleV < 0) {
        log_error("uvc: reg_client(stream=%d) failed ret=%d", stream_idx, ret);
        app_uvc_gadget_cleanup();
        g_uvcDevice.iVideoType = -1;
        return -1;
    }
    log_warn("uvc: reg client video handle=%d", g_uvcDevice.iHandleV);

    ret = video_uvc_init(&venc, app_uvc_get_frame_cb, app_uvc_set_resolution_cb);
    if (ret < 0) {
        log_error("uvc: video_uvc_init failed ret=%d", ret);
        m->camera->stream_unreg_client(g_uvcDevice.iHandleV);
        g_uvcDevice.iHandleV = -1;
        g_uvcDevice.iVideoType = -1;
        app_uvc_gadget_cleanup();
        return -1;
    }

    g_uvcDevice.running = 1;
    log_warn("uvc: started (stream=%d handle=%d)", stream_idx, g_uvcDevice.iHandleV);
    return 0;
}

int app_uvc_exit(void)
{
    if (!g_uvcDevice.running) {
        log_info("uvc: not running, nothing to stop");
        return 0;
    }

    video_uvc_exit();

    if (g_uvcDevice.multimedia && g_uvcDevice.multimedia->camera &&
        g_uvcDevice.iHandleV >= 0) {
        g_uvcDevice.multimedia->camera->stream_unreg_client(g_uvcDevice.iHandleV);
        log_warn("uvc: unreg client handle=%d", g_uvcDevice.iHandleV);
    }
    g_uvcDevice.iHandleV = -1;
    g_uvcDevice.iVideoType = -1;

    app_uvc_gadget_cleanup();

    g_uvcDevice.running = 0;
    log_warn("uvc: stopped");
    return 0;
}

int app_uvc_is_running(void)
{
    return g_uvcDevice.running ? 1 : 0;
}
