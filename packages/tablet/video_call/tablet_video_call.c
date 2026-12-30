/*
 * Tablet device-to-device video call UI.
 * Outgoing calls use network->dev_connect; incoming calls arrive as net2ui Ve=1.
 * Hang-up posts TALK_OUT(0) before media teardown so the peer sees Ve=0.
 */
#define LOG_TAG "VCALL"

#include "tablet_video_call.h"
#include "config.h"
#include "tablet_common.h"
#include "tablet_font.h"
#include "app_main.h"
#include "log.h"
#include "multimedia.h"
#include "nebula_protocol.h"
#include "notification.h"
#include "bitmap.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

#ifdef CONFIG_APP_TABLET_VIDEO_CALL

/* ---- theme (matches the ipc_camera screencam dark look) ---- */
#define VC_COLOR_BG          0x0B0E14
#define VC_COLOR_PANEL       0x161B26
#define VC_COLOR_TEXT        0xF4F7FB
#define VC_COLOR_TEXT_DIM    0xC5D0DC
#define VC_COLOR_PRIMARY     0x18A058
#define VC_COLOR_DANGER      0xD64545
#define VC_COLOR_BTN_IDLE    0x2E2E2E

/* ---- layout (800x480 reference, GUI_SCALE for 1024x600) ---- */
#define VC_BTN_W             GUI_SCALE(210)
#define VC_BTN_H             GUI_SCALE_VER(64)
#define VC_RING_BTN_SIZE     GUI_SCALE_VER(96)
#define VC_BAR_H             GUI_SCALE_VER(96)
#define VC_TABLE_H           GUI_SCALE_VER(340)

/* ---- timing ---- */
#define VC_CONNECT_TIMEOUT_MS   30000  /* dev_connect handshake + ring budget */
#define VC_RING_TIMEOUT_MS      30000  /* auto-reject / no-answer budget */
#define VC_HANGUP_SIGNAL_MS     200    /* let TALK_OUT(0) reach framework before link teardown */
#define VC_UI_TICK_MS           200
#define VC_DISCOVER_MS          2000
#define VC_RENDER_MS            66     /* ~15 fps remote video refresh */
#define VC_DISCOVERY_MAX        16

#define VC_RING_FILE            "/mnt/install/tips/Ring.wav"
#define VC_TALK_ROLE            "preview_bg"   /* stream pushed to the peer */
/* Size asked from the peer: 16:9 like Luna's uplink; its encoder needs a 32-aligned width. */
#define VC_TALK_W               768
#define VC_TALK_H               432

typedef enum {
    VCALL_MODE_IDLE = 0,   /* main page */
    VCALL_MODE_CONFIG,     /* device table */
    VCALL_MODE_CALLING,    /* outgoing: link up (or connecting), waiting accept */
    VCALL_MODE_RINGING,    /* incoming call overlay visible */
    VCALL_MODE_IN_CALL     /* both sides accepted */
} vcall_mode_t;

typedef struct {
    lv_obj_t *main;
    lv_obj_t *window;
    /* pages */
    lv_obj_t *page_main;
    lv_obj_t *page_config;
    lv_obj_t *page_call;
    /* main page */
    lv_obj_t *main_hint;
    lv_obj_t *btn_devices;
    /* config page */
    lv_obj_t *table;
    lv_obj_t *cfg_status;
    /* call page */
    lv_obj_t *call_status;      /* ringing / calling / duration text */
    lv_obj_t *call_img;         /* remote video (full area) */
    lv_obj_t *btn_cancel;       /* visible while CALLING */
    lv_obj_t *btn_hangup;       /* visible while IN_CALL */
    lv_obj_t *btn_mic;
    lv_obj_t *call_bar;         /* bottom bar (hangup + mic), IN_CALL only */
    /* incoming overlay (sits above any page) */
    lv_obj_t *ring_box;
    lv_obj_t *ring_label;
    lv_obj_t *btn_accept;
    lv_obj_t *btn_reject;

    /* timers */
    lv_timer_t *ui_tick;
    lv_timer_t *render_tick;

    /* discovery snapshot behind the table (row i -> dev[i-1]) */
    nebula_dev_info_t devs[VC_DISCOVERY_MAX];
    int dev_count;

    /* state */
    vcall_mode_t mode;
    vcall_mode_t mode_before_ring;
    char peer_id[64];
    char peer_name[32];
    unsigned ring_t0_ms;
    unsigned wait_t0_ms;      /* outgoing: when link came up (accept wait) */
    unsigned conn_t0_ms;      /* outgoing: when connect started */
    unsigned conn_t0_wall;    /* duration base (first remote frame) */
    int call_connected;
    volatile int conn_done;   /* dev_connect callback fired */
    volatile int conn_ret;    /* async dev_connect result (from callback) */
    int mic_muted;

    /* remote video render (ipc_camera pattern) */
    lv_image_dsc_t call_dsc;
    void *call_buf;
    unsigned long call_buf_paddr;
    void *call_src_buf[2];
    unsigned long call_src_paddr[2];
    uint32_t call_src_size;
    uint32_t call_src_w;
    uint32_t call_src_h;
    int call_src_ready_idx;
    int call_src_write_idx;
    volatile int frame_pending;
} vcall_ctx_t;

static vcall_ctx_t s_ctx;
static nebula_protocol_t *s_nebula;
static int s_vcall_teardown;
/* 1 while the decode callback uses the staging buffers; vcall_render_stop() waits for 0. */
static volatile int s_stage_inflight;

/* ============================ forward decls ============================ */
static void vcall_switch_mode(vcall_mode_t mode);
static void vcall_show_page(lv_obj_t *page);
static void vcall_ring_show(int on);
static void vcall_event_row(lv_event_t *e);
static void vcall_call_cleanup(int back_to_config);
static void vcall_media_start(void);
static void vcall_media_stop(void);

/* ============================ nebula service ============================ */

static int vcall_ensure_nebula(void)
{
    if (s_nebula)
        return 0;

    /* Same on-demand start order as ipc_camera (http first, then network).
     * Default capability mask (ALL) is kept: discovery + media talk needed. */
    nebula_protocol_t *nebula = NULL;
    if (nebula_protocol_open(&nebula) != NEBULA_PROTOCOL_OK || nebula == NULL) {
        log_warn("vcall: nebula protocol open failed");
        return -1;
    }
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
    (void)nebula_protocol_set_recv_video_pref(VC_TALK_W, VC_TALK_H);
    (void)nebula_protocol_set_dev_talk_stream_role(VC_TALK_ROLE);
    (void)nebula_talk_set_ring(VC_RING_FILE);
    log_info("vcall: nebula started");
    return 0;
}

