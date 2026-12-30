// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/services/uvc.
 *
 * UVC video: device open/close, buffer handling, and encode parameter config.
 */
#define LOG_TAG "UVC_VIDEO"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <dirent.h>
#include <fcntl.h>
#include <getopt.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <errno.h>

#include "uvc_common.h"
#include "uvc_video.h"
#include "log.h"
#define log_info_app log_info
#define log_warn_app log_warn
#define log_error_app log_error
#include "system_time.h"

#define THREAD_PRIO -1
#define PRINT(fmt, ...) printf("[video] " fmt, ##__VA_ARGS__)

#define VIDEO_MAX_COUNT         1

struct video_param_t{
    unsigned short fps;
    unsigned int max_width;
    unsigned int max_height;
    int  dev_id;
    int  ch_id;
    char *isp_cfg;
    unsigned short goplen;
    unsigned short target_kbps;
    unsigned short max_kbps;
    BITRATE_CTRL_MODE_E br_mode;
    int venc_handle;

    char* uvc_devname;
    struct uvc_device* udev;
    pthread_t uvc_ctrl_th;
    pthread_t uvc_stream_th;
    int uvc_ctrl_th_created;
    int uvc_stream_th_created;
    volatile int is_running;
    volatile int is_streaming;
    volatile int wait_idr;   /* drop frames until the first IDR after STREAMON */
    int codec_type;          /* UVC_CODEC_TYPE_* (MJPEG frames are self-contained) */

    AA_STREAM_CB get_frame_fun;
    AA_RESOLUTION_CB set_resoluton_fun;
};

static struct video_param_t video[VIDEO_MAX_COUNT] = {
{
    .max_width = 2944,
    .max_height = 1664,
    .isp_cfg = "/etc/config/isp_gc5603_mipi_2lane_av200.conf",
    .fps = 30,
    .dev_id = 0,
    .ch_id = 0,
    .goplen = 25*2,
    .target_kbps = 1024,
    .max_kbps = 1024,
    .br_mode  = BR_MODE_VBR,
    .uvc_devname = "/dev/video8",
    .is_streaming = 0,
}
};
#define  UVC_STREAMING_MAXPKT   (512)

static int g_s32DualCisMode = 0;
static int g_s32UvcDevCnt = 1;

static int change_resolution(int dev_id, int ch, int venc_handle, int width, int height)
{
    log_warn_app("set resoluton: id:%d, chn:%d, venc_handle:%d, width:%d, heigt:%d", dev_id, ch, venc_handle, width, height);
    video[dev_id].set_resoluton_fun(venc_handle, width, height);
    return 0;
}

/* UVC control events (SETUP/STREAMON/STREAMOFF) thread. */
static void *video_uvc_control_th(void *arg)
{
    int ret;
    __u32 events;
    struct video_param_t *video = (struct video_param_t *)arg;
    fd_set cfds;
    struct timeval tv;

    while (video->is_running) {
        FD_ZERO(&cfds);
        /* We want both setup and data events on UVC interface.. */
        FD_SET(video->udev->uvc_fd, &cfds);
        tv.tv_sec = 0;
        tv.tv_usec = 200 * 1000; /* wake up regularly so exit is responsive */
        ret = select(video->udev->uvc_fd + 1, NULL, NULL, &cfds, &tv);
        if (-1 == ret) {
            if (errno == EINTR)
                continue;
            PRINT("select error %d, %s\n", errno, strerror(errno));
            system_sleep_ms(10);
            continue;
        }
        if (0 == ret)
            continue;
        if (FD_ISSET(video->udev->uvc_fd, &cfds)) {
            events = uvc_events_process(video->udev);
            if(events == UVC_EVENT_STREAMON && video->udev->is_streaming)
            {
                PRINT("%s change resolution\n", __func__);
                video->is_streaming = 0;
                /* Start each host session on an IDR: the broadcast ring hands
                 * us mid-GOP P-frames otherwise and the host decoder stays
                 * black until the next I-frame (or resets the endpoint). */
                video->wait_idr = (video->codec_type != UVC_CODEC_TYPE_MJPEG);
                if (video->set_resoluton_fun)
                    change_resolution(video->dev_id, video->ch_id, video->venc_handle,
                                      video->udev->width, video->udev->height);
                video->is_streaming = 1;
            }
            else if(events == UVC_EVENT_STREAMOFF && !video->udev->is_streaming)
            {
                video->is_streaming = 0;
            }
        }
    }
    return NULL;
}

