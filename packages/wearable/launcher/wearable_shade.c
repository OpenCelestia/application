// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Luna pull-down task bar: full-screen opaque overlay with a date top bar and
 * a 2x2 shortcut grid. Only the Wi-Fi button is populated for now; the other
 * three slots stay reserved. Gestures are swallowed while the shade is open
 * (SWIPE_UP closes it); LVGL clicks on the button open QR provisioning.
 */
#define LOG_TAG "WEARABLE_SHADE"

#include "wearable_shade.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "app_globle_config.h"
#include "app_main.h"
#include "gui_common.h"
#include "gui_font.h"
#include "log.h"
#include "lvgl.h"
#include "wearable_input.h"
#include "wearable_wifi_provision.h"

#if CONFIG_NETWORK_SUPPORTED
#include "network.h"
#endif

/* Design tokens from .document/2026-12-09-luna-shade-wifi-design.md. */
#define SHADE_COLOR_PANEL      0x0c0e12
#define SHADE_COLOR_LINE       0x263040
#define SHADE_COLOR_SLOT       0x101318
#define SHADE_COLOR_SLOT_LINE  0x1c2430
#define SHADE_COLOR_CARD       0x161616
#define SHADE_COLOR_ACCENT     0x05fbe2
#define SHADE_COLOR_TEXT       0xdddddd

#define SHADE_W                240
#define SHADE_H                240
#define SHADE_TOP_BAR_H        40
/* 2x2 grid: 100x84 cells at x=12/128, y=48/148 (below the 40px top bar,
 * centered with 12/16px gutters so the four tiles read as one group). */
static const int32_t shade_slot_x[2] = { 12, 128 };
static const int32_t shade_slot_y[2] = { 48, 148 };
#define SHADE_TILE_BOX_OFF_X   24   /* 52x52 icon box inside the 100-wide cell */
#define SHADE_TILE_BOX_OFF_Y   4
#define SHADE_TILE_BOX_SZ      52
#define SHADE_TILE_LABEL_OFF_Y 58
/* The tile icon is a native 48px drawing (no scaling). */
#define SHADE_WIFI_ICON_SZ     48

/* Tile icon: freshly drawn 48px line-style glyphs (res/image/status, installed
 * to /usr/gui/image/status/). The clock's 28px wifi.png is NOT reused here —
 * upscaling it looked soft. */
#define SHADE_WIFI_ICON        "status/wifi_big.png"
#define SHADE_WIFI_ICON_ON     "status/wifi_big_on.png"

/* Slide animations. Full-travel durations stay short (the +80ms release
 * debounce already delays every gesture); slide_to scales the duration by
 * remaining travel. Live finger-follow was tried and dropped: at ~25fps
 * rendering it visibly stutters on this panel. */
#define SHADE_ANIM_OPEN_MS     120
#define SHADE_ANIM_CLOSE_MS    100
#define SHADE_ANIM_MIN_MS      50

typedef struct {
    lv_obj_t *root;
    lv_obj_t *label_date;
    lv_obj_t *btn_wifi;
    lv_obj_t *image_wifi;
    lv_obj_t *label_wifi_symbol; /* LV_SYMBOL_WIFI fallback when the PNG is missing */
    lv_obj_t *label_wifi;
    lv_obj_t *dot;               /* connected badge on the icon box */
    int png_ok;
    int connected;
} wearable_shade_ctx_t;

static wearable_shade_ctx_t s_shade;
static int s_shade_open;
static lv_obj_t *s_shade_parent;

static void shade_anim_y_cb(void *var, int32_t v);
static void shade_close_anim_ready_cb(lv_anim_t *a);
static void shade_update_date(void);
static void shade_wifi_click_cb(lv_event_t *e);
static void shade_on_delete_cb(lv_event_t *e);

static void shade_enable_event_bubble(lv_obj_t *obj)
{
    uint32_t i;
    uint32_t count;

    if (!obj) {
        return;
    }

    lv_obj_add_flag(obj, LV_OBJ_FLAG_EVENT_BUBBLE);
    count = lv_obj_get_child_count(obj);
    for (i = 0; i < count; i++) {
        shade_enable_event_bubble(lv_obj_get_child(obj, (int32_t)i));
    }
}

static lv_font_t *shade_font(uint16_t weight)
{
    lv_font_t *font = gui_font_get_cjk_font(weight);

    return font ? font : (lv_font_t *)&lv_font_montserrat_16;
}