static notification_t *vcall_notification(void)
{
    return (notification_t *)app_main_get_notification();
}

/** TALK_OUT(1)=accept intent, TALK_OUT(0)=hang up. With a dev-link UP the
 * framework directs CALL_TO_SERVER_E / CMD_ReqMediaTalk at the peer device. */
static void vcall_post_talk_out(int enable)
{
    notification_t *notification = vcall_notification();
    int value = enable ? 1 : 0;
    if (!notification || !notification->message)
        return;
    (void)notification->message->post(MESSAGE_MANAGER_TYPE_TALK_OUT,
                                      (char *)&value, (int)sizeof(value));
    log_debug("vcall: post talk_out value=%d", value);
}

static volatile unsigned s_disconnect_gen;

static void vcall_disconnect_now(void)
{
    nebula_protocol_t *nebula = NULL;

    /* Not s_nebula: it is already cleared when the app exits during a call. */
    if (nebula_protocol_open(&nebula) == NEBULA_PROTOCOL_OK &&
        nebula->network && nebula->network->dev_disconnect)
        (void)nebula->network->dev_disconnect();
}

/* TALK_OUT(0) is handled asynchronously and needs the link to reach the peer, so the link
 * is closed a little later. A newer call bumps the generation and cancels it. */
static void *vcall_disconnect_worker(void *arg)
{
    unsigned gen = (unsigned)(uintptr_t)arg;

    usleep(VC_HANGUP_SIGNAL_MS * 1000);
    if (gen == s_disconnect_gen)
        vcall_disconnect_now();
    return NULL;
}

static void vcall_disconnect_deferred(void)
{
    unsigned gen = ++s_disconnect_gen;
    pthread_t tid;
    pthread_attr_t attr;

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, vcall_disconnect_worker,
                       (void *)(uintptr_t)gen) != 0) {
        if (gen == s_disconnect_gen)
            vcall_disconnect_now();
    }
    pthread_attr_destroy(&attr);
}

/** Drain framework "net2ui" queue: 1 = incoming call / peer accepted,
 * 0 = peer hang up / rejected / cancelled. */
static void vcall_read_net2ui(void)
{
    notification_t *notification = vcall_notification();
    int ve = 0;
    int size = (int)sizeof(ve);
    long long msg_time;
    int handle;

    if (!notification || !notification->queue)
        return;
    handle = notification->queue->create("net2ui");
    if (handle <= 0)
        return;
    while (notification->queue->read(handle, (char *)&ve, &size, &msg_time) == 0) {
        log_info("vcall: net2ui Ve=%d (mode=%d)", ve, (int)s_ctx.mode);
        if (ve) {
            if (s_ctx.mode == VCALL_MODE_CALLING) {
                /* Peer accepted: caller media was started by the framework's
                 * CMD_ReqMediaTalk handler; just switch the UI. */
                vcall_switch_mode(VCALL_MODE_IN_CALL);
            } else if (s_ctx.mode == VCALL_MODE_IDLE ||
                       s_ctx.mode == VCALL_MODE_CONFIG) {
                s_ctx.mode_before_ring = s_ctx.mode;
                snprintf(s_ctx.peer_name, sizeof(s_ctx.peer_name), "%s", lan("Device"));
                s_ctx.ring_t0_ms = lv_tick_get();
                vcall_switch_mode(VCALL_MODE_RINGING);
            }
            /* IN_CALL / RINGING: duplicate event, ignore. */
        } else {
            if (s_ctx.mode == VCALL_MODE_RINGING) {
                /* Caller cancelled before answer. */
                vcall_ring_show(0);
                vcall_switch_mode(s_ctx.mode_before_ring);
            } else if (s_ctx.mode == VCALL_MODE_CALLING) {
                lv_label_set_text(s_ctx.call_status, lan("Rejected"));
                vcall_call_cleanup(1);
            } else if (s_ctx.mode == VCALL_MODE_IN_CALL) {
                lv_label_set_text(s_ctx.call_status, lan("Peer hung up"));
                vcall_call_cleanup(1);
            }
        }
    }
}

/* ============================ remote video render ============================ */

static int vcall_prepare_src_buffers(uint32_t need)
{
    if (s_ctx.call_src_size >= need && s_ctx.call_src_buf[0] &&
        s_ctx.call_src_buf[1] && s_ctx.call_src_paddr[0] != 0 &&
        s_ctx.call_src_paddr[1] != 0)
        return 0;

    /* The UI timer must stop reading the old buffers before they are freed. */
    s_ctx.call_src_ready_idx = -1;
    s_ctx.frame_pending = 0;
    for (int i = 0; i < 2; i++) {
        if (s_ctx.call_src_buf[i]) {
            bitmap_buffer_free(s_ctx.call_src_buf[i]);
            s_ctx.call_src_buf[i] = NULL;
            s_ctx.call_src_paddr[i] = 0;
        }
        s_ctx.call_src_buf[i] = bitmap_buffer_alloc(need);
        if (!s_ctx.call_src_buf[i] ||
            bitmap_buffer_paddr(s_ctx.call_src_buf[i], &s_ctx.call_src_paddr[i]) != 0) {
            static int s_prep_fail_logged = 0;
            if (!s_prep_fail_logged) {
                s_prep_fail_logged = 1;
                log_error("[VCALL-VIDEO] src buffer alloc failed need=%u", need);
            }
            if (s_ctx.call_src_buf[i]) {
                bitmap_buffer_free(s_ctx.call_src_buf[i]);
                s_ctx.call_src_buf[i] = NULL;
            }
            return -1;
        }
    }
    s_ctx.call_src_size = need;
    s_ctx.call_src_ready_idx = -1;
    s_ctx.call_src_write_idx = 0;
    return 0;
}

/** Decode-thread callback: stage the YV12 planes into a double buffer.
 * No LVGL calls here; the UI timer does scale + draw. */
