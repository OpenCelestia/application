// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/packages/wearable.
 *
 * Luna form layer of the device-to-device video call. Protocol and media
 * live in video_call_core.c; this file owns the widgets, key map and the UI tick.
 */
#define LOG_TAG "WEARABLE_VIDEO_CALL_UI"

#include "wearable_video_call_ui.h"

#include "config.h"
#include "video_call_core.h"

#include "app_main.h"
#include "gui_common.h"
#include "gui_font.h"
#include "gui_shell.h"
#include "log.h"
#include "system_thread.h"
#include "system_time.h"
#include "wearable_home.h"

#include <cJSON.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef CONFIG_LCD_HOR_RES
#define CONFIG_LCD_HOR_RES 240
#endif
#ifndef CONFIG_LCD_VER_RES
#define CONFIG_LCD_VER_RES 240
#endif

#define APP_ENTRY_EXPORT __attribute__((visibility("default"))) __attribute__((used))

/* ---- theme (matches the dashcam dark look) ---- */
#define WVC_COLOR_BG          0x000000
#define WVC_COLOR_PANEL       0x1a1a1a
#define WVC_COLOR_TEXT        0xffffff
#define WVC_COLOR_DIM         0x888888
#define WVC_COLOR_ACCENT      0x05fbe2
#define WVC_COLOR_ANSWER      0x34c759
#define WVC_COLOR_DANGER      0xff3b30
#define WVC_COLOR_BTN_IDLE    0x2e2e2e

/* ---- layout (derived from the panel size, kept inside the round viewport) ----
 * FreeType CJK glyphs occupy ~1.3x the point size vertically, so every label
 * gets a fixed box (size * 3 / 2 + 4) instead of LV_SIZE_CONTENT: LVGL measures
 * auto-sized labels only at creation and later text changes would overlap. */
#define WVC_SCR_W             CONFIG_LCD_HOR_RES
#define WVC_SCR_H             CONFIG_LCD_VER_RES
#define WVC_TITLE_Y           12
#define WVC_TITLE_H           31              /* 18 pt CJK */
#define WVC_STATUS_Y          (WVC_TITLE_Y + WVC_TITLE_H + 2)
#define WVC_STATUS_H          25              /* 14 pt CJK */
#define WVC_ROW_Y             (WVC_STATUS_Y + WVC_STATUS_H + 6)
#define WVC_ROW_H             36
#define WVC_ROW_GAP           2
#define WVC_ROW_W             (WVC_SCR_W - 60)
#define WVC_ROW_X             ((WVC_SCR_W - WVC_ROW_W) / 2)
#define WVC_ROWS_VISIBLE      3
#define WVC_HINT_Y            (WVC_SCR_H - 26)
#define WVC_HINT_H            22              /* 12 pt CJK */
#define WVC_BTN_W             88
#define WVC_BTN_H             44
#define WVC_BTN_Y             148
#define WVC_BTN_FONT_H        28              /* 16 pt CJK inside the button */

/* ---- timing ---- */
#define WVC_UI_TICK_MS        200
#define WVC_DEVICE_REFRESH_MS 2000
#define WVC_BLINK_MS          500
#define WVC_KEY_LATCH_POLL_MS 50
/* Bootstrap retries: the previous form teardown (service stop + 150 ms signal
 * settle) may still own nebula when the app is re-entered quickly. */
#define WVC_BOOT_ATTEMPTS     6
#define WVC_BOOT_RETRY_MS     500
#define WVC_BOOT_STACK        (128 * 1024)

/* Local page ids (the call states map onto two pages). */
#define WVC_PAGE_LIST         0
#define WVC_PAGE_CALL         1

typedef struct {
    lv_obj_t *root;
    /* list page */
    lv_obj_t *page_list;
    lv_obj_t *title;
    lv_obj_t *status;
    lv_obj_t *rows[WVC_ROWS_VISIBLE];
    lv_obj_t *row_name[WVC_ROWS_VISIBLE];
    lv_obj_t *row_ip[WVC_ROWS_VISIBLE];
    lv_obj_t *hint;
    /* call page */
    lv_obj_t *page_call;
    lv_obj_t *call_title;     /* calling / incoming / in call */
    lv_obj_t *call_peer;      /* peer name or mm:ss duration */
    lv_obj_t *call_sub;       /* mute state / uplink hint */
    lv_obj_t *btn_answer;
    lv_obj_t *btn_reject;
    lv_obj_t *btn_action;     /* centered: cancel (CALLING) / hang up (IN_CALL) */
    /* timers */
    lv_timer_t *tick_timer;
    lv_timer_t *key_latch_timer;
    /* state */
    int created;
    int page;
    int boot;                 /* 1 once the bootstrap worker left the core alone */
    int sel;                  /* selected device row (ENTER target) */
    int row_base;             /* first visible device index */
    int blink;
    unsigned last_refresh_ms;
    unsigned last_blink_ms;
} wvc_ui_ctx_t;

