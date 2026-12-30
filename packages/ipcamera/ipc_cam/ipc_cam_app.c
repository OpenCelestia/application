// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Common headless ipcamera app (packages/ipcamera/ipc_cam).
 * Exports module_init / module_start; module_start blocks to keep ipc_main alive.
 *
 * Link model matches wearable/dashcam (rtsp only). Nebula is optional and loaded
 * with dlopen at module_start; headless stubs + RTLD_GLOBAL cover symbols that
 * libnebula_protocol needs but this product does not build (no player/display).
 *
 * Nebula start order mirrors Nova tablet_call: ensure FW network/WiFi, wait for
 * a usable IPv4, then open Nebula (do not change nebula_protocol itself).
 */
#define LOG_TAG "IPCAMERA_IPC_CAM"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include "system_macros.h"
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "app_main.h"
#include "ipc_cam_record.h"
#include "ipc_cam_rtsp.h"
#include "ipc_cam_storage.h"
#include "ipc_cam_ai.h"
#include "log.h"
#include "multimedia.h"
#include "system_time.h"

#ifdef CONFIG_APP_NEBULA
#include "nebula_protocol.h"
#include "network.h"
#endif

/* Same as MULTIMEDIA_CFG_VIDEO_FILE; settings.json config_path should match. */
#define IPC_CAM_VIDEO_CFG_PATH  "/etc/config/fw_video_config.json"
#define IPC_CAM_NEBULA_SO_PATH  "/usr/lib/libnebula_protocol.so"
#define IPC_CAM_ZXING_SO_PATH   "/usr/lib/libzxing.so"

#ifndef IPC_CAM_NEBULA_STATIC
#define IPC_CAM_NEBULA_STATIC 0
#endif

#define MODULE_EXPORT __attribute__((visibility("default"))) __attribute__((used))

static char s_config_path[256];
static volatile int s_running;

#ifdef CONFIG_APP_NEBULA
static nebula_protocol_t *s_nebula;
#if !IPC_CAM_NEBULA_STATIC
static void *s_nebula_dl;
static void *s_zxing_dl;
#endif
#endif

static multimedia_t *ipc_cam_get_multimedia(void)
{
    multimedia_t *mm = (multimedia_t *)app_main_get_multimedia();

    if (mm == NULL) {
        (void)app_main_open_framework_handles();
        mm = (multimedia_t *)app_main_get_multimedia();
    }
    return mm;
}

#ifdef CONFIG_APP_NEBULA
static int ipc_cam_ipv4_usable(const char *ip)
{
    return ip && ip[0] != '\0' && strcmp(ip, "0.0.0.0") != 0;
}

/* Kernel ifaddrs: shell udhcpc may own wlan0 without FW station CONNECTED. */
static int ipc_cam_iface_ipv4(const char *iface, char *ip, size_t ip_len)
{
    struct ifaddrs *ifaddr = NULL;
    struct ifaddrs *ifa = NULL;
    int ok = -1;

    if (!iface || !ip || ip_len == 0)
        return -1;
    ip[0] = '\0';
    if (getifaddrs(&ifaddr) != 0)
        return -1;

    for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        struct sockaddr_in *sin;

        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        if (strcmp(ifa->ifa_name, iface) != 0)
            continue;
        sin = (struct sockaddr_in *)ifa->ifa_addr;
        if (sin->sin_addr.s_addr == 0 || sin->sin_addr.s_addr == htonl(INADDR_LOOPBACK))
            continue;
        if (inet_ntop(AF_INET, &sin->sin_addr, ip, (socklen_t)ip_len) != NULL &&
            ipc_cam_ipv4_usable(ip)) {
            ok = 0;
        }
        break;
    }

    freeifaddrs(ifaddr);
    return ok;
}