static void vcall_video_show_cb(int play_handle, media_frame_pixel_t *frame, void *user)
{
    (void)play_handle;
    (void)user;
    uint32_t src_w, src_h, y_size, uv_w, uv_h, need;
    uint8_t *base;
    int ls0, ls1, ls2, idx;

    if (s_vcall_teardown || !frame || frame->width <= 0 || frame->height <= 0 ||
        frame->data_count < 3)
        return;
    if (!frame->data[0] || !frame->data[1] || !frame->data[2])
        return;
    src_w = (uint32_t)frame->width;
    src_h = (uint32_t)frame->height;
    if (src_w == 0u || src_h == 0u || (src_w & 1u) != 0u || (src_h & 1u) != 0u)
        return;
    /* Check teardown again: the buffers may be freed once the flag was seen as 0. */
    s_stage_inflight = 1;
    if (s_vcall_teardown) {
        s_stage_inflight = 0;
        return;
    }
    /* One-shot probe: confirm frames actually reach the UI callback. */
    {
        static int s_show_cb_logged = 0;
        if (!s_show_cb_logged) {
            s_show_cb_logged = 1;
            log_info("[VCALL-VIDEO] show_cb first frame %ux%u linesize=%d,%d,%d",
                     src_w, src_h, frame->linesize[0], frame->linesize[1], frame->linesize[2]);
        }
    }
    y_size = src_w * src_h;
    uv_w = src_w / 2u;
    uv_h = src_h / 2u;
    need = y_size + uv_w * uv_h * 2u;
    if (vcall_prepare_src_buffers(need) != 0) {
        s_stage_inflight = 0;
        return;
    }

    idx = s_ctx.call_src_write_idx;
    base = (uint8_t *)s_ctx.call_src_buf[idx];
    ls0 = (frame->linesize[0] > 0) ? frame->linesize[0] : (int)src_w;
    ls1 = (frame->linesize[1] > 0) ? frame->linesize[1] : (int)uv_w;
    ls2 = (frame->linesize[2] > 0) ? frame->linesize[2] : (int)uv_w;
    {
        uint8_t *dst_y = base;
        uint8_t *dst_u = dst_y + y_size;
        uint8_t *dst_v = dst_u + uv_w * uv_h;
        uint8_t *src_y = frame->data[0];
        uint8_t *src_u = frame->data[1];
        uint8_t *src_v = frame->data[2];

        if (ls0 == (int)src_w)
            memcpy(dst_y, src_y, y_size);
        else
            for (uint32_t y = 0; y < src_h; y++)
                memcpy(dst_y + y * src_w, src_y + (uint32_t)ls0 * y, src_w);
        if (ls1 == (int)uv_w)
            memcpy(dst_u, src_u, uv_w * uv_h);
        else
            for (uint32_t y = 0; y < uv_h; y++)
                memcpy(dst_u + y * uv_w, src_u + (uint32_t)ls1 * y, uv_w);
        if (ls2 == (int)uv_w)
            memcpy(dst_v, src_v, uv_w * uv_h);
        else
            for (uint32_t y = 0; y < uv_h; y++)
                memcpy(dst_v + y * uv_w, src_v + (uint32_t)ls2 * y, uv_w);
    }
    s_ctx.call_src_w = src_w;
    s_ctx.call_src_h = src_h;
    s_ctx.call_src_ready_idx = idx;
    s_ctx.call_src_write_idx ^= 1;
    s_ctx.frame_pending = 1;
    s_stage_inflight = 0;
}

/** Scale the staged frame to screen-res RGB24 and hand it to lv_image. */
static void vcall_render_tick(void)
{
    int ready_idx;
    uint32_t src_w, src_h, y_size, uv_size;
    bitmap_info_t src;
    bitmap_info_t dst;

    if (s_vcall_teardown || s_ctx.mode != VCALL_MODE_IN_CALL || !s_ctx.frame_pending)
        return;
    ready_idx = s_ctx.call_src_ready_idx;
    src_w = s_ctx.call_src_w;
    src_h = s_ctx.call_src_h;
    if (ready_idx < 0 || ready_idx > 1 || !s_ctx.call_src_buf[ready_idx] ||
        s_ctx.call_src_paddr[ready_idx] == 0 || src_w == 0u || src_h == 0u)
        return;

    memset(&src, 0, sizeof(src));
    memset(&dst, 0, sizeof(dst));
    y_size = src_w * src_h;
    uv_size = (src_w / 2u) * (src_h / 2u);
    src.u32Width = src_w;
    src.u32Height = src_h;
    src.rect.x = 0;
    src.rect.y = 0;
    src.rect.width = src.u32Width;
    src.rect.height = src.u32Height;
    src.vaddr = (uint8_t *)s_ctx.call_src_buf[ready_idx];
    src.paddr = s_ctx.call_src_paddr[ready_idx];
    src.format = SYSTEM_PIXEL_FORMAT_FULLPLANE_YV12;
    src.u8GlobalOpacity = 0xFF;
    src.addrs_cnt = 3;
    src.vaddrs[0] = src.vaddr;
    src.vaddrs[1] = src.vaddr + y_size;
    src.vaddrs[2] = src.vaddrs[1] + uv_size;
    src.paddrs[0] = src.paddr;
    src.paddrs[1] = src.paddr + y_size;
    src.paddrs[2] = src.paddrs[1] + uv_size;

    dst.u32Width = (uint32_t)LV_HOR_RES;
    dst.u32Height = (uint32_t)LV_VER_RES;
    dst.rect.x = 0;
    dst.rect.y = 0;
    dst.rect.width = dst.u32Width;
    dst.rect.height = dst.u32Height;
    dst.vaddr = (uint8_t *)s_ctx.call_buf;
    dst.paddr = s_ctx.call_buf_paddr;
    dst.format = SYSTEM_PIXEL_FORMAT_RGB24;
    dst.u8GlobalOpacity = 0xFF;

    if (bitmap_scale(&src, &dst) != 0) {
        /* Rate-limited probe: GPU scale failure is otherwise silent. */
        static uint32_t s_last_scale_fail_tick = 0;
        uint32_t now = (uint32_t)lv_tick_get();
        if (now - s_last_scale_fail_tick >= 2000u) {
            s_last_scale_fail_tick = now;
            log_error("[VCALL-VIDEO] bitmap_scale failed src=%ux%u YV12->RGB24",
                      src_w, src_h);
        }
        return;
    }
    {
        static int s_scale_ok_logged = 0;
        if (!s_scale_ok_logged) {
            s_scale_ok_logged = 1;
            log_info("[VCALL-VIDEO] bitmap_scale ok %ux%u -> screen", src_w, src_h);
        }
    }

    s_ctx.frame_pending = 0;
    if (!s_ctx.call_connected) {
        s_ctx.call_connected = 1;
        s_ctx.conn_t0_wall = lv_tick_get();
    }
    s_ctx.call_dsc.data = (const uint8_t *)s_ctx.call_buf;
    lv_image_set_src(s_ctx.call_img, &s_ctx.call_dsc);
    lv_obj_invalidate(s_ctx.call_img);
}