static void shade_slot_box(lv_obj_t *parent, int32_t x, int32_t y)
{
    lv_obj_t *box = lv_obj_create(parent);

    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, SHADE_TILE_BOX_SZ, SHADE_TILE_BOX_SZ);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_style_bg_color(box, lv_color_hex(SHADE_COLOR_SLOT), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 10, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_border_color(box, lv_color_hex(SHADE_COLOR_SLOT_LINE), 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_CLICKABLE);
}

static void shade_build_wifi_button(lv_obj_t *parent)
{
    lv_obj_t *box;
    lv_obj_t *label;
    int32_t bx = shade_slot_x[0];
    int32_t by = shade_slot_y[0];

    /* Full-cell hit target; visuals are non-clickable children. */
    s_shade.btn_wifi = lv_obj_create(parent);
    lv_obj_remove_style_all(s_shade.btn_wifi);
    lv_obj_set_size(s_shade.btn_wifi, 100, 84);
    lv_obj_set_pos(s_shade.btn_wifi, bx, by);
    lv_obj_add_flag(s_shade.btn_wifi, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_shade.btn_wifi, shade_wifi_click_cb, LV_EVENT_CLICKED, NULL);

    box = lv_obj_create(s_shade.btn_wifi);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, SHADE_TILE_BOX_SZ, SHADE_TILE_BOX_SZ);
    lv_obj_set_pos(box, SHADE_TILE_BOX_OFF_X, SHADE_TILE_BOX_OFF_Y);
    lv_obj_set_style_bg_color(box, lv_color_hex(SHADE_COLOR_CARD), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 10, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_CLICKABLE);

    /* PNG icons first (same files as the clock indicator); LV_SYMBOL_WIFI is the
     * fallback so the button still reads when /usr/gui/image/status is missing. */
    s_shade.image_wifi = lv_image_create(box);
    lv_obj_remove_style_all(s_shade.image_wifi);
    lv_obj_set_size(s_shade.image_wifi, SHADE_WIFI_ICON_SZ, SHADE_WIFI_ICON_SZ);
    lv_obj_center(s_shade.image_wifi);
    lv_obj_clear_flag(s_shade.image_wifi, LV_OBJ_FLAG_CLICKABLE);
    s_shade.png_ok = (gui_image_set_src(s_shade.image_wifi, SHADE_WIFI_ICON) == LV_RESULT_OK);
    if (!s_shade.png_ok) {
        lv_obj_add_flag(s_shade.image_wifi, LV_OBJ_FLAG_HIDDEN);
        s_shade.label_wifi_symbol = lv_label_create(box);
        lv_label_set_text(s_shade.label_wifi_symbol, LV_SYMBOL_WIFI);
        lv_obj_set_style_text_font(s_shade.label_wifi_symbol, &lv_font_montserrat_28, 0);
        lv_obj_set_style_text_color(s_shade.label_wifi_symbol, lv_color_hex(0xffffff), 0);
        lv_obj_center(s_shade.label_wifi_symbol);
        lv_obj_clear_flag(s_shade.label_wifi_symbol, LV_OBJ_FLAG_CLICKABLE);
        log_warn("shade: %s missing, use LV_SYMBOL_WIFI", SHADE_WIFI_ICON);
    }

    s_shade.dot = lv_obj_create(s_shade.btn_wifi);
    lv_obj_remove_style_all(s_shade.dot);
    lv_obj_set_size(s_shade.dot, 8, 8);
    lv_obj_set_pos(s_shade.dot, 70, 6);
    lv_obj_set_style_radius(s_shade.dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_shade.dot, lv_color_hex(SHADE_COLOR_ACCENT), 0);
    lv_obj_set_style_bg_opa(s_shade.dot, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_shade.dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_shade.dot, LV_OBJ_FLAG_HIDDEN);

    label = lv_label_create(s_shade.btn_wifi);
    lv_obj_remove_style_all(label);
    lv_obj_set_size(label, 100, 16);
    lv_obj_set_pos(label, 0, SHADE_TILE_BOX_OFF_Y + SHADE_TILE_BOX_SZ + 2);
    lv_obj_set_style_text_font(label, shade_font(14), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label, "Wi-Fi");
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    s_shade.label_wifi = label;
}