static wvc_ui_ctx_t s_ui;
/* Blocks LVGL long-press-repeat KEY floods until the physical key is released. */
static int s_key_latched;
/* Bootstrap generation: a worker from an already-destroyed UI must not flip
 * s_ui.boot of a freshly re-created one (fast exit + re-enter). */
static unsigned s_wvc_boot_gen;

/* Forward declarations (keypad handlers refresh the device rows). */
static void wvc_rows_update(const video_call_ctx_t *ctx);

/* -------------------------------------------------------------------------- */
/* Language (settings.json language.id; lan()/get_lan_index() stay 0 on Luna) */
/* -------------------------------------------------------------------------- */

#define WVC_SETTINGS_PATH_DEFAULT "/etc/config/settings.json"

typedef struct {
    const char *en;
    const char *zh;
} wvc_text_t;

/* Exact-match table (strcmp, no prefix matching). */
static const wvc_text_t s_wvc_texts[] = {
    {"Video Call", "视频通话"},
    {"Discover devices to start a call", "发现设备开始通话"},
    {"Scanning ...", "扫描中 ..."},
    {"Devices found", "发现设备"},
    {"Connecting ...", "连接中 ..."},
    {"Calling", "呼叫中"},
    {"Incoming call", "来电"},
    {"Connected", "已接通"},
    {"No answer", "无人接听"},
    {"Peer busy", "对方忙"},
    {"Peer offline", "对方不在线"},
    {"Call failed", "呼叫失败"},
    {"Rejected", "对方已拒接"},
    {"Peer hung up", "对方已挂断"},
    {"Missed call", "未接来电"},
    {"Cancelled", "已取消"},
    {"Service not ready", "服务未就绪"},
    {"Device", "设备"},
    {"Answer", "接听"},
    {"Reject", "拒绝"},
    {"Cancel", "取消"},
    {"Hang up", "挂断"},
    {"Muted", "已静音"},
    {"Mic on", "麦克风开"},
    {"Sending video", "视频发送中"},
    {"Swipe up to exit", "上滑退出"},
};

static int s_wvc_zh;          /* 0 = English, 1 = Chinese */

/** One-shot language probe at create time (small file, read once). */
static void wvc_language_init(void)
{
    const char *path = getenv("APP_SETTINGS_CONFIG");
    FILE *fp;
    long size;
    char *buf;
    size_t n;
    cJSON *root = NULL;
    cJSON *language;
    cJSON *id;

    s_wvc_zh = 0;
    if (path == NULL || path[0] == '\0')
        path = WVC_SETTINGS_PATH_DEFAULT;

    fp = fopen(path, "rb");
    if (fp == NULL)
        return;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return;
    }
    size = ftell(fp);
    if (size <= 0 || size > (64 * 1024)) {
        fclose(fp);
        return;
    }
    rewind(fp);
    buf = (char *)malloc((size_t)size + 1);
    if (buf == NULL) {
        fclose(fp);
        return;
    }
    n = fread(buf, 1, (size_t)size, fp);
    fclose(fp);
    buf[n] = '\0';

    root = cJSON_Parse(buf);
    free(buf);
    if (root == NULL)
        return;
    language = cJSON_GetObjectItem(root, "language");
    if (cJSON_IsObject(language)) {
        id = cJSON_GetObjectItem(language, "id");
        if (cJSON_IsNumber(id))
            s_wvc_zh = (id->valueint == 1) ? 1 : 0;
    }
    cJSON_Delete(root);
}

/** Localize a fixed English key; unknown keys pass through unchanged. */
static const char *wvc_txt(const char *en)
{
    size_t i;

    if (!s_wvc_zh)
        return en;
    for (i = 0; i < sizeof(s_wvc_texts) / sizeof(s_wvc_texts[0]); i++) {
        if (strcmp(s_wvc_texts[i].en, en) == 0)
            return s_wvc_texts[i].zh;
    }
    return en;
}

/* -------------------------------------------------------------------------- */
/* Small helpers                                                               */
/* -------------------------------------------------------------------------- */

static lv_font_t *wvc_font(int size)
{
    lv_font_t *f = gui_font_get_cjk_font((uint16_t)size);

    if (f == NULL)
        f = (lv_font_t *)&lv_font_montserrat_14;
    return f;
}

