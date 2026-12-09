// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Scheme B: ipc_main is not linked with -lnetwork, but static libs (e.g. nebula
 * ntp_sync) still reference wifi_event_*. Provide trampolines that dlopen
 * libnetwork.so on first use.
 *
 * libnetwork.so needs media_video_payload_is_keyframe from libmultimedia.so.
 * Settings (flash /usr/apps/setting) DT_NEEDED libnetwork, but multimedia is
 * placed on the USB disk at /mnt/install. Without that tree, dlopen(setting)
 * fails on the missing symbol, and storage mode has to open Settings first.
 * nova_main therefore provides the same symbol so Settings can open without
 * the USB disk. multimedia can still be dlopened later.
 */
#define LOG_TAG "APP MAIN"

#include <stddef.h>
#include <dlfcn.h>

#include "config.h"
#include "log.h"

/* Match multimedia.h media_video_codec_t values used by keyframe detect. */
#define APP_MEDIA_CODEC_VIDEO_H264 0
#define APP_MEDIA_CODEC_VIDEO_H265 2

static int app_main_h264_annexb_has_idr(const unsigned char *p, unsigned int len)
{
    unsigned int i = 0;

    if (!p || len < 5)
        return 0;
    while (i + 3u < len) {
        unsigned int sc = 0;

        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)
            sc = 3;
        else if (i + 4u < len && p[i] == 0 && p[i + 1] == 0 &&
                 p[i + 2] == 0 && p[i + 3] == 1)
            sc = 4;
        else {
            i++;
            continue;
        }
        {
            unsigned int off = i + sc;
            unsigned int nal;

            if (off >= len)
                break;
            nal = (unsigned int)(p[off] & 0x1f);
            if (nal == 5u)
                return 1;
            i = off + 1;
        }
    }
    return 0;
}

static int app_main_h265_annexb_has_irap(const unsigned char *p, unsigned int len)
{
    unsigned int i = 0;

    if (!p || len < 6)
        return 0;
    while (i + 3u < len) {
        unsigned int sc = 0;

        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)
            sc = 3;
        else if (i + 4u < len && p[i] == 0 && p[i + 1] == 0 &&
                 p[i + 2] == 0 && p[i + 3] == 1)
            sc = 4;
        else {
            i++;
            continue;
        }
        {
            unsigned int off = i + sc;
            unsigned int nal_type;

            if (off + 1u >= len)
                break;
            nal_type = ((unsigned int)p[off] >> 1) & 0x3fu;
            if (nal_type >= 16u && nal_type <= 21u)
                return 1;
            if (nal_type == 32u || nal_type == 33u)
                return 1;
            i = off + 2;
        }
    }
    return 0;
}

/*
 * Exported for libnetwork.so when libmultimedia.so is not yet on LD path
 * (factory boot / USB MSC mode before Settings switches to local).
 */
int media_video_payload_is_keyframe(int codec_mode, const unsigned char *data,
                                    unsigned int len)
{
    if (!data || len < 2)
        return 0;
    if (codec_mode == APP_MEDIA_CODEC_VIDEO_H264) {
        if (app_main_h264_annexb_has_idr(data, len))
            return 1;
        return ((unsigned int)data[0] & 0x1fu) == 5u;
    }
    if (codec_mode == APP_MEDIA_CODEC_VIDEO_H265) {
        unsigned int nal;

        if (app_main_h265_annexb_has_irap(data, len))
            return 1;
        nal = ((unsigned int)data[0] >> 1) & 0x3fu;
        if (nal >= 16u && nal <= 21u)
            return 1;
        return (nal == 32u || nal == 33u);
    }
    return 0;
}

typedef void (*wifi_event_handler_t)(const void *event);
typedef int (*wifi_event_init_fn)(void);
typedef int (*wifi_event_reg_fn)(int type, wifi_event_handler_t handler);

static void *app_main_ensure_multimedia_so(void)
{
    static void *mm_handle;

    if (!mm_handle) {
        mm_handle = dlopen("libmultimedia.so", RTLD_NOW | RTLD_GLOBAL);
        if (!mm_handle)
            log_error("dlopen libmultimedia.so (stub): %s", dlerror());
    }
    return mm_handle;
}

static void *app_main_network_so(void)
{
    static void *handle;

    if (!handle) {
        /* multimedia optional — keyframe symbol lives in this TU for flash boot */
        (void)app_main_ensure_multimedia_so();
        handle = dlopen("libnetwork.so", RTLD_NOW | RTLD_GLOBAL);
        if (!handle)
            log_error("dlopen libnetwork.so (stub): %s", dlerror());
    }
    return handle;
}

static void *app_main_network_sym(const char *name)
{
    void *h = app_main_network_so();
    void *p;

    if (!h)
        return NULL;
    p = dlsym(h, name);
    if (!p)
        log_error("dlsym %s: %s", name, dlerror());
    return p;
}

int wifi_event_init(void)
{
    wifi_event_init_fn fn = (wifi_event_init_fn)app_main_network_sym("wifi_event_init");
    return fn ? fn() : -1;
}

int wifi_event_register_handler(int type, wifi_event_handler_t handler)
{
    wifi_event_reg_fn fn = (wifi_event_reg_fn)app_main_network_sym("wifi_event_register_handler");
    return fn ? fn(type, handler) : -1;
}

int wifi_event_unregister_handler(int type, wifi_event_handler_t handler)
{
    wifi_event_reg_fn fn = (wifi_event_reg_fn)app_main_network_sym("wifi_event_unregister_handler");
    return fn ? fn(type, handler) : -1;
}

typedef int (*network_init_fn)(void);

/*
 * app_main.c calls network_init() directly (headless start). ipc_main does not
 * link -lnetwork, so trampoline through libnetwork.so like the wifi_event_*
 * wrappers above.
 */
int network_init(void)
{
    network_init_fn fn = (network_init_fn)app_main_network_sym("network_init");
    return fn ? fn() : -1;
}