int wearable_shade_create(lv_obj_t *parent)
{
    lv_obj_t *label;
    lv_obj_t *line;
    lv_obj_t *pill;
    int32_t pill_w = 60;
    int32_t pill_h = 4;
    int r;
    int c;

    if (!parent) {
        log_error("shade create: null parent");
        return -1;
    }

    memset(&s_shade, 0, sizeof(s_shade));
    s_shade_parent = parent;

    s_shade.root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_shade.root);
    lv_obj_set_size(s_shade.root, SHADE_W, SHADE_H);
    lv_obj_set_pos(s_shade.root, 0, -SHADE_H);
    lv_obj_set_style_bg_color(s_shade.root, lv_color_hex(SHADE_COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(s_shade.root, LV_OPA_COVER, 0);
    /* Opaque + clickable: swallow taps so the tileview below never sees them. */
    lv_obj_add_flag(s_shade.root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_shade.root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_shade.root, shade_on_delete_cb, LV_EVENT_DELETE, NULL);

    label = lv_label_create(s_shade.root);
    lv_obj_remove_style_all(label);
    lv_obj_set_size(label, SHADE_W - 24, 24);
    lv_obj_set_pos(label, 12, 8);
    lv_obj_set_style_text_font(label, shade_font(16), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(SHADE_COLOR_TEXT), 0);
    lv_label_set_text(label, "");
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    s_shade.label_date = label;

    line = lv_obj_create(s_shade.root);
    lv_obj_remove_style_all(line);
    lv_obj_set_size(line, SHADE_W - 24, 1);
    lv_obj_set_pos(line, 12, SHADE_TOP_BAR_H);
    lv_obj_set_style_bg_color(line, lv_color_hex(SHADE_COLOR_LINE), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    lv_obj_clear_flag(line, LV_OBJ_FLAG_CLICKABLE);

    for (r = 0; r < 2; r++) {
        for (c = 0; c < 2; c++) {
            if (r == 0 && c == 0) {
                shade_build_wifi_button(s_shade.root);
            } else {
                shade_slot_box(s_shade.root,
                               shade_slot_x[c] + SHADE_TILE_BOX_OFF_X,
                               shade_slot_y[r] + SHADE_TILE_BOX_OFF_Y);
            }
        }
    }

    pill = lv_obj_create(s_shade.root);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, pill_w, pill_h);
    lv_obj_set_pos(pill, (SHADE_W - pill_w) / 2, SHADE_H - 6);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_30, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE);

    shade_enable_event_bubble(s_shade.root);
    shade_update_date();
    wearable_shade_refresh();
    log_info("shade created (wifi png %s)", s_shade.png_ok ? "ok" : "fallback");
    return 0;
}

static void shade_update_date(void)
{
    time_t rawtime;
    struct tm *timeinfo;
    /* Short weekday for the date top bar. */
    static const char *weekdays[] = {
        "\u5468\u65e5", /* Sunday */
        "\u5468\u4e00", /* Monday */
        "\u5468\u4e8c", /* Tuesday */
        "\u5468\u4e09", /* Wednesday */
        "\u5468\u56db", /* Thursday */
        "\u5468\u4e94", /* Friday */
        "\u5468\u516d", /* Saturday */
    };

    if (!s_shade.label_date) {
        return;
    }

    rawtime = time(NULL);
    timeinfo = localtime(&rawtime);
    if (!timeinfo) {
        lv_label_set_text(s_shade.label_date, "");
        return;
    }
    lv_label_set_text_fmt(s_shade.label_date, "%d\u6708%d\u65e5 %s",
                          timeinfo->tm_mon + 1, timeinfo->tm_mday,
                          weekdays[timeinfo->tm_wday]);
}

#if CONFIG_NETWORK_SUPPORTED
/* Same rule as the clock indicator: valid IP wins, station state is the fallback. */
static int shade_probe_connected(void)
{
    network_t *network = (network_t *)app_main_get_network();
    network_wifi_station_state_e state;
    char ip[64];

    if (!network || !network->wifi || !network->wifi->station) {
        return 0;
    }

    ip[0] = '\0';
    if (network->wifi->station->get_ip_address(ip, sizeof(ip)) == NETWORK_OK &&
        ip[0] != '\0' && strcmp(ip, "0.0.0.0") != 0) {
        return 1;
    }
    if (network->wifi->station->get_state(&state) == NETWORK_OK &&
        state == NETWORK_WIFI_STATION_STATE_CONNECTED) {
        return 1;
    }
    return 0;
}
#else
static int shade_probe_connected(void)
{
    return 0;
}
#endif