/** Fixed-height CJK-safe label at (x, y) with the given width. */
static lv_obj_t *wvc_make_label(lv_obj_t *parent, int size, uint32_t color,
                                int x, int y, int w, int h)
{
    lv_obj_t *label = lv_label_create(parent);

    lv_obj_set_pos(label, x, y);
    lv_obj_set_size(label, w, h);
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(label, wvc_font(size), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_SCROLLABLE);
    return label;
}

/** Touch button with a centered CJK label. CLICK_FOCUSABLE is dropped so a
 *  touch tap never steals keypad focus from the root (ENTER stays deterministic). */
static lv_obj_t *wvc_make_button(lv_obj_t *parent, const char *text, uint32_t bg,
                                 lv_event_cb_t cb, int x, int y, int w, int h)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *label;

    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_CLICK_FOCUSABLE);

    label = wvc_make_label(btn, 16, WVC_COLOR_TEXT, 0, (h - WVC_BTN_FONT_H) / 2, w,
                           WVC_BTN_FONT_H);
    lv_label_set_text(label, text);

    /* Finger often rests >400ms and LVGL then sends LONG_PRESSED only. */
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_LONG_PRESSED, NULL);
    return btn;
}

/** Bubble touch so the launcher input layer still sees the swipe-up exit. */
static void wvc_enable_event_bubble(lv_obj_t *obj)
{
    uint32_t i;
    uint32_t n;

    if (obj == NULL)
        return;
    lv_obj_add_flag(obj, LV_OBJ_FLAG_EVENT_BUBBLE);
    n = lv_obj_get_child_count(obj);
    for (i = 0; i < n; i++)
        wvc_enable_event_bubble(lv_obj_get_child(obj, (int32_t)i));
}

static unsigned wvc_now_ms(void)
{
    long long ms = system_get_sys_run_time64();

    return (ms > 0) ? (unsigned)ms : 0u;
}

/* -------------------------------------------------------------------------- */
/* Keypad (single ENTER key on KM01W, edge-triggered like the dashcam)        */
/* -------------------------------------------------------------------------- */

static int wvc_key_from_keypad(void)
{
    lv_indev_t *indev = lv_indev_active();

    return indev != NULL && lv_indev_get_type(indev) == LV_INDEV_TYPE_KEYPAD;
}

static void wvc_keypad_attach(lv_obj_t *obj)
{
    lv_group_t *group = lv_group_get_default();
    lv_indev_t *indev = NULL;

    if (obj == NULL)
        return;
    if (group == NULL) {
        group = lv_group_create();
        if (group == NULL)
            return;
        lv_group_set_default(group);
    }
    lv_group_add_obj(group, obj);
    lv_group_focus_obj(obj);

    while ((indev = lv_indev_get_next(indev)) != NULL) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_KEYPAD) {
            lv_indev_set_group(indev, group);
            break;
        }
    }
}

static void wvc_key_latch_stop_timer(void)
{
    if (s_ui.key_latch_timer != NULL) {
        lv_timer_delete(s_ui.key_latch_timer);
        s_ui.key_latch_timer = NULL;
    }
}

static void wvc_key_latch_poll(lv_timer_t *timer)
{
    lv_indev_t *indev;

    (void)timer;
    if (!s_key_latched)
        return;
    indev = lv_indev_get_next(NULL);
    while (indev != NULL) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_KEYPAD)
            break;
        indev = lv_indev_get_next(indev);
    }
    if (indev == NULL || lv_indev_get_state(indev) != LV_INDEV_STATE_RELEASED)
        return;
    s_key_latched = 0;
    wvc_key_latch_stop_timer();
}

static void wvc_key_latch_arm(void)
{
    s_key_latched = 1;
    if (s_ui.key_latch_timer == NULL)
        s_ui.key_latch_timer = lv_timer_create(wvc_key_latch_poll,
                                               WVC_KEY_LATCH_POLL_MS, NULL);
}

/** ENTER action per call mode (touch buttons mirror the same core calls). */
static void wvc_enter_activate(void)
{
    const video_call_ctx_t *ctx = video_call_core_ctx();

    switch (ctx->mode) {
    case VIDEO_CALL_MODE_IDLE:
        if (ctx->dev_count > 0) {
            int idx = s_ui.sel % ctx->dev_count;

            log_info("video call: ENTER call dev[%d] '%s'", idx, ctx->devs[idx].dev_id);
            (void)video_call_core_call(ctx->devs[idx].dev_id, ctx->devs[idx].dev_name);
        } else {
            (void)video_call_core_refresh_devices();
        }
        break;
    case VIDEO_CALL_MODE_CONNECTING:
    case VIDEO_CALL_MODE_CALLING:
        video_call_core_cancel();
        break;
    case VIDEO_CALL_MODE_RINGING:
        video_call_core_answer();
        break;
    case VIDEO_CALL_MODE_IN_CALL:
        (void)video_call_core_set_mute(!ctx->mic_muted);
        break;
    default:
        break;
    }
}