static int vcall_render_start(void)
{
    uint32_t w = (uint32_t)LV_HOR_RES;
    uint32_t h = (uint32_t)LV_VER_RES;
    uint32_t size = w * h * 3u;

    if (s_ctx.call_buf)
        return 0;
    s_ctx.call_buf = bitmap_buffer_alloc(size);
    if (!s_ctx.call_buf)
        return -1;
    if (bitmap_buffer_paddr(s_ctx.call_buf, &s_ctx.call_buf_paddr) != 0) {
        bitmap_buffer_free(s_ctx.call_buf);
        s_ctx.call_buf = NULL;
        s_ctx.call_buf_paddr = 0;
        return -1;
    }
    memset(s_ctx.call_buf, 0, size);
    s_ctx.call_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_ctx.call_dsc.header.cf = LV_COLOR_FORMAT_RGB888;
    s_ctx.call_dsc.header.w = (uint16_t)w;
    s_ctx.call_dsc.header.h = (uint16_t)h;
    s_ctx.call_dsc.header.stride = (uint16_t)(w * 3u);
    s_ctx.call_dsc.data = (const uint8_t *)s_ctx.call_buf;
    s_ctx.call_dsc.data_size = size;
    return 0;
}

static void vcall_render_stop(void)
{
    /* Let a copy in progress finish; after the timeout the buffers are kept for the next call. */
    s_ctx.call_src_ready_idx = -1;
    s_ctx.frame_pending = 0;
    int waited = 0;
    while (s_stage_inflight && waited < 300) {
        usleep(2000);
        waited += 2;
    }
    if (s_stage_inflight) {
        log_warn("[VCALL-VIDEO] stage busy after %dms, defer buffer release",
                 waited);
        return;
    }
    for (int i = 0; i < 2; i++) {
        if (s_ctx.call_src_buf[i]) {
            bitmap_buffer_free(s_ctx.call_src_buf[i]);
            s_ctx.call_src_buf[i] = NULL;
            s_ctx.call_src_paddr[i] = 0;
        }
    }
    s_ctx.call_src_size = 0;
    s_ctx.call_src_ready_idx = -1;
    s_ctx.call_src_write_idx = 0;
    s_ctx.frame_pending = 0;
    if (s_ctx.call_buf) {
        bitmap_buffer_free(s_ctx.call_buf);
        s_ctx.call_buf = NULL;
        s_ctx.call_buf_paddr = 0;
    }
    memset(&s_ctx.call_dsc, 0, sizeof(s_ctx.call_dsc));
}

/* ============================ media session ============================ */

/* The talk player belongs to the framework, so it is addressed with a NULL handle. */
static void vcall_set_video_cb(media_player_video_show_callback_t cb)
{
    multimedia_t *mm = (multimedia_t *)app_main_get_multimedia();

    if (mm && mm->player && mm->player->set_video_show_callback)
        (void)mm->player->set_video_show_callback(NULL, cb, NULL);
}

static void vcall_media_start(void)
{
    /* Decode gate first: the framework opens the talk player only when it is set. */
    nebula_talk_video_decode_set_enabled(1);
    (void)nebula_talk_audio_session_ensure_started();
    vcall_set_video_cb(vcall_video_show_cb);
    (void)vcall_render_start();
}

static void vcall_media_stop(void)
{
    vcall_set_video_cb(NULL);
    vcall_render_stop();
    /* The peer may keep pushing frames after a hang-up. */
    nebula_talk_video_decode_set_enabled(0);
    if (s_ctx.mic_muted) {
        nebula_talk_audio_set_mic_mute(0);
        s_ctx.mic_muted = 0;
    }
    nebula_talk_audio_session_release();
    s_ctx.call_connected = 0;
}

/* ============================ call flow ============================ */

/* Runs on the network pool thread: only record the result, the UI tick reports it. */
static void vcall_connect_cb(const char *dev_id, int result, void *user)
{
    (void)dev_id;
    (void)user;
    log_info("vcall: dev_connect(%s) result=%d", dev_id, result);
    s_ctx.conn_ret = result;
    s_ctx.conn_done = 1;
}

/** Start an outgoing call from a table row. */
static void vcall_start_outgoing(const char *dev_id, const char *dev_name)
{
    int ret;

    if (s_ctx.mode != VCALL_MODE_CONFIG && s_ctx.mode != VCALL_MODE_IDLE)
        return;
    s_disconnect_gen++;   /* cancel a pending deferred disconnect from the previous call */
    if (!s_nebula || !s_nebula->network || !s_nebula->network->dev_connect) {
        lv_label_set_text(s_ctx.cfg_status, lan("Service not ready"));
        return;
    }
    snprintf(s_ctx.peer_id, sizeof(s_ctx.peer_id), "%s", dev_id);
    snprintf(s_ctx.peer_name, sizeof(s_ctx.peer_name), "%s", dev_name);
    s_ctx.conn_done = 0;
    s_ctx.conn_ret = -1;
    s_ctx.conn_t0_ms = lv_tick_get();
    s_ctx.wait_t0_ms = 0;
    s_ctx.call_connected = 0;
    vcall_media_start();
    vcall_switch_mode(VCALL_MODE_CALLING);

    /* Async: OK = initiated, handshake result arrives via vcall_connect_cb;
     * NEGATIVE = immediate failure, the callback will never fire. */
    ret = s_nebula->network->dev_connect(dev_id, VC_CONNECT_TIMEOUT_MS,
                                         vcall_connect_cb, NULL);
    if (ret != 0) {
        log_warn("vcall: dev_connect(%s) immediate fail ret=%d", dev_id, ret);
        lv_label_set_text(s_ctx.call_status, lan("Call failed"));
        vcall_call_cleanup(1);
    }
}

static void vcall_call_cleanup(int back_to_config)
{
    /* Signal first: the peer stops streaming before our audio and link go away. */
    vcall_post_talk_out(0);
    vcall_media_stop();
    vcall_disconnect_deferred();
    s_ctx.peer_id[0] = '\0';
    s_ctx.peer_name[0] = '\0';
    s_ctx.conn_done = 0;
    s_ctx.call_connected = 0;
    if (back_to_config)
        vcall_switch_mode(VCALL_MODE_CONFIG);
    else
        vcall_switch_mode(VCALL_MODE_IDLE);
}