/** Same idea as tablet_call ipc_get_local_ipv4 / ipc_call_network_ready. */
static int ipc_cam_get_local_ipv4(char *ip, size_t ip_len)
{
    network_t *net = (network_t *)app_main_get_network();
    static const char *ifaces[] = {
        "wlan0", "eth0", "eth1", "net0", "enp0s0",
    };
    unsigned i;

    if (!ip || ip_len == 0)
        return -1;
    ip[0] = '\0';

    if (net) {
        if (net->wifi && net->wifi->get_ip &&
            net->wifi->get_ip(ip) == NETWORK_OK && ipc_cam_ipv4_usable(ip))
            return 0;

        if (net->wifi && net->wifi->station) {
            network_wifi_station_state_e state;

            if (net->wifi->station->get_state(&state) == NETWORK_OK &&
                state == NETWORK_WIFI_STATION_STATE_CONNECTED) {
                if (net->wifi->station->get_ip_address(ip, ip_len) == NETWORK_OK &&
                    ipc_cam_ipv4_usable(ip))
                    return 0;
            }
        }

        if (net->ethernet) {
            if (net->ethernet->get_ip && net->ethernet->get_ip(ip) == NETWORK_OK &&
                ipc_cam_ipv4_usable(ip))
                return 0;
            if (net->ethernet->get_ip_by_name) {
                for (i = 0; i < sizeof(ifaces) / sizeof(ifaces[0]); i++) {
                    memset(ip, 0, ip_len);
                    if (net->ethernet->get_ip_by_name(ifaces[i], ip, ip_len) == NETWORK_OK &&
                        ipc_cam_ipv4_usable(ip))
                        return 0;
                }
            }
        }
    }

    for (i = 0; i < sizeof(ifaces) / sizeof(ifaces[0]); i++) {
        if (ipc_cam_iface_ipv4(ifaces[i], ip, ip_len) == 0)
            return 0;
    }
    return -1;
}

static void ipc_cam_enable_iface_multicast(const char *iface)
{
    int fd;
    struct ifreq ifr;

    if (!iface || !iface[0])
        return;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return;

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, iface, sizeof(ifr.ifr_name) - 1);
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags |= (IFF_MULTICAST | IFF_ALLMULTI);
        if (ioctl(fd, SIOCSIFFLAGS, &ifr) != 0)
            log_warn("ipc_cam: set %s MULTICAST/ALLMULTI failed errno=%d", iface, errno);
        else
            log_info("ipc_cam: %s multicast/allmulti enabled", iface);
    }
    close(fd);
}

/**
 * Nova tablet brings WiFi up via FW station (settings + connect) before Nebula.
 * Headless: app.sh may already have udhcpc IP — only associate via FW when empty.
 */
static void ipc_cam_ensure_wifi_for_nebula(void)
{
    network_t *net;
    char ip[64] = {0};

    (void)app_main_open_network_handle();
    net = (network_t *)app_main_get_network();
    if (!net || !net->wifi) {
        log_warn("ipc_cam: network/wifi unavailable before nebula");
        return;
    }

    if (net->wifi->init)
        (void)net->wifi->init();
    if (net->wifi->enable)
        (void)net->wifi->enable();

    if (net->wifi->station && net->wifi->station->init)
        (void)net->wifi->station->init();

    if (ipc_cam_get_local_ipv4(ip, sizeof(ip)) == 0) {
        log_info("ipc_cam: ipv4 ready before nebula: %s", ip);
        return;
    }

    if (net->wifi->station && net->wifi->station->connect_from_config) {
        int ret = net->wifi->station->connect_from_config();

        log_info("ipc_cam: connect_from_config ret=%d (no IP yet)", ret);
    }
}

static int ipc_cam_wait_network_ready(int timeout_sec)
{
    int waited = 0;
    char ip[64] = {0};

    while (waited <= timeout_sec) {
        if (ipc_cam_get_local_ipv4(ip, sizeof(ip)) == 0) {
            log_info("ipc_cam: network ready ip=%s (waited=%ds)", ip, waited);
            /* Short settle for IGMP; avoid the old 1s stall when IP is already up. */
            if (waited == 0)
                system_sleep_ms(200);
            return 1;
        }
        if (waited == 0 || (waited % 5) == 0)
            log_info("ipc_cam: waiting for ipv4 before nebula (%ds/%ds)...",
                     waited, timeout_sec);
        system_sleep_ms(1000);
        waited++;
    }
    log_warn("ipc_cam: no usable ipv4 after %ds; nebula discovery may fail", timeout_sec);
    return 0;
}