/** Power key short press (linux 90 -> LV_KEY_HOME, the dashcam snap key):
 *  the only way to move the selection past the 3 visible rows without touch. */
static void wvc_home_activate(void)
{
    const video_call_ctx_t *ctx = video_call_core_ctx();

    if (ctx->mode != VIDEO_CALL_MODE_IDLE || ctx->dev_count <= 1)
        return;
    s_ui.sel = (s_ui.sel + 1) % ctx->dev_count;
    wvc_rows_update(ctx);
}

static void wvc_on_key(lv_event_t *e)
{
    uint32_t key;

    if (!s_ui.created || lv_event_get_code(e) != LV_EVENT_KEY)
        return;

    key = lv_event_get_key(e);
    if (key == LV_KEY_ESC) {
        /* Same exit path as the swipe-up gesture (keypad only, not touch). */
        (void)wearable_home_on_gesture(GUI_SHELL_GESTURE_SWIPE_UP);
        return;
    }
    if (key != LV_KEY_ENTER && key != LV_KEY_HOME)
        return;
    if (!wvc_key_from_keypad())
        return;

    /* LVGL repeats non-ENTER keys on long press (~100ms): edge-trigger once
     * per physical press and ignore the flood until the key is released. */
    if (s_key_latched)
        return;
    wvc_key_latch_arm();
    if (key == LV_KEY_ENTER)
        wvc_enter_activate();
    else
        wvc_home_activate();
}

/* -------------------------------------------------------------------------- */
/* Bootstrap worker (nebula start must stay off the LVGL thread)              */
/* -------------------------------------------------------------------------- */

static void *wvc_bootstrap_thread(void *arg)
{
    unsigned gen = (unsigned)(uintptr_t)arg;
    int attempt;

    (void)thread_set_current_name("vcall_boot");

    for (attempt = 0; attempt < WVC_BOOT_ATTEMPTS; attempt++) {
        if (video_call_core_start_service() == 0) {
            (void)video_call_core_refresh_devices();
            break;
        }
        /* Retry: a previous form teardown may still be stopping the service. */
        usleep(WVC_BOOT_RETRY_MS * 1000);
    }
    /* UI takes over from the next tick (failed start shows SERVICE_NOT_READY,
     * which the core already recorded in its status). Only the current UI
     * generation may flip the flag. */
    if (s_ui.created && gen == s_wvc_boot_gen)
        s_ui.boot = 1;
    log_info("video call: bootstrap done (attempt %d gen %u)", attempt, gen);
    return NULL;
}

static void wvc_bootstrap_start(void)
{
    pthread_attr_t attr;
    pthread_t tid;

    s_ui.boot = 0;
    s_wvc_boot_gen++;
    if (pthread_attr_init(&attr) != 0)
        return;
    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_attr_setstacksize(&attr, WVC_BOOT_STACK);
    if (pthread_create(&tid, &attr, wvc_bootstrap_thread,
                       (void *)(uintptr_t)s_wvc_boot_gen) != 0) {
        s_ui.boot = 1; /* let the UI run; discovery just stays unavailable */
        log_error("video call: bootstrap thread create failed");
    }
    pthread_attr_destroy(&attr);
}

/* -------------------------------------------------------------------------- */
/* Widget refresh                                                              */
/* -------------------------------------------------------------------------- */