/* UVC payload streaming thread: poll one encoded frame, push to the gadget. */
static void *video_uvc_stream_th(void *arg)
{
    int ret;
    struct video_param_t *video = (struct video_param_t *)arg;
    fd_set dfds;
    struct timeval tv;
    unsigned long long lastt = 0;
    unsigned long long curt = 0;

    while (video->is_running) {
        FD_ZERO(&dfds);
        FD_SET(video->udev->uvc_fd, &dfds);
        tv.tv_sec = 0;
        tv.tv_usec = 20 * 1000; /* 30fps input -> poll faster than a frame */
        ret = select(video->udev->uvc_fd + 1, NULL, &dfds, NULL, &tv);
        if (-1 == ret) {
            if (errno == EINTR)
                continue;
            PRINT("select error %d, %s\n", errno, strerror(errno));
            system_sleep_ms(5);
            continue;
        }
        if (0 == ret)
            continue;
        if (FD_ISSET(video->udev->uvc_fd, &dfds)) {
            if (video->is_streaming) {
                fw_frame_info frame = {0};
                int ret_get = video->get_frame_fun(0, &frame, NULL);
                if(ret_get == 0)
                {
                    if (video->wait_idr && frame.frame_type != 1) {
                        /* Drop mid-GOP frames until the encoder gives us an
                         * IDR; frames are consumed either way (no backlog). */
                        continue;
                    }
                    video->wait_idr = 0;
                    curt = system_get_sys_run_time64();
                    if(curt-lastt >= 2000)
                    {
                        log_warn_app("uvc_video_process one frame len=%d curt=%lld \n", frame.uiDataLen, curt);
                        lastt = curt;
                    }

                    uvc_video_process(video->udev, frame.pData, frame.uiDataLen);
                }
            }else{
                system_sleep_ms(5);
            }
        }
    }
    return NULL;
}

/**
 * @brief Check whether the device is a valid video device.
 * @param device_path Path to the device node (e.g. /dev/video0).
 * @return 1 if valid, 0 if invalid or not a video device.
 */
static int is_valid_video_device(const char *device_path)
{
    int fd;
    struct v4l2_capability cap;

    fd = open(device_path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }

    /* Query device capabilities */
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
        close(fd);

        /* Accept CAPTURE, OUTPUT or STREAMING devices */
        if (cap.capabilities & (V4L2_CAP_VIDEO_CAPTURE |
                               V4L2_CAP_VIDEO_OUTPUT |
                               V4L2_CAP_STREAMING)) {
            printf("Valid video device: %s\n", device_path);
            printf("  Driver: %s\n", cap.driver);
            printf("  Card: %s\n", cap.card);
            printf("  Bus info: %s\n", cap.bus_info);
            return 1;
        }
    }

    close(fd);
    return 0;
}

/**
 * @brief Get the first available video device.
 * @param device_path Output buffer for the device path.
 * @param path_size Size of the path buffer.
 * @return 1 on success (device found), 0 on failure (no device or buffer too small).
 */
static int get_first_available_video_device(char *device_path, size_t path_size)
{
    for (int i = 0; i < 32; i++) {  /* Check /dev/video0 to video31 */
        char temp_path[64];
        snprintf(temp_path, sizeof(temp_path), "/dev/video%d", i);

        if (access(temp_path, F_OK) == 0) {
            if (is_valid_video_device(temp_path)) {
                printf("%s is a valid video device\n", temp_path);
                if (device_path && path_size > strlen(temp_path)) {
                    strncpy(device_path, temp_path, path_size - 1);
                    device_path[path_size - 1] = '\0';
                    return 1;  /* Device found */
                }
            }
        }
    }

    printf("No available video devices found\n");
    if (device_path && path_size > 0) {
        device_path[0] = '\0';  /* Ensure output string is empty */
    }
    return 0;  /* Device not found */
}