static int ipc_cam_nebula_open(nebula_protocol_t **nebula)
{
#if IPC_CAM_NEBULA_STATIC
    return nebula_protocol_open(nebula);
#else
    typedef int (*nebula_open_fn)(nebula_protocol_t **);
    nebula_open_fn open_fn;

    s_zxing_dl = dlopen(IPC_CAM_ZXING_SO_PATH, RTLD_NOW | RTLD_GLOBAL);
    if (s_zxing_dl == NULL)
        log_warn("dlopen %s failed: %s (QR pairing unavailable)", IPC_CAM_ZXING_SO_PATH,
                 dlerror() ? dlerror() : "(null)");

    s_nebula_dl = dlopen(IPC_CAM_NEBULA_SO_PATH, RTLD_NOW | RTLD_GLOBAL);
    if (s_nebula_dl == NULL) {
        log_warn("dlopen %s failed: %s", IPC_CAM_NEBULA_SO_PATH,
                 dlerror() ? dlerror() : "(null)");
        return -1;
    }

    open_fn = (nebula_open_fn)dlsym(s_nebula_dl, "nebula_protocol_open");
    if (open_fn == NULL) {
        log_warn("dlsym nebula_protocol_open failed");
        dlclose(s_nebula_dl);
        s_nebula_dl = NULL;
        return -1;
    }
    return open_fn(nebula);
#endif
}

/* Entry points outside the nebula ops table; NULL when the library lacks one. */
#if IPC_CAM_NEBULA_STATIC
#define NEBULA_SYM(fn)  (&fn)
#else
#define NEBULA_SYM(fn)  ((__typeof__(&fn))dlsym(s_nebula_dl, #fn))
#endif

/* Nebula features of this app. The card album also needs
 * CONFIG_APP_NEBULA_CARD_ALBUM=y in the product config. */
#define IPC_CAM_NEBULA_CAPS  NEBULA_CAP_ALL

void nebula_talk_video_decode_set_enabled(int enable);

static void ipc_cam_nebula_set_media_ready(int ready)
{
    __typeof__(&nebula_protocol_set_media_ready) set_ready =
        NEBULA_SYM(nebula_protocol_set_media_ready);

    if (set_ready)
        (void)set_ready(ready);
}

/* Runs after open and before the network starts. */
static void ipc_cam_nebula_setup(void)
{
    __typeof__(&nebula_protocol_set_capability) set_caps =
        NEBULA_SYM(nebula_protocol_set_capability);
    __typeof__(&nebula_protocol_set_ai_param_cb) set_ai_cb =
        NEBULA_SYM(nebula_protocol_set_ai_param_cb);
    __typeof__(&nebula_protocol_set_sd_format_cb) set_format_cb =
        NEBULA_SYM(nebula_protocol_set_sd_format_cb);
    __typeof__(&nebula_talk_video_decode_set_enabled) set_talk_video =
        NEBULA_SYM(nebula_talk_video_decode_set_enabled);

    if (set_caps)
        (void)set_caps(IPC_CAM_NEBULA_CAPS);
    if (set_ai_cb)
        (void)set_ai_cb(ipc_cam_ai_params_changed);
    if (set_format_cb)
        (void)set_format_cb(ipc_cam_ai_sd_format);
    /* No LCD player here: drop downlink video, keep audio talk. */
    if (set_talk_video)
        set_talk_video(0);
    /* Hold ReqMedia uplinks until stream_hold finishes; listening early is fine. */
    ipc_cam_nebula_set_media_ready(0);
}