static void wvc_show_page(int page)
{
    if (s_ui.page == page)
        return;
    s_ui.page = page;
    if (page == WVC_PAGE_LIST) {
        lv_obj_remove_flag(s_ui.page_list, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_ui.page_call, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(s_ui.page_call, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_ui.page_list, LV_OBJ_FLAG_HIDDEN);
    }
}

/** Device rows: fixed pool of buttons, only labels/visibility change. */
static void wvc_rows_update(const video_call_ctx_t *ctx)
{
    int i;
    int count = ctx->dev_count;

    if (count > VIDEO_CALL_MAX_DEVICES)
        count = VIDEO_CALL_MAX_DEVICES;
    if (s_ui.sel >= count)
        s_ui.sel = (count > 0) ? count - 1 : 0;
    if (s_ui.sel < s_ui.row_base)
        s_ui.row_base = s_ui.sel;
    if (s_ui.sel >= s_ui.row_base + WVC_ROWS_VISIBLE)
        s_ui.row_base = s_ui.sel - WVC_ROWS_VISIBLE + 1;
    if (s_ui.row_base + WVC_ROWS_VISIBLE > count && count >= WVC_ROWS_VISIBLE)
        s_ui.row_base = count - WVC_ROWS_VISIBLE;
    if (s_ui.row_base < 0)
        s_ui.row_base = 0;

    for (i = 0; i < WVC_ROWS_VISIBLE; i++) {
        int dev = s_ui.row_base + i;
        char ip[24];
        const char *src;

        if (dev >= count) {
            lv_obj_add_flag(s_ui.rows[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(s_ui.rows[i], LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_ui.row_name[i],
                          ctx->devs[dev].dev_name[0] ? ctx->devs[dev].dev_name
                                                     : ctx->devs[dev].dev_id);
        src = ctx->devs[dev].wlan_ip[0] ? ctx->devs[dev].wlan_ip : ctx->devs[dev].eth_ip;
        snprintf(ip, sizeof(ip), "%s", src);
        lv_label_set_text(s_ui.row_ip[i], ip);
        lv_obj_set_style_border_color(s_ui.rows[i],
                                      lv_color_hex(dev == s_ui.sel ? WVC_COLOR_ACCENT
                                                                   : WVC_COLOR_PANEL), 0);
        lv_obj_set_style_border_width(s_ui.rows[i], (dev == s_ui.sel) ? 2 : 1, 0);
    }
}

/** Status line of the list page (also shows ended-call notices). */
static void wvc_status_update(const video_call_ctx_t *ctx)
{
    char buf[64];

    if (ctx->mode != VIDEO_CALL_MODE_IDLE) {
        lv_label_set_text(s_ui.status, wvc_txt(video_call_status_text(ctx->status)));
        return;
    }
    switch (ctx->status) {
    case VIDEO_CALL_STATUS_FOUND:
        snprintf(buf, sizeof(buf), s_wvc_zh ? "%d 台设备" : "%d device(s)", ctx->dev_count);
        lv_label_set_text(s_ui.status, buf);
        break;
    case VIDEO_CALL_STATUS_SCANNING:
    case VIDEO_CALL_STATUS_IDLE:
        lv_label_set_text(s_ui.status,
                          (ctx->dev_count > 0) ? wvc_txt("Devices found")
                                               : wvc_txt("Scanning ..."));
        break;
    default:
        /* Notice statuses (no answer, rejected, ...) keep the line for the
         * core's notice window, then fall back to the list state. */
        lv_label_set_text(s_ui.status, wvc_txt(video_call_status_text(ctx->status)));
        break;
    }
}

/** Call page per mode: peer/duration line, sub line and button set. */
static void wvc_call_page_update(const video_call_ctx_t *ctx)
{
    /* The framework does not signal the caller name: the core fills in the
     * English placeholder, which still goes through the local table. */
    const char *peer = (ctx->peer_name[0] && strcmp(ctx->peer_name, "Device") != 0)
                           ? ctx->peer_name
                           : wvc_txt("Device");
    char buf[48];

    switch (ctx->mode) {
    case VIDEO_CALL_MODE_CONNECTING:
    case VIDEO_CALL_MODE_CALLING:
        lv_label_set_text(s_ui.call_title, wvc_txt("Calling"));
        snprintf(buf, sizeof(buf), s_wvc_zh ? "正在呼叫 %s ..." : "Calling %s ...", peer);
        lv_label_set_text(s_ui.call_peer, buf);
        lv_label_set_text(s_ui.call_sub, "");
        lv_obj_remove_flag(s_ui.btn_action, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_ui.btn_answer, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_ui.btn_reject, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(s_ui.btn_action, lv_color_hex(WVC_COLOR_BTN_IDLE), 0);
        wvc_show_page(WVC_PAGE_CALL);
        break;
    case VIDEO_CALL_MODE_RINGING:
        lv_label_set_text(s_ui.call_title, wvc_txt("Incoming call"));
        lv_label_set_text(s_ui.call_peer, peer);
        lv_label_set_text(s_ui.call_sub, "");
        lv_obj_add_flag(s_ui.btn_action, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_ui.btn_answer, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_ui.btn_reject, LV_OBJ_FLAG_HIDDEN);
        wvc_show_page(WVC_PAGE_CALL);
        break;
    case VIDEO_CALL_MODE_IN_CALL:
        lv_label_set_text(s_ui.call_title, wvc_txt("Connected"));
        /* Stop the ring/wait blink on this stable state. */
        lv_obj_set_style_text_color(s_ui.call_title, lv_color_hex(WVC_COLOR_ACCENT), 0);
        snprintf(buf, sizeof(buf), "%02d:%02d", ctx->elapsed_s / 60, ctx->elapsed_s % 60);
        lv_label_set_text(s_ui.call_peer, buf);
        /* Uplink hint + mute state share the sub line (Luna sends, never decodes). */
        snprintf(buf, sizeof(buf), "%s  %s",
                 wvc_txt(ctx->mic_muted ? "Muted" : "Mic on"), wvc_txt("Sending video"));
        lv_label_set_text(s_ui.call_sub, buf);
        lv_obj_remove_flag(s_ui.btn_action, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_ui.btn_answer, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_ui.btn_reject, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(s_ui.btn_action, lv_color_hex(WVC_COLOR_DANGER), 0);
        wvc_show_page(WVC_PAGE_CALL);
        break;
    default:
        wvc_show_page(WVC_PAGE_LIST);
        break;
    }
}

static void wvc_apply_state(const video_call_ctx_t *ctx)
{
    if (ctx->mode == VIDEO_CALL_MODE_IDLE) {
        wvc_show_page(WVC_PAGE_LIST);
        wvc_rows_update(ctx);
        wvc_status_update(ctx);
    } else {
        wvc_call_page_update(ctx);
    }
}

/** Attention blink for the ring/outgoing wait (cheap: recolor only). */
static void wvc_blink_apply(const video_call_ctx_t *ctx, unsigned now)
{
    uint32_t color;

    if (ctx->mode != VIDEO_CALL_MODE_RINGING && ctx->mode != VIDEO_CALL_MODE_CALLING &&
        ctx->mode != VIDEO_CALL_MODE_CONNECTING)
        return;
    if (s_ui.last_blink_ms != 0 && now - s_ui.last_blink_ms < WVC_BLINK_MS)
        return;
    s_ui.last_blink_ms = now;
    s_ui.blink = !s_ui.blink;
    color = s_ui.blink ? WVC_COLOR_ACCENT : WVC_COLOR_TEXT;
    lv_obj_set_style_text_color(s_ui.call_title, lv_color_hex(color), 0);
}

/* -------------------------------------------------------------------------- */
/* Periodic tick                                                               */
/* -------------------------------------------------------------------------- */

static void wvc_tick_cb(lv_timer_t *timer)
{
    const video_call_ctx_t *ctx;
    unsigned now;
    unsigned ev;

    (void)timer;
    if (!s_ui.created)
        return;

    now = wvc_now_ms();
    if (!s_ui.boot)
        return; /* bootstrap worker owns the core until it is done */

    ctx = video_call_core_ctx();

    /* Discovery snapshot every 2s while the list is shown. The core freezes
     * the list during a call, so this never runs mid-call. */
    if (ctx->mode == VIDEO_CALL_MODE_IDLE &&
        (s_ui.last_refresh_ms == 0 || now - s_ui.last_refresh_ms >= WVC_DEVICE_REFRESH_MS)) {
        s_ui.last_refresh_ms = now;
        (void)video_call_core_refresh_devices();
        ctx = video_call_core_ctx();
        wvc_rows_update(ctx);
        wvc_status_update(ctx);
    }

    ev = video_call_core_tick(now);
    ctx = video_call_core_ctx();

    if (ev & (VIDEO_CALL_EV_MODE | VIDEO_CALL_EV_STATUS | VIDEO_CALL_EV_DEVICES |
              VIDEO_CALL_EV_MUTED))
        wvc_apply_state(ctx);
    else if (ev & VIDEO_CALL_EV_ELAPSED)
        wvc_call_page_update(ctx); /* duration line only */

    wvc_blink_apply(ctx, now);
}

/* -------------------------------------------------------------------------- */
/* Touch events                                                                */
/* -------------------------------------------------------------------------- */

static void wvc_event_row(lv_event_t *e)
{
    lv_obj_t *row = lv_event_get_target(e);
    const video_call_ctx_t *ctx;
    int i;
    int dev;

    if (!s_ui.created)
        return;
    ctx = video_call_core_ctx();
    if (ctx->mode != VIDEO_CALL_MODE_IDLE || ctx->dev_count <= 0)
        return;

    for (i = 0; i < WVC_ROWS_VISIBLE; i++) {
        if (s_ui.rows[i] == row)
            break;
    }
    if (i >= WVC_ROWS_VISIBLE)
        return;
    dev = s_ui.row_base + i;
    if (dev >= ctx->dev_count)
        return;
    s_ui.sel = dev;
    log_info("video call: row tap dev[%d] '%s'", dev, ctx->devs[dev].dev_id);
    wvc_rows_update(ctx);
    (void)video_call_core_call(ctx->devs[dev].dev_id, ctx->devs[dev].dev_name);
}

static void wvc_event_answer(lv_event_t *e)
{
    (void)e;
    if (s_ui.created)
        video_call_core_answer();
}

static void wvc_event_reject(lv_event_t *e)
{
    (void)e;
    if (s_ui.created)
        video_call_core_reject();
}

static void wvc_event_action(lv_event_t *e)
{
    const video_call_ctx_t *ctx;

    (void)e;
    if (!s_ui.created)
        return;
    ctx = video_call_core_ctx();
    if (ctx->mode == VIDEO_CALL_MODE_CONNECTING || ctx->mode == VIDEO_CALL_MODE_CALLING)
        video_call_core_cancel();
    else if (ctx->mode == VIDEO_CALL_MODE_IN_CALL)
        video_call_core_hang_up();
}

/* -------------------------------------------------------------------------- */
/* Build / teardown                                                            */
/* -------------------------------------------------------------------------- */

static void wvc_build_list_page(lv_obj_t *parent)
{
    int i;

    s_ui.page_list = lv_obj_create(parent);
    lv_obj_remove_style_all(s_ui.page_list);
    lv_obj_set_size(s_ui.page_list, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(s_ui.page_list, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(s_ui.page_list, LV_OBJ_FLAG_SCROLLABLE);

    s_ui.title = wvc_make_label(s_ui.page_list, 18, WVC_COLOR_ACCENT, 0, WVC_TITLE_Y,
                                WVC_SCR_W, WVC_TITLE_H);
    lv_label_set_text(s_ui.title, wvc_txt("Video Call"));

    s_ui.status = wvc_make_label(s_ui.page_list, 14, WVC_COLOR_DIM, 10, WVC_STATUS_Y,
                                 WVC_SCR_W - 20, WVC_STATUS_H);
    lv_label_set_text(s_ui.status, wvc_txt("Scanning ..."));

    for (i = 0; i < WVC_ROWS_VISIBLE; i++) {
        int y = WVC_ROW_Y + i * (WVC_ROW_H + WVC_ROW_GAP);
        lv_obj_t *row = lv_button_create(s_ui.page_list);

        lv_obj_set_pos(row, WVC_ROW_X, y);
        lv_obj_set_size(row, WVC_ROW_W, WVC_ROW_H);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(WVC_COLOR_PANEL), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(WVC_COLOR_PANEL), 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICK_FOCUSABLE);
        lv_obj_add_event_cb(row, wvc_event_row, LV_EVENT_CLICKED, NULL);
        s_ui.rows[i] = row;

        /* One line: name left, IP right (fixed boxes: no reflow on text change). */
        s_ui.row_name[i] = wvc_make_label(row, 16, WVC_COLOR_TEXT, 8, 4,
                                          WVC_ROW_W / 2 - 12, 28);
        lv_obj_set_style_text_align(s_ui.row_name[i], LV_TEXT_ALIGN_LEFT, 0);
        s_ui.row_ip[i] = wvc_make_label(row, 12, WVC_COLOR_DIM, WVC_ROW_W / 2 + 4, 10,
                                        WVC_ROW_W / 2 - 12, 22);
        lv_obj_set_style_text_align(s_ui.row_ip[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    }

    s_ui.hint = wvc_make_label(s_ui.page_list, 12, WVC_COLOR_DIM, 40, WVC_HINT_Y,
                               WVC_SCR_W - 80, WVC_HINT_H);
    lv_label_set_text(s_ui.hint, wvc_txt("Swipe up to exit"));
}

static void wvc_build_call_page(lv_obj_t *parent)
{
    s_ui.page_call = lv_obj_create(parent);
    lv_obj_remove_style_all(s_ui.page_call);
    lv_obj_set_size(s_ui.page_call, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(s_ui.page_call, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(s_ui.page_call, LV_OBJ_FLAG_SCROLLABLE);

    s_ui.call_title = wvc_make_label(s_ui.page_call, 20, WVC_COLOR_ACCENT, 20, 30,
                                     WVC_SCR_W - 40, 34);
    lv_label_set_text(s_ui.call_title, wvc_txt("Calling"));

    s_ui.call_peer = wvc_make_label(s_ui.page_call, 18, WVC_COLOR_TEXT, 16, 74,
                                    WVC_SCR_W - 32, 31);
    lv_label_set_text(s_ui.call_peer, "");

    s_ui.call_sub = wvc_make_label(s_ui.page_call, 13, WVC_COLOR_DIM, 16, 112,
                                   WVC_SCR_W - 32, 24);
    lv_label_set_text(s_ui.call_sub, "");

    /* Buttons sit at y 148..192: inside the inscribed circle of the 240x240
     * round panel (corners at |dx|<=92, |dy|<=72 are all < r=120). */
    s_ui.btn_answer = wvc_make_button(s_ui.page_call, wvc_txt("Answer"), WVC_COLOR_ANSWER,
                                      wvc_event_answer, 28, WVC_BTN_Y, WVC_BTN_W, WVC_BTN_H);
    s_ui.btn_reject = wvc_make_button(s_ui.page_call, wvc_txt("Reject"), WVC_COLOR_DANGER,
                                      wvc_event_reject, 124, WVC_BTN_Y, WVC_BTN_W, WVC_BTN_H);
    s_ui.btn_action = wvc_make_button(s_ui.page_call, wvc_txt("Cancel"), WVC_COLOR_BTN_IDLE,
                                      wvc_event_action, (WVC_SCR_W - WVC_BTN_W - 20) / 2 + 10,
                                      WVC_BTN_Y, WVC_BTN_W + 20, WVC_BTN_H);

    lv_obj_add_flag(s_ui.page_call, LV_OBJ_FLAG_HIDDEN);
}

int wearable_video_call_ui_create(lv_obj_t *launcher_main)
{
    if (launcher_main == NULL)
        return -1;
    if (s_ui.created)
        wearable_video_call_ui_destroy();

    memset(&s_ui, 0, sizeof(s_ui));
    s_key_latched = 0;
    wvc_language_init();

    video_call_core_init();

    s_ui.root = lv_obj_create(launcher_main);
    lv_obj_remove_style_all(s_ui.root);
    lv_obj_set_size(s_ui.root, lv_pct(100), lv_pct(100));
    lv_obj_center(s_ui.root);
    lv_obj_set_style_bg_color(s_ui.root, lv_color_hex(WVC_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_ui.root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_ui.root, LV_OBJ_FLAG_SCROLLABLE);
    /* Keypad-driven app: a touch on the background must not grab focus. */
    lv_obj_remove_flag(s_ui.root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_ui.root, LV_OBJ_FLAG_CLICK_FOCUSABLE);

    wvc_build_list_page(s_ui.root);
    wvc_build_call_page(s_ui.root);

    s_ui.created = 1;

    wvc_enable_event_bubble(s_ui.root);
    lv_obj_add_event_cb(s_ui.root, wvc_on_key, LV_EVENT_KEY, NULL);
    wvc_keypad_attach(s_ui.root);

    wvc_apply_state(video_call_core_ctx());

    /* nebula start (dlopen + TCP 51234 + announce) stays off the LVGL thread. */
    wvc_bootstrap_start();

    s_ui.tick_timer = lv_timer_create(wvc_tick_cb, WVC_UI_TICK_MS, NULL);
    log_info("video call UI created (%dx%d, ENTER=select/call/mute)",
             WVC_SCR_W, WVC_SCR_H);
    return 0;
}

APP_ENTRY_EXPORT void wearable_video_call_ui_destroy(void)
{
    lv_obj_t *home_root;

    if (!s_ui.created)
        return;

    log_info("video call UI destroy (end call + stop nebula)");

    if (s_ui.tick_timer != NULL) {
        lv_timer_delete(s_ui.tick_timer);
        s_ui.tick_timer = NULL;
    }
    wvc_key_latch_stop_timer();
    s_key_latched = 0;

    video_call_core_deinit();

    if (s_ui.root && lv_obj_is_valid(s_ui.root)) {
        lv_group_t *group = lv_group_get_default();

        if (group)
            lv_group_remove_obj(s_ui.root);
        lv_obj_delete(s_ui.root);
    }
    memset(&s_ui, 0, sizeof(s_ui));
    s_key_latched = 0;

    /* Return keypad focus to the launcher so home navigation keeps working. */
    home_root = wearable_home_get_root();
    if (home_root)
        wvc_keypad_attach(home_root);

    log_info("video call UI destroyed");
}

static void (*const s_keep_wearable_video_call_ui_destroy)(void) =
    wearable_video_call_ui_destroy;