int video_uvc_init(fw_video_enc_param *pvenc, AA_STREAM_CB get_frame_fun, AA_RESOLUTION_CB set_resolution_fun)
{
    int ret;
    /* MJPEG carries 8MP frames (~30MB/s): must ride bulk transport like
     * uvc.sh loads usb_f_uvc (uvc_use_bulk=1); keep both sides in sync. */
    int mode = (pvenc->code_type == UVC_CODEC_TYPE_MJPEG) ? 1 : 0;
    static char video0_device_name[64];

    g_s32DualCisMode = 1;

    if (get_first_available_video_device(video0_device_name, sizeof(video0_device_name))) {
        video[0].uvc_devname = video0_device_name;
        printf("[UVC] Using video device: %s\n", video[0].uvc_devname);
    } else {
        strncpy(video0_device_name, "/dev/video8", sizeof(video0_device_name) - 1);
        video0_device_name[sizeof(video0_device_name) - 1] = '\0';
        video[0].uvc_devname = video0_device_name;
        printf("[UVC] No available device found, using default: %s\n", video[0].uvc_devname);
    }

    for (int i=0; i<g_s32UvcDevCnt; i++)
    {
        /* open uvc device before venc thread */
        ret = uvc_open(&video[i].udev, video[i].uvc_devname);
        if(video[i].udev == NULL || ret < 0)
        {
            log_error_app("uvc open failed");
            return ret;
        }

        video[i].udev->uvc_devname = video[i].uvc_devname;
        video[i].udev->bulk = mode; //ISO
        video[i].udev->run_standalone = 1;
        video[i].udev->io   = IO_METHOD_MMAP;
        video[i].udev->nbufs = 2; /* Ping-Pong buffers */
        video[i].udev->mult  = 0;
        video[i].udev->burst = 0;
        video[i].udev->speed = USB_SPEED_HIGH;
        video[i].udev->height =  pvenc->height;
        video[i].udev->width = pvenc->width;
        video[i].get_frame_fun = get_frame_fun;
        video[i].udev->user_dev = &video[i];
        video[i].udev->maxpkt = UVC_STREAMING_MAXPKT;
        video[i].set_resoluton_fun = set_resolution_fun;
        video[i].codec_type = pvenc->code_type;
        /* Align the app-side probe/commit format table with the actual encode
         * params (fcc + frames[0] WxH). Without this the table stays at the
         * static default (MJPEG 1280x960) while uvc.sh advertises
         * framebased-h264 2080x1536 in configfs: the host then commits
         * bFormatIndex=1 which the app misreads as MJPG 1280x960, mislabels
         * dev->fcc and fires a bogus 1280x960 change_resolution callback. */
        uvc_video_config_encode_param(pvenc);
        /* Init UVC events. */
        uvc_events_init(video[i].udev, g_s32DualCisMode);

        video[i].is_running = 1;

        log_warn_app("start open stream.");
        ret = pthread_create(&video[i].uvc_ctrl_th, NULL, video_uvc_control_th, &video[i]);
        if (ret != 0) {
            log_error_app("uvc control thd create failed: %d", ret);
            video[i].is_running = 0;
            uvc_close_dev(video[i].udev);
            video[i].udev = NULL;
            return -1;
        }
        video[i].uvc_ctrl_th_created = 1;

        ret = pthread_create(&video[i].uvc_stream_th, NULL, video_uvc_stream_th, &video[i]);
        if (ret != 0) {
            log_error_app("uvc stream thd create failed: %d", ret);
            video[i].is_running = 0;
            if (video[i].uvc_ctrl_th_created) {
                pthread_join(video[i].uvc_ctrl_th, NULL);
                video[i].uvc_ctrl_th_created = 0;
            }
            uvc_close_dev(video[i].udev);
            video[i].udev = NULL;
            return -1;
        }
        video[i].uvc_stream_th_created = 1;
    }
    log_info_app("start uvc succes");

    return 0;
}

int video_uvc_exit(void)
{
    int i;

    for (i = 0; i < g_s32UvcDevCnt; i++) {
        video[i].is_running = 0;
    }
    for (i = 0; i < g_s32UvcDevCnt; i++) {
        if (video[i].uvc_stream_th_created) {
            pthread_join(video[i].uvc_stream_th, NULL);
            video[i].uvc_stream_th_created = 0;
        }
        if (video[i].uvc_ctrl_th_created) {
            pthread_join(video[i].uvc_ctrl_th, NULL);
            video[i].uvc_ctrl_th_created = 0;
        }
        if (video[i].udev) {
            uvc_close_dev(video[i].udev);
            video[i].udev = NULL;
        }
        video[i].is_streaming = 0;
    }
    return 0;
}