void wearable_shade_refresh(void)
{
    int connected = shade_probe_connected();

    if (!s_shade.root) {
        return;
    }
    s_shade.connected = connected;

    if (s_shade.png_ok && s_shade.image_wifi) {
        const char *src = connected ? SHADE_WIFI_ICON_ON : SHADE_WIFI_ICON;

        if (gui_image_set_src(s_shade.image_wifi, src) != LV_RESULT_OK) {
            (void)gui_image_set_src(s_shade.image_wifi, SHADE_WIFI_ICON);
        }
    }
    if (s_shade.label_wifi_symbol) {
        lv_obj_set_style_text_color(s_shade.label_wifi_symbol,
                                    lv_color_hex(connected ? SHADE_COLOR_ACCENT : 0xffffff), 0);
    }
    if (s_shade.label_wifi) {
        lv_obj_set_style_text_color(s_shade.label_wifi,
                                    lv_color_hex(connected ? SHADE_COLOR_ACCENT : 0xffffff), 0);
    }
    if (s_shade.dot) {
        if (connected) {
            lv_obj_remove_flag(s_shade.dot, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_shade.dot, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void shade_anim_y_cb(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, v);
}

static void shade_close_anim_ready_cb(lv_anim_t *a)
{
    lv_obj_t *root = (lv_obj_t *)a->var;

    if (root) {
        lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);
    }
}

/**
 * @brief Animate the panel from its current Y to target. Duration scales with
 *        the remaining travel (full_ms for the full 240px) so partial states
 *        settle quickly, clamped to SHADE_ANIM_MIN_MS.
 */
static void shade_slide_to(int32_t target, uint32_t full_ms, int hide_on_ready)
{
    lv_anim_t anim;
    int32_t cur = lv_obj_get_y(s_shade.root);
    uint32_t dur = (uint32_t)((uint32_t)full_ms * (uint32_t)abs((int)(target - cur)) /
                              SHADE_H);

    if (dur < SHADE_ANIM_MIN_MS) {
        dur = SHADE_ANIM_MIN_MS;
    }
    lv_anim_delete(s_shade.root, shade_anim_y_cb);
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, s_shade.root);
    lv_anim_set_exec_cb(&anim, shade_anim_y_cb);
    lv_anim_set_values(&anim, cur, target);
    lv_anim_set_time(&anim, dur);
    /* Opening decelerates into place; closing accelerates away. */
    lv_anim_set_path_cb(&anim, target == 0 ? lv_anim_path_ease_out
                                           : lv_anim_path_ease_in);
    if (hide_on_ready) {
        lv_anim_set_ready_cb(&anim, shade_close_anim_ready_cb);
    }
    lv_anim_start(&anim);
}

void wearable_shade_open(void)
{
    if (!s_shade.root || s_shade_open) {
        return;
    }

    shade_update_date();
    wearable_shade_refresh();

    lv_obj_clear_flag(s_shade.root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_shade.root);
    /* From current Y (a cancelled state may have left it partially revealed);
     * -SHADE_H only when coming from fully hidden. */
    shade_slide_to(0, SHADE_ANIM_OPEN_MS, 0);

    s_shade_open = 1;
    log_info("shade open");
}

void wearable_shade_close(void)
{
    if (!s_shade.root || !s_shade_open) {
        return;
    }

    s_shade_open = 0;
    shade_slide_to(-SHADE_H, SHADE_ANIM_CLOSE_MS, 1);
    log_info("shade close");
}

int wearable_shade_is_open(void)
{
    return s_shade_open;
}

int wearable_shade_on_gesture(gui_shell_gesture_t gesture)
{
    if (gesture == GUI_SHELL_GESTURE_SWIPE_UP) {
        wearable_shade_close();
    }
    /* Left/right flips and taps must not reach the tileview below. */
    return 1;
}

static void shade_wifi_click_cb(lv_event_t *e)
{
    (void)e;

    /* RELEASED bubbles before the swipe is emitted; drop drag-ended clicks. */
    if (wearable_input_swipe_active()) {
        log_debug("shade: wifi click suppressed (swipe)");
        return;
    }
    if (wearable_wifi_provision_is_open()) {
        /* Re-opening while connecting cancels that attempt and returns to
         * the scan page; other states are idempotent. */
        (void)wearable_wifi_provision_open(s_shade_parent);
        return;
    }
    if (wearable_wifi_provision_open(s_shade_parent) != 0) {
        log_warn("shade: provisioning open failed");
    }
}

static void shade_on_delete_cb(lv_event_t *e)
{
    (void)e;
    memset(&s_shade, 0, sizeof(s_shade));
    s_shade_open = 0;
    s_shade_parent = NULL;
}