static void ipc_cam_start_nebula(void)
{
    nebula_protocol_t *nebula = NULL;

    if (s_nebula != NULL) {
        return;
    }

    ipc_cam_ensure_wifi_for_nebula();
    (void)ipc_cam_wait_network_ready(30);
    ipc_cam_enable_iface_multicast("wlan0");

    if (ipc_cam_nebula_open(&nebula) != NEBULA_PROTOCOL_OK || nebula == NULL) {
        log_warn("nebula_protocol_open failed");
#if !IPC_CAM_NEBULA_STATIC
        if (s_nebula_dl) {
            dlclose(s_nebula_dl);
            s_nebula_dl = NULL;
        }
#endif
        return;
    }
    ipc_cam_nebula_setup();
    if (nebula->http) {
        if (nebula->http->init)
            nebula->http->init();
        if (nebula->http->start)
            nebula->http->start();
    }
    if (nebula->network) {
        if (nebula->network->init)
            nebula->network->init();
        if (nebula->network->start)
            nebula->network->start();
    }
    s_nebula = nebula;
    app_main_register_nebula(nebula);
    log_info("nebula started (http+network, media gated)");
}
#endif

/* AI+AENC open can be slow; overlap with camera stream_hold on a fat stack. */
static int s_audio_warm_ret = -1;

static void *ipc_cam_audio_warm_worker(void *arg)
{
    multimedia_t *mm = (multimedia_t *)arg;
    long long t0 = system_get_sys_run_time64();

    s_audio_warm_ret = -1;
    if (mm && mm->audio && mm->audio->stream_enable)
        s_audio_warm_ret = mm->audio->stream_enable(0, 1);
    else
        s_audio_warm_ret = 0;

    log_info("audio input warm done ret=%d elapsed=%lldms",
             s_audio_warm_ret,
             (long long)(system_get_sys_run_time64() - t0));
    return NULL;
}

/* VI/ISP/VENC warm is the boot critical path (~25s to first frame); run it
 * parallel with nebula listen so first preview lands ~30s after boot instead
 * of ~55s. ReqMedia stays deferred (media gate) until hold completes. */
static int s_cam_hold_ret = -1;

static void *ipc_cam_cam_hold_worker(void *arg)
{
    multimedia_t *mm = (multimedia_t *)arg;
    long long t0 = system_get_sys_run_time64();
    int main_idx = 0;

    s_cam_hold_ret = -1;
    if (mm && mm->camera && mm->camera->stream_hold) {
        if (mm->camera->stream_index_by_role)
            (void)mm->camera->stream_index_by_role("main", &main_idx);
        if (main_idx < 0)
            main_idx = 0;
        s_cam_hold_ret = mm->camera->stream_hold(main_idx);
    } else {
        s_cam_hold_ret = 0;
    }
    log_info("camera hold warm done ret=%d elapsed=%lldms",
             s_cam_hold_ret,
             (long long)(system_get_sys_run_time64() - t0));
    return NULL;
}