static void vcall_accept_incoming(void)
{
    if (s_ctx.mode != VCALL_MODE_RINGING)
        return;
    s_disconnect_gen++;   /* cancel a pending deferred disconnect */
    vcall_ring_show(0);
    vcall_media_start();
    vcall_post_talk_out(1);
    vcall_switch_mode(VCALL_MODE_IN_CALL);
}

static void vcall_reject_incoming(void)
{
    if (s_ctx.mode != VCALL_MODE_RINGING)
        return;
    vcall_ring_show(0);
    vcall_post_talk_out(0);   /* framework: directed CALL_TO_SERVER_E */
    vcall_disconnect_deferred();
    vcall_switch_mode(s_ctx.mode_before_ring);
}

/* ============================ UI: pages ============================ */

static void vcall_show_page(lv_obj_t *page)
{
    lv_obj_t *pages[3];
    pages[0] = s_ctx.page_main;
    pages[1] = s_ctx.page_config;
    pages[2] = s_ctx.page_call;
    for (int i = 0; i < 3; i++) {
        if (!pages[i] || !lv_obj_is_valid(pages[i]))
            continue;
        if (pages[i] == page)
            lv_obj_remove_flag(pages[i], LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(pages[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void vcall_switch_mode(vcall_mode_t mode)
{
    char buf[96];

    s_ctx.mode = mode;
    log_info("vcall: mode -> %d", (int)mode);
    switch (mode) {
    case VCALL_MODE_IDLE:
        vcall_show_page(s_ctx.page_main);
        lv_label_set_text(s_ctx.main_hint, lan("Discover devices to start a call"));
        break;
    case VCALL_MODE_CONFIG:
        vcall_show_page(s_ctx.page_config);
        break;
    case VCALL_MODE_CALLING:
        vcall_show_page(s_ctx.page_call);
        lv_obj_add_flag(s_ctx.call_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_ctx.call_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_ctx.btn_cancel, LV_OBJ_FLAG_HIDDEN);
        snprintf(buf, sizeof(buf),
                 (get_lan_index() == 1) ? "正在呼叫 %s ..." : "Calling %s ...",
                 s_ctx.peer_name);
        lv_label_set_text(s_ctx.call_status, buf);
        break;
    case VCALL_MODE_RINGING:
        /* Overlay over whatever page we came from. */
        vcall_ring_show(1);
        break;
    case VCALL_MODE_IN_CALL:
        vcall_show_page(s_ctx.page_call);
        lv_obj_remove_flag(s_ctx.call_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_ctx.call_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_ctx.btn_cancel, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_ctx.call_status, lan("Connected"));
        break;
    }
}

static void vcall_ring_show(int on)
{
    if (!s_ctx.ring_box || !lv_obj_is_valid(s_ctx.ring_box))
        return;
    if (on) {
        lv_obj_remove_flag(s_ctx.ring_box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_ctx.ring_box);
    } else {
        lv_obj_add_flag(s_ctx.ring_box, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ============================ discovery table ============================ */

static void vcall_refresh_devices(void)
{
    nebula_dev_info_t list[VC_DISCOVERY_MAX];
    int count = 0;
    char buf[64];
    lv_font_t *font;

    if (!s_nebula || !s_nebula->network || !s_nebula->network->discovery_get_list)
        return;
    memset(list, 0, sizeof(list));
    if (s_nebula->network->discovery_get_list(list, VC_DISCOVERY_MAX, &count) != 0)
        count = 0;
    if (count < 0)
        count = 0;
    if (count > VC_DISCOVERY_MAX)
        count = VC_DISCOVERY_MAX;

    /* Preserve the peer name while in a call: discovery entries expire. */
    if (s_ctx.mode != VCALL_MODE_CALLING && s_ctx.mode != VCALL_MODE_IN_CALL) {
        memcpy(s_ctx.devs, list, sizeof(list));
        s_ctx.dev_count = count;
    }

    if (!s_ctx.table || !lv_obj_is_valid(s_ctx.table))
        return;
    lv_table_set_row_cnt(s_ctx.table, (uint16_t)(count + 1));
    lv_table_set_cell_value(s_ctx.table, 0, 0, lan("Name"));
    lv_table_set_cell_value(s_ctx.table, 0, 1, lan("DevID"));
    lv_table_set_cell_value(s_ctx.table, 0, 2, "IP");
    for (int i = 0; i < count; i++) {
        lv_table_set_cell_value(s_ctx.table, (uint16_t)(i + 1), 0, s_ctx.devs[i].dev_name);
        lv_table_set_cell_value(s_ctx.table, (uint16_t)(i + 1), 1, s_ctx.devs[i].dev_id);
        snprintf(buf, sizeof(buf), "%s", s_ctx.devs[i].wlan_ip[0] ? s_ctx.devs[i].wlan_ip
                                                                  : s_ctx.devs[i].eth_ip);
        lv_table_set_cell_value(s_ctx.table, (uint16_t)(i + 1), 2, buf);
    }
    font = tablet_font_get_freetype_font(16);
    if (font)
        lv_obj_set_style_text_font(s_ctx.table, font, 0);

    if (s_ctx.cfg_status && lv_obj_is_valid(s_ctx.cfg_status)) {
        if (count == 0) {
            lv_label_set_text(s_ctx.cfg_status, lan("No device found on LAN"));
        } else {
            snprintf(buf, sizeof(buf),
                     (get_lan_index() == 1) ? "%d 台设备" : "%d device(s)", count);
            lv_label_set_text(s_ctx.cfg_status, buf);
        }
    }
}

/* ============================ timers ============================ */

static void vcall_ui_tick_cb(lv_timer_t *timer)
{
    (void)timer;
    uint32_t now;

    if (s_vcall_teardown)
        return;

    /* Incoming call / accept / hang-up events from the framework. */
    vcall_read_net2ui();
    if (s_vcall_teardown)
        return;
    now = lv_tick_get();

    if (s_ctx.mode == VCALL_MODE_CONFIG) {
        static unsigned last_refresh;
        if ((uint32_t)(now - last_refresh) >= VC_DISCOVER_MS) {
            last_refresh = now;
            vcall_refresh_devices();
        }
    }

    if (s_ctx.mode == VCALL_MODE_CALLING) {
        /* Phase 1: dev_connect still pending (callback not yet fired).
         * The framework does not time out on a silent peer, so do it here. */
        if (!s_ctx.conn_done) {
            if ((uint32_t)(now - s_ctx.conn_t0_ms) >= VC_CONNECT_TIMEOUT_MS + 5000u) {
                lv_label_set_text(s_ctx.call_status, lan("No response"));
                vcall_call_cleanup(1);
            }
        } else if (s_ctx.conn_ret != 0) {
            const char *why = lan("Call failed");
            if (s_ctx.conn_ret == NEBULA_PROTOCOL_ERROR_BUSY)
                why = lan("Peer busy");
            else if (s_ctx.conn_ret == NEBULA_PROTOCOL_ERROR_NOT_FOUND)
                why = lan("Peer offline");
            lv_label_set_text(s_ctx.call_status, why);
            vcall_call_cleanup(1);
        } else if (s_ctx.wait_t0_ms == 0) {
            /* Link up (framework already rang the peer); now wait accept. */
            char buf[96];
            s_ctx.wait_t0_ms = now;
            snprintf(buf, sizeof(buf),
                     (get_lan_index() == 1) ? "等待 %s 接听 ..." : "Waiting for %s ...",
                     s_ctx.peer_name);
            lv_label_set_text(s_ctx.call_status, buf);
        } else if ((uint32_t)(now - s_ctx.wait_t0_ms) >= VC_RING_TIMEOUT_MS) {
            lv_label_set_text(s_ctx.call_status, lan("No answer"));
            vcall_call_cleanup(1);
        }
    }

    if (s_ctx.mode == VCALL_MODE_RINGING &&
        (uint32_t)(now - s_ctx.ring_t0_ms) >= VC_RING_TIMEOUT_MS) {
        /* Nobody answered: reject on the peer's behalf. */
        lv_label_set_text(s_ctx.ring_label, lan("Missed call"));
        vcall_reject_incoming();
    }

    if (s_ctx.mode == VCALL_MODE_IN_CALL && s_ctx.call_connected) {
        /* 1 Hz duration text. */
        static unsigned last_dur;
        if ((uint32_t)(now - last_dur) >= 1000u) {
            unsigned secs = (now - s_ctx.conn_t0_wall) / 1000u;
            char buf[32];
            last_dur = now;
            snprintf(buf, sizeof(buf), "%02u:%02u", secs / 60u, secs % 60u);
            lv_label_set_text(s_ctx.call_status, buf);
        }
    }
}

static void vcall_render_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    vcall_render_tick();
}

/* ============================ event handlers ============================ */

static void vcall_back_cb(lv_event_t *e);

static void vcall_event_devices(lv_event_t *e)
{
    (void)e;
    if (s_vcall_teardown)
        return;
    vcall_ensure_nebula();
    vcall_switch_mode(VCALL_MODE_CONFIG);
    vcall_refresh_devices();
}

static void vcall_event_back_cfg(lv_event_t *e)
{
    (void)e;
    if (s_vcall_teardown)
        return;
    vcall_switch_mode(VCALL_MODE_IDLE);
}

static void vcall_event_table(lv_event_t *e)
{
    lv_obj_t *table = lv_event_get_target(e);
    uint32_t row = 0, col = 0;

    (void)e;
    if (s_vcall_teardown || s_ctx.mode != VCALL_MODE_CONFIG)
        return;
    lv_table_get_selected_cell(table, &row, &col);
    if (row == 0 || row > (uint32_t)s_ctx.dev_count)   /* header / empty */
        return;
    (void)col;
    log_info("vcall: call dev '%s' (%s)", s_ctx.devs[row - 1].dev_id,
             s_ctx.devs[row - 1].dev_name);
    vcall_start_outgoing(s_ctx.devs[row - 1].dev_id, s_ctx.devs[row - 1].dev_name);
}

static void vcall_event_cancel(lv_event_t *e)
{
    (void)e;
    if (s_vcall_teardown || s_ctx.mode != VCALL_MODE_CALLING)
        return;
    lv_label_set_text(s_ctx.call_status, lan("Cancelled"));
    vcall_call_cleanup(1);
}

static void vcall_event_accept(lv_event_t *e)
{
    (void)e;
    if (s_vcall_teardown)
        return;
    vcall_accept_incoming();
}

static void vcall_event_reject(lv_event_t *e)
{
    (void)e;
    if (s_vcall_teardown)
        return;
    vcall_reject_incoming();
}

static void vcall_event_hangup(lv_event_t *e)
{
    (void)e;
    if (s_vcall_teardown || s_ctx.mode != VCALL_MODE_IN_CALL)
        return;
    vcall_call_cleanup(1);
}

static void vcall_event_mic(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    (void)e;
    if (s_vcall_teardown || s_ctx.mode != VCALL_MODE_IN_CALL)
        return;
    s_ctx.mic_muted = !s_ctx.mic_muted;
    nebula_talk_audio_set_mic_mute(s_ctx.mic_muted);
    lv_obj_set_style_bg_color(btn, lv_color_hex(s_ctx.mic_muted ? VC_COLOR_DANGER
                                                                : VC_COLOR_BTN_IDLE), 0);
}

static void vcall_back_cb(lv_event_t *e)
{
    lv_obj_t *main = (lv_obj_t *)lv_event_get_user_data(e);

    s_vcall_teardown = 1;
    log_info("vcall: back: begin");
    /* Leave any active call cleanly before the widget tree dies. */
    if (s_ctx.mode == VCALL_MODE_CALLING || s_ctx.mode == VCALL_MODE_IN_CALL ||
        s_ctx.mode == VCALL_MODE_RINGING) {
        /* Signaling before media: same order rationale as vcall_call_cleanup. */
        vcall_post_talk_out(0);
        vcall_media_stop();
        vcall_disconnect_deferred();
    }
    /* Drop the ringtone: nebula stays up for ipc_camera after this app exits. */
    if (s_nebula)
        (void)nebula_talk_set_ring(NULL);
    if (s_ctx.ui_tick) {
        lv_timer_delete(s_ctx.ui_tick);
        s_ctx.ui_tick = NULL;
    }
    if (s_ctx.render_tick) {
        lv_timer_delete(s_ctx.render_tick);
        s_ctx.render_tick = NULL;
    }
    vcall_render_stop();
    /* Nebula is a process-wide singleton also used by ipc_camera: leave it
     * running (same policy as ipc_camera's transport arbitration). */
    if (main && lv_obj_is_valid(main))
        lv_obj_remove_flag(main, LV_OBJ_FLAG_HIDDEN);
    if (s_ctx.window && lv_obj_is_valid(s_ctx.window))
        lv_obj_delete(s_ctx.window);
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_nebula = NULL;
    s_vcall_teardown = 0;
    log_info("vcall: back: done");
}

/* ============================ UI construction ============================ */

static lv_obj_t *vcall_make_button(lv_obj_t *parent, const char *text, lv_color_t bg,
                                   lv_event_cb_t cb, lv_font_t *font)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, VC_BTN_W, VC_BTN_H);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, GUI_SCALE_VER(12), 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_hex(VC_COLOR_TEXT), 0);
    if (font)
        lv_obj_set_style_text_font(label, font, 0);
    lv_obj_center(label);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

static void vcall_build_ring_overlay(lv_obj_t *parent)
{
    lv_font_t *font_big = tablet_font_get_freetype_font(28);
    lv_font_t *font_btn = tablet_font_get_freetype_font(20);
    lv_obj_t *row;

    s_ctx.ring_box = lv_obj_create(parent);
    lv_obj_remove_style_all(s_ctx.ring_box);
    lv_obj_set_size(s_ctx.ring_box, GUI_SCALE(420), GUI_SCALE_VER(200));
    lv_obj_align(s_ctx.ring_box, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_ctx.ring_box, lv_color_hex(VC_COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(s_ctx.ring_box, LV_OPA_80, 0);
    lv_obj_set_style_radius(s_ctx.ring_box, GUI_SCALE_VER(16), 0);
    lv_obj_set_style_border_width(s_ctx.ring_box, 0, 0);
    lv_obj_remove_flag(s_ctx.ring_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_ctx.ring_box, LV_OBJ_FLAG_HIDDEN);

    s_ctx.ring_label = lv_label_create(s_ctx.ring_box);
    lv_label_set_text(s_ctx.ring_label, lan("Incoming call"));
    lv_obj_set_style_text_color(s_ctx.ring_label, lv_color_hex(VC_COLOR_TEXT), 0);
    if (font_big)
        lv_obj_set_style_text_font(s_ctx.ring_label, font_big, 0);
    lv_obj_align(s_ctx.ring_label, LV_ALIGN_TOP_MID, 0, GUI_SCALE_VER(24));

    row = lv_obj_create(s_ctx.ring_box);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), VC_RING_BTN_SIZE);
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, -GUI_SCALE_VER(20));
    lv_obj_set_layout(row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    s_ctx.btn_accept = lv_button_create(row);
    lv_obj_set_size(s_ctx.btn_accept, VC_RING_BTN_SIZE, VC_RING_BTN_SIZE);
    lv_obj_set_style_radius(s_ctx.btn_accept, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_ctx.btn_accept, lv_color_hex(VC_COLOR_PRIMARY), 0);
    lv_obj_set_style_bg_opa(s_ctx.btn_accept, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ctx.btn_accept, 0, 0);
    {
        lv_obj_t *lb = lv_label_create(s_ctx.btn_accept);
        lv_label_set_text(lb, lan("Answer"));
        lv_obj_set_style_text_color(lb, lv_color_hex(VC_COLOR_TEXT), 0);
        if (font_btn)
            lv_obj_set_style_text_font(lb, font_btn, 0);
        lv_obj_center(lb);
    }
    lv_obj_add_event_cb(s_ctx.btn_accept, vcall_event_accept, LV_EVENT_CLICKED, NULL);

    s_ctx.btn_reject = lv_button_create(row);
    lv_obj_set_size(s_ctx.btn_reject, VC_RING_BTN_SIZE, VC_RING_BTN_SIZE);
    lv_obj_set_style_radius(s_ctx.btn_reject, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_ctx.btn_reject, lv_color_hex(VC_COLOR_DANGER), 0);
    lv_obj_set_style_bg_opa(s_ctx.btn_reject, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ctx.btn_reject, 0, 0);
    {
        lv_obj_t *lb = lv_label_create(s_ctx.btn_reject);
        lv_label_set_text(lb, lan("Reject"));
        lv_obj_set_style_text_color(lb, lv_color_hex(VC_COLOR_TEXT), 0);
        if (font_btn)
            lv_obj_set_style_text_font(lb, font_btn, 0);
        lv_obj_center(lb);
    }
    lv_obj_add_event_cb(s_ctx.btn_reject, vcall_event_reject, LV_EVENT_CLICKED, NULL);
}

lv_result_t tablet_video_call_create(lv_obj_t *main)
{
    lv_obj_t *window;
    lv_font_t *font_mid;
    lv_font_t *font_small;

    if (s_ctx.window)
        return LV_RESULT_INVALID;
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_vcall_teardown = 0;
    s_ctx.main = main;

    if (vcall_ensure_nebula() != 0)
        log_warn("vcall: nebula not started yet, discovery disabled");

    window = lv_obj_create(lv_display_get_screen_active(lv_display_get_default()));
    lv_obj_remove_style_all(window);
    lv_obj_set_size(window, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(window, lv_color_hex(VC_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(window, LV_OPA_COVER, 0);
    s_ctx.window = window;

    tablet_create_top(window, lan("Video call"), vcall_back_cb, main);

    font_mid = tablet_font_get_freetype_font(22);
    font_small = tablet_font_get_freetype_font(16);
    if (!font_mid)
        font_mid = tablet_font_get_montserrat_font(22);

    /* ---- main page: standby look (dark, centered hint + one big entry) ---- */
    s_ctx.page_main = lv_obj_create(window);
    lv_obj_remove_style_all(s_ctx.page_main);
    lv_obj_set_size(s_ctx.page_main, LV_PCT(100), LV_PCT(90));
    lv_obj_align(s_ctx.page_main, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_remove_flag(s_ctx.page_main, LV_OBJ_FLAG_SCROLLABLE);

    s_ctx.main_hint = lv_label_create(s_ctx.page_main);
    lv_label_set_text(s_ctx.main_hint, lan("Discover devices to start a call"));
    lv_obj_set_style_text_color(s_ctx.main_hint, lv_color_hex(VC_COLOR_TEXT_DIM), 0);
    if (font_mid)
        lv_obj_set_style_text_font(s_ctx.main_hint, font_mid, 0);
    lv_obj_align(s_ctx.main_hint, LV_ALIGN_CENTER, 0, -GUI_SCALE_VER(60));

    s_ctx.btn_devices = vcall_make_button(s_ctx.page_main, lan("Discover devices"),
                                          lv_color_hex(VC_COLOR_PRIMARY), vcall_event_devices,
                                          font_mid);
    lv_obj_align(s_ctx.btn_devices, LV_ALIGN_CENTER, 0, GUI_SCALE_VER(40));

    /* ---- config page: discovered-device table ---- */
    s_ctx.page_config = lv_obj_create(window);
    lv_obj_remove_style_all(s_ctx.page_config);
    lv_obj_set_size(s_ctx.page_config, LV_PCT(100), LV_PCT(90));
    lv_obj_align(s_ctx.page_config, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_pad_all(s_ctx.page_config, GUI_SCALE(16), 0);
    lv_obj_set_style_pad_bottom(s_ctx.page_config, GUI_SCALE(16) + TABLET_HOME_BAR_H, 0);
    lv_obj_set_layout(s_ctx.page_config, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(s_ctx.page_config, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ctx.page_config, GUI_SCALE_VER(10), 0);
    lv_obj_remove_flag(s_ctx.page_config, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_ctx.page_config, LV_OBJ_FLAG_HIDDEN);

    s_ctx.table = lv_table_create(s_ctx.page_config);
    lv_obj_set_width(s_ctx.table, LV_PCT(100));
    lv_obj_set_height(s_ctx.table, VC_TABLE_H);
    lv_table_set_col_cnt(s_ctx.table, 3);
    lv_table_set_col_width(s_ctx.table, 0, GUI_SCALE(220));
    lv_table_set_col_width(s_ctx.table, 1, GUI_SCALE(300));
    lv_table_set_col_width(s_ctx.table, 2, GUI_SCALE(180));
    lv_obj_set_style_bg_color(s_ctx.table, lv_color_hex(VC_COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(s_ctx.table, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ctx.table, 0, 0);
    lv_obj_add_event_cb(s_ctx.table, vcall_event_table, LV_EVENT_VALUE_CHANGED, NULL);

    s_ctx.cfg_status = lv_label_create(s_ctx.page_config);
    lv_label_set_text(s_ctx.cfg_status, lan("Scanning ..."));
    lv_obj_set_style_text_color(s_ctx.cfg_status, lv_color_hex(VC_COLOR_TEXT_DIM), 0);
    if (font_small)
        lv_obj_set_style_text_font(s_ctx.cfg_status, font_small, 0);

    /* ---- call page: remote video + status + bottom bar ---- */
    s_ctx.page_call = lv_obj_create(window);
    lv_obj_remove_style_all(s_ctx.page_call);
    lv_obj_set_size(s_ctx.page_call, LV_PCT(100), LV_PCT(90));
    lv_obj_align(s_ctx.page_call, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(s_ctx.page_call, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_ctx.page_call, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_ctx.page_call, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_ctx.page_call, LV_OBJ_FLAG_HIDDEN);

    s_ctx.call_img = lv_image_create(s_ctx.page_call);
    lv_obj_set_size(s_ctx.call_img, LV_PCT(100), LV_PCT(100));
    lv_obj_center(s_ctx.call_img);
    lv_obj_add_flag(s_ctx.call_img, LV_OBJ_FLAG_HIDDEN);

    s_ctx.call_status = lv_label_create(s_ctx.page_call);
    lv_label_set_text(s_ctx.call_status, "");
    lv_obj_set_style_text_color(s_ctx.call_status, lv_color_hex(VC_COLOR_TEXT), 0);
    if (font_mid)
        lv_obj_set_style_text_font(s_ctx.call_status, font_mid, 0);
    lv_obj_align(s_ctx.call_status, LV_ALIGN_TOP_MID, 0, GUI_SCALE_VER(16));

    s_ctx.btn_cancel = vcall_make_button(s_ctx.page_call, lan("Cancel"),
                                         lv_color_hex(VC_COLOR_BTN_IDLE), vcall_event_cancel,
                                         font_mid);
    lv_obj_align(s_ctx.btn_cancel, LV_ALIGN_BOTTOM_MID, 0,
                 -(GUI_SCALE_VER(30) + (int)TABLET_HOME_BAR_H));

    s_ctx.call_bar = lv_obj_create(s_ctx.page_call);
    lv_obj_remove_style_all(s_ctx.call_bar);
    lv_obj_set_size(s_ctx.call_bar, LV_PCT(100), VC_BAR_H);
    lv_obj_align(s_ctx.call_bar, LV_ALIGN_BOTTOM_MID, 0,
                 -(int)TABLET_HOME_BAR_H);
    lv_obj_set_layout(s_ctx.call_bar, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(s_ctx.call_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_ctx.call_bar, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(s_ctx.call_bar, LV_OBJ_FLAG_HIDDEN);
    {
        lv_obj_t *mic = lv_button_create(s_ctx.call_bar);
        lv_obj_set_size(mic, GUI_SCALE(120), GUI_SCALE_VER(60));
        lv_obj_set_style_radius(mic, GUI_SCALE_VER(12), 0);
        lv_obj_set_style_bg_color(mic, lv_color_hex(VC_COLOR_BTN_IDLE), 0);
        lv_obj_set_style_bg_opa(mic, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(mic, 0, 0);
        {
            lv_obj_t *lb = lv_label_create(mic);
            lv_label_set_text(lb, lan("Mic"));
            lv_obj_set_style_text_color(lb, lv_color_hex(VC_COLOR_TEXT), 0);
            if (font_small)
                lv_obj_set_style_text_font(lb, font_small, 0);
            lv_obj_center(lb);
        }
        lv_obj_add_event_cb(mic, vcall_event_mic, LV_EVENT_CLICKED, NULL);
        s_ctx.btn_mic = mic;

        s_ctx.btn_hangup = vcall_make_button(s_ctx.call_bar, lan("Hang up"),
                                             lv_color_hex(VC_COLOR_DANGER), vcall_event_hangup,
                                             font_mid);
    }

    /* ---- incoming-call overlay (above every page) ---- */
    vcall_build_ring_overlay(window);

    s_ctx.ui_tick = lv_timer_create(vcall_ui_tick_cb, VC_UI_TICK_MS, NULL);
    s_ctx.render_tick = lv_timer_create(vcall_render_timer_cb, VC_RENDER_MS, NULL);

    vcall_switch_mode(VCALL_MODE_IDLE);
    return LV_RESULT_OK;
}

#endif /* CONFIG_APP_TABLET_VIDEO_CALL */