static int ipc_cam_start_pipeline(void)
{
    multimedia_t *mm = ipc_cam_get_multimedia();
    const char *video_cfg = s_config_path[0] ? s_config_path : IPC_CAM_VIDEO_CFG_PATH;
    pthread_t audio_th;
    pthread_attr_t audio_attr;
    int audio_th_ok = 0;
    int cam_th_ok = 0;
    pthread_t cam_th;

    if (mm == NULL || mm->camera == NULL) {
        log_error("multimedia/camera unavailable");
        return -1;
    }

    (void)ipc_cam_storage_init();

    /* Detection starts later in ipc_cam_ai_init when the phone left it on. */
    {
        const char *ai_cfg = "";

        if (access("/etc/config/fw_ai_config.ini", R_OK) == 0)
            ai_cfg = "/etc/config/fw_ai_config.ini";
        if (mm->camera->load_config == NULL ||
            mm->camera->load_config(video_cfg, ai_cfg) != 0) {
            log_warn("load_config(%s) failed; keep existing", video_cfg);
        } else {
            log_info("camera config loaded video=%s (AI off)", video_cfg);
        }
    }
    if (mm->camera->set_ai_enabled)
        mm->camera->set_ai_enabled(0);

    ipc_cam_audio_ensure_g711a();

    /* Overlap AI/AENC warm with VENC hold — sequential path was ~25s audio alone. */
    if (mm->audio && mm->audio->stream_enable) {
        pthread_attr_init(&audio_attr);
        (void)pthread_attr_setstacksize(&audio_attr, 96 * 1024);
        if (pthread_create(&audio_th, &audio_attr, ipc_cam_audio_warm_worker, mm) == 0) {
            audio_th_ok = 1;
        } else {
            log_warn("audio warm thread create failed; warm inline");
            (void)ipc_cam_audio_warm_worker(mm);
        }
        pthread_attr_destroy(&audio_attr);
    }

    /* VI/ISP/VENC hold on its own thread (128KB: VI/ISP ioctls run deep; do
     * not use the thread_create default here). Started BEFORE nebula so the
     * ~25s warm overlaps wifi/nebula listen instead of following it. */
    {
        pthread_attr_t cam_attr;
        if (pthread_attr_init(&cam_attr) == 0 &&
            pthread_attr_setstacksize(&cam_attr, SYSTEM_STACK_SIZE(64 * 1024, 256 * 1024)) == 0 &&
            pthread_create(&cam_th, &cam_attr, ipc_cam_cam_hold_worker, mm) == 0) {
            cam_th_ok = 1;
        } else {
            log_warn("camera hold thread create failed; warm inline");
            (void)ipc_cam_cam_hold_worker(mm);
        }
        pthread_attr_destroy(&cam_attr);
    }

#ifdef CONFIG_APP_NEBULA
    /*
     * Listen/FIND as soon as IPv4 is up. Previously nebula started only after
     * camera+audio warm (~80s) so PC discover sat until ~1m50s+. ReqMedia while
     * VENC still warming retries via net_th stream_reg; do not block listen.
     */
    ipc_cam_ai_init();
    ipc_cam_start_nebula();
#endif

    if (cam_th_ok)
        (void)pthread_join(cam_th, NULL);
    if (s_cam_hold_ret != 0)
        log_warn("camera stream_hold warm failed; first play may be slow");

#ifdef CONFIG_APP_NEBULA
    /* Allow deferred ReqMedia uplinks now that VENC/broadcast exist. */
    if (s_nebula != NULL)
        ipc_cam_nebula_set_media_ready(1);
#endif

    /* Record only when TF/SD is mounted and writable; RTSP + nebula always run. */
    if (ipc_cam_storage_is_ready()) {
        if (ipc_cam_record_start() != 0)
            log_warn("record start failed; continue without local recording");
    } else {
        log_info("no SD/TF card; skip local recording");
    }

    if (audio_th_ok) {
        (void)pthread_join(audio_th, NULL);
        if (s_audio_warm_ret != 0)
            log_warn("audio stream_enable(0) warm failed; first play may open HAL late");
    }

    if (ipc_cam_rtsp_start() != 0) {
        log_error("rtsp start failed");
        return -1;
    }

    return 0;
}

MODULE_EXPORT int module_init(const char *config_path)
{
    s_config_path[0] = '\0';
    if (config_path && config_path[0]) {
        strncpy(s_config_path, config_path, sizeof(s_config_path) - 1);
        s_config_path[sizeof(s_config_path) - 1] = '\0';
    }
    log_info("module_init config=%s", s_config_path[0] ? s_config_path : "(default)");
    return 0;
}

MODULE_EXPORT int module_start(void)
{
    log_info("module_start: capture+RTSP(+nebula); record if SD present");
#if defined(IPC_CAM_TIMEZONE)
    /* OSD and file names use localtime_r; phone and NTP set UTC. */
    if (setenv("TZ", IPC_CAM_TIMEZONE, 1) != 0)
        log_warn("set TZ=%s failed", IPC_CAM_TIMEZONE);
    else
        tzset();
#endif
    if (ipc_cam_start_pipeline() != 0) {
        log_error("pipeline start failed");
        return -1;
    }

    s_running = 1;
    log_info("pipeline running; blocking to keep ipc_main alive");
    while (s_running)
        system_sleep_ms(1000);
    return 0;
}

static int (*const s_keep_module_init)(const char *) = module_init;
static int (*const s_keep_module_start)(void) = module_start;
static void *const s_keep_ptrs[] __attribute__((used)) = {
    (void *)&s_keep_module_init,
    (void *)&s_keep_module_start,
};
