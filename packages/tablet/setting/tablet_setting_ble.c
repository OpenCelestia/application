// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/packages/tablet.
 *
 * Settings > Bluetooth diagnostics. Verifies the unified BLE chain from the
 * application layer only: net->ble->get_stack/get_transport (config),
 * init/start + is_ready (HCI gate prepared by HAL ble_hw — the page never
 * touches the vendor transport), current_role (radio owner). Advertising is
 * deliberately NOT done in-process: a NimBLE host needs the vendor HCI
 * transport and belongs to the owning app
 * (see docs/architecture/ble_unified_nimble_bluez.md §6).
 */
#define LOG_TAG "TABLET_SETTING_BLE"

#include "config.h" /* CONFIG_FW_NETWORK_WIFI (project) */

#ifdef CONFIG_FW_NETWORK_WIFI

#include "tablet_setting_ble.h"
#include "tablet_setting.h"
#include "tablet_font.h"
#include "app_main.h"
#include "network.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>

#define log_info_app log_info
#define log_warn_app log_warn

typedef struct {
    lv_obj_t *win;          /* card holding the whole page */
    lv_obj_t *lb_cfg;       /* stack / transport combined */
    lv_obj_t *lb_mac;       /* BLE device address as seen over the air */
    lv_obj_t *lb_adv;       /* advertiser state + advertised name */
    lv_obj_t *lb_ready;     /* HCI ready + owning role combined */
    lv_obj_t *lb_last_op;
    lv_obj_t *btn_start;
    lv_obj_t *btn_stop;
} ble_diag_ctrl_t;

static ble_diag_ctrl_t s_ble;
static network_t *s_ble_network;
static lv_timer_t *s_ble_poll_timer;
static int s_ble_started_here; /* this page called start; stop on leave */

static const char *stack_str(ble_stack_type_e s)
{
    switch (s) {
    case BLE_STACK_NIMBLE: return "nimble";
    case BLE_STACK_BLUEZ:  return "bluez";
    default:               return "none";
    }
}

static const char *transport_str(ble_transport_type_e t)
{
    switch (t) {
    case BLE_TRANSPORT_ATBM_BLE:        return "atbm_ble";
    case BLE_TRANSPORT_ATBM_BLE_LEGACY: return "atbm_ble_legacy";
    case BLE_TRANSPORT_HCI_KERNEL:      return "hci_kernel";
    default:                            return "none";
    }
}

static const char *role_str(ble_role_e r)
{
    switch (r) {
    case BLE_ROLE_HOGP:  return "hogp";
    case BLE_ROLE_PROV:  return "prov";
    case BLE_ROLE_MIJIA: return "mijia";
    case BLE_ROLE_MUSE:  return "muse";
    case BLE_ROLE_CUSTOM: return "custom";
    default:             return "-";
    }
}

static void set_value_label(lv_obj_t *lb, const char *txt, lv_color_t color)
{
    if (!lb || !lv_obj_is_valid(lb))
        return;
    lv_label_set_text(lb, txt);
    lv_obj_set_style_text_color(lb, color, 0);
}

static void set_last_op(const char *op, int ret)
{
    char buf[48];
    snprintf(buf, sizeof(buf), "%s ret=%d", op, ret);
    set_value_label(s_ble.lb_last_op, buf,
                    ret == 0 ? lv_color_hex(SETTING_ACCENT_OK) : lv_color_hex(SETTING_ERR));
}

/* ---- bleadv advertiser process (launched by this page, owned by this page) ---- */

#define BLEADV_PROC_NAME "bleadv"
#define BLEADV_STOP_FILE "/tmp/bleadv_stop"
#define BLEADV_LOG_FILE  "/tmp/bleadv.log"

static int bleadv_running(void)
{
    DIR *d;
    struct dirent *e;
    int found = 0;

    d = opendir("/proc");
    if (!d)
        return 0;
    while (!found && (e = readdir(d)) != NULL) {
        char path[64];
        char comm[32];
        FILE *fp;
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
        fp = fopen(path, "r");
        if (!fp)
            continue;
        if (fgets(comm, sizeof(comm), fp) &&
            strncmp(comm, BLEADV_PROC_NAME "\n", sizeof(BLEADV_PROC_NAME "\n")) == 0)
            found = 1;
        fclose(fp);
    }
    closedir(d);
    return found;
}

/* Latest advertised name from the bleadv log ("advertising as 'Nova-XXXX'"). */
static void bleadv_adv_name(char *out, size_t n)
{
    FILE *fp;
    char line[128];
    const char tag[] = "advertising as '";

    out[0] = '\0';
    fp = fopen(BLEADV_LOG_FILE, "r");
    if (!fp)
        return;
    while (fgets(line, sizeof(line), fp)) {
        const char *hit = strstr(line, tag);
        if (hit) {
            const char *s = hit + sizeof(tag) - 1;
            const char *q = strchr(s, '\'');
            size_t len = q ? (size_t)(q - s) : strlen(s);
            if (len >= n)
                len = n - 1;
            memcpy(out, s, len);
            out[len] = '\0';
        }
    }
    fclose(fp);
}

static void bleadv_launch(void)
{
    static const char *paths[] = {
        "/usr/apps/setting/bleadv",
        "/mnt/install/apps/setting/bleadv",
    };
    char cmd[192];
    size_t i;

    for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        if (access(paths[i], X_OK) == 0) {
            snprintf(cmd, sizeof(cmd),
                     "rm -f %s %s; %s >%s 2>&1 &",
                     BLEADV_STOP_FILE, BLEADV_LOG_FILE,
                     paths[i], BLEADV_LOG_FILE);
            system(cmd);
            log_info_app("[BLE_DIAG] bleadv launched: %s", paths[i]);
            return;
        }
    }
    log_warn_app("[BLE_DIAG] bleadv binary not found (usr/apps or /mnt/install)");
}

static void bleadv_stop(void)
{
    /* Graceful stop file first (bleadv also catches SIGTERM, so even this
     * backstop takes the clean path: adv disable in host context, coexist
     * stop, channel close). Only a hung process reaches the -9 at 5s. */
    system("touch /tmp/bleadv_stop 2>/dev/null; (sleep 5; killall -9 bleadv 2>/dev/null) &");
}

/* WiFi-side MAC of the combo, retried every poll tick until it resolves —
 * the first read at page-create can run before the WiFi HAL is ready. On the
 * ATBM combo the BLE public address is controller-sourced and matches this
 * MAC (byte order differs: name tail "Nova-16BE" == MAC ending ":BE:16"). */
static int s_mac_resolved;

static void ble_mac_refresh(network_t *net)
{
    char mac[18] = {0};
    int ret;

    if (s_mac_resolved || !net || !net->wifi || !net->wifi->get_mac)
        return;

    ret = net->wifi->get_mac(mac);
    if (ret == 0 && mac[0]) {
        set_value_label(s_ble.lb_mac, mac, lv_color_hex(SETTING_TEXT_SEC));
        s_mac_resolved = 1;
    } else {
        static int s_mac_fail_logged;
        if (!s_mac_fail_logged) {
            log_warn_app("[BLE_DIAG] wifi get_mac ret=%d, will retry", ret);
            s_mac_fail_logged = 1;
        }
        set_value_label(s_ble.lb_mac, "-", lv_color_hex(SETTING_TEXT_DIM));
    }
}

static void ble_status_refresh(void)
{
    network_t *net = s_ble_network;
    char line[64];
    int ready = 0;
    ble_role_e role = BLE_ROLE_NONE;

    if (!net)
        return;

    if (net->ble) {
        if (net->ble->is_ready && net->ble->is_ready(&ready) == 0) {
            if (net->ble->current_role)
                (void)net->ble->current_role(&role);
            snprintf(line, sizeof(line), "%s (%s)",
                     ready ? lan("Ready") : lan("Not ready"),
                     role == BLE_ROLE_NONE ? lan("Idle") : role_str(role));
            set_value_label(s_ble.lb_ready, line,
                            ready ? lv_color_hex(SETTING_ACCENT_OK) : lv_color_hex(SETTING_TEXT_DIM));
        }
    }

    /* Advertiser state + the name a phone should find (from bleadv's log). */
    if (bleadv_running()) {
        char name[32];

        bleadv_adv_name(name, sizeof(name));
        if (name[0])
            snprintf(line, sizeof(line), "%s (%s)", name, lan("Advertising"));
        else
            snprintf(line, sizeof(line), "%s", lan("Advertising"));
        set_value_label(s_ble.lb_adv, line, lv_color_hex(SETTING_ACCENT_OK));
    } else {
        set_value_label(s_ble.lb_adv, lan("Adv off"), lv_color_hex(SETTING_TEXT_DIM));
    }

    ble_mac_refresh(net);
}

static void ble_poll_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    ble_status_refresh();
}

static void ble_btn_start_cb(lv_event_t *e)
{
    network_t *net = s_ble_network;
    int ret;

    (void)e;
    if (!net || !net->ble) {
        set_last_op("ops", -1);
        return;
    }

    ret = net->ble->init ? net->ble->init() : -1;
    log_info_app("[BLE_DIAG] init ret=%d", ret);
    if (ret != 0) {
        set_last_op("init", ret);
        return;
    }

    ret = net->ble->start ? net->ble->start() : -1;
    log_info_app("[BLE_DIAG] start ret=%d", ret);
    set_last_op("start", ret);
    if (ret == 0) {
        int ready = 0;

        s_ble_started_here = 1;
        /* HCI gate up: launch the advertiser so nRF Connect can find us. */
        if (net->ble->is_ready && net->ble->is_ready(&ready) == 0 && ready) {
            bleadv_launch();
        } else {
            log_warn_app("[BLE_DIAG] HCI not ready, advertiser not started");
        }
    }
    ble_status_refresh();
}

static void ble_btn_stop_cb(lv_event_t *e)
{
    network_t *net = s_ble_network;
    int ret;

    (void)e;
    if (!net || !net->ble)
        return;

    bleadv_stop();
    ret = net->ble->stop ? net->ble->stop() : -1;
    log_info_app("[BLE_DIAG] stop ret=%d", ret);
    s_ble_started_here = 0;
    set_last_op("stop", ret);
    ble_status_refresh();
}

static lv_obj_t *ble_add_row(lv_obj_t *card, char *title, lv_obj_t **value_out)
{
    lv_obj_t *row = lv_obj_create(card);
    lv_obj_t *lb_title;
    lv_obj_t *lb_value;
    lv_font_t *f = tablet_font_get_freetype_font(20);

    if (!row)
        return NULL;
    lv_obj_set_size(row, lv_pct(100), GUI_SCALE(40));
    lv_obj_set_style_bg_color(row, lv_color_hex(SETTING_CARD_ITEM), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, GUI_SCALE(12), 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_hor(row, GUI_SCALE(14), 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lb_title = lv_label_create(row);
    if (lb_title) {
        lv_label_set_text(lb_title, lan(title));
        lv_obj_set_style_text_color(lb_title, lv_color_hex(SETTING_TEXT), 0);
        if (f)
            lv_obj_set_style_text_font(lb_title, f, 0);
        lv_obj_align(lb_title, LV_ALIGN_LEFT_MID, 0, 0);
    }

    lb_value = lv_label_create(row);
    if (lb_value) {
        lv_obj_set_style_text_color(lb_value, lv_color_hex(SETTING_TEXT_SEC), 0);
        if (f)
            lv_obj_set_style_text_font(lb_value, f, 0);
        lv_obj_align(lb_value, LV_ALIGN_RIGHT_MID, 0, 0);
    }
    if (value_out)
        *value_out = lb_value;
    return row;
}

static lv_obj_t *ble_add_button(lv_obj_t *row, char *text, lv_color_t bg,
                                lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_btn_create(row);
    lv_obj_t *lb;
    lv_font_t *f = tablet_font_get_freetype_font(20);

    if (!btn)
        return NULL;
    lv_obj_set_size(btn, GUI_SCALE(120), GUI_SCALE(40));
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, GUI_SCALE(10), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_align(btn, LV_ALIGN_RIGHT_MID, 0, 0);
    if (f)
        lv_obj_set_style_text_font(btn, f, 0);
    lv_obj_set_style_text_color(btn, lv_color_hex(0xFFFFFF), 0);

    lb = lv_label_create(btn);
    if (lb) {
        lv_label_set_text(lb, lan(text));
        lv_obj_center(lb);
    }
    if (cb)
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

static void ble_diag_fill_static(void)
{
    network_t *net = s_ble_network;
    ble_stack_type_e stack = BLE_STACK_NONE;
    ble_transport_type_e transport = BLE_TRANSPORT_NONE;
    char line[48];

    if (!net || !net->ble) {
        set_value_label(s_ble.lb_cfg, lan("BLE ops unavailable"), lv_color_hex(SETTING_ERR));
        return;
    }

    if (net->ble->get_stack && net->ble->get_stack(&stack) == 0 &&
        net->ble->get_transport && net->ble->get_transport(&transport) == 0) {
        snprintf(line, sizeof(line), "%s / %s", stack_str(stack), transport_str(transport));
        set_value_label(s_ble.lb_cfg, line,
                        stack == BLE_STACK_NONE ? lv_color_hex(SETTING_TEXT_DIM)
                                                : lv_color_hex(SETTING_TEXT_SEC));
    }
}

lv_result_t tablet_setting_ble_create(lv_obj_t *parent)
{
    lv_obj_t *card;

    log_info_app("in: parent=%p", (void *)parent);
    if (!parent)
        return LV_RESULT_INVALID;

    memset(&s_ble, 0, sizeof(s_ble));
    s_ble_network = (network_t *)app_main_get_network();

    card = lv_obj_create(parent);
    if (!card)
        return LV_RESULT_INVALID;
    s_ble.win = card;
    /* Bounded to the tab content and scrollable: with seven rows the content
     * can exceed the pane height on smaller panels. */
    lv_obj_set_size(card, lv_pct(92), lv_pct(78));
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, GUI_SCALE(10));
    lv_obj_set_style_bg_color(card, lv_color_hex(SETTING_CARD_BG), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, GUI_SCALE(14), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(SETTING_BORDER), 0);
    lv_obj_set_style_border_opa(card, SETTING_CARD_BORDER_OPA, 0);
    lv_obj_set_style_shadow_width(card, GUI_SCALE(12), 0);
    lv_obj_set_style_shadow_color(card, lv_color_hex(0x000000), 0);
    lv_obj_set_style_shadow_opa(card, LV_OPA_40, 0);
    lv_obj_set_style_pad_all(card, GUI_SCALE(12), 0);
    lv_obj_set_style_pad_row(card, GUI_SCALE(8), 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(card, LV_DIR_VER);

    ble_add_row(card, "BLE", &s_ble.lb_cfg);
    ble_add_row(card, "BLE MAC", &s_ble.lb_mac);
    ble_add_row(card, "BLE adv", &s_ble.lb_adv);
    ble_add_row(card, "BLE controller", &s_ble.lb_ready);
    ble_add_row(card, "Last op", &s_ble.lb_last_op);

    {
        lv_obj_t *btn_row = lv_obj_create(card);
        if (btn_row) {
            lv_obj_set_size(btn_row, lv_pct(100), GUI_SCALE(48));
            lv_obj_set_style_bg_opa(btn_row, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(btn_row, 0, 0);
            lv_obj_set_style_pad_all(btn_row, 0, 0);
            lv_obj_remove_flag(btn_row, LV_OBJ_FLAG_SCROLLABLE);
            s_ble.btn_start = ble_add_button(btn_row, "BLE start",
                                             lv_color_hex(SETTING_ACCENT_DEEP), ble_btn_start_cb);
            s_ble.btn_stop = ble_add_button(btn_row, "BLE stop",
                                            lv_color_hex(SETTING_BORDER), ble_btn_stop_cb);
            if (s_ble.btn_stop)
                lv_obj_align(s_ble.btn_stop, LV_ALIGN_RIGHT_MID, -GUI_SCALE(10), 0);
            if (s_ble.btn_start)
                lv_obj_align(s_ble.btn_start, LV_ALIGN_RIGHT_MID, -GUI_SCALE(150), 0);
        }
    }

    {
        lv_obj_t *hint = lv_label_create(card);
        if (hint) {
            lv_font_t *hf = tablet_font_get_freetype_font(18);
            lv_label_set_text(hint, lan("nRF search hint"));
            lv_obj_set_style_text_color(hint, lv_color_hex(SETTING_TEXT_DIM), 0);
            if (hf)
                lv_obj_set_style_text_font(hint, hf, 0);
            lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(hint, lv_pct(100));
        }
    }

    ble_diag_fill_static();
    ble_status_refresh();

    if (!s_ble_poll_timer)
        s_ble_poll_timer = lv_timer_create(ble_poll_timer_cb, 500, NULL);

    log_info_app("out: ");
    return LV_RESULT_OK;
}

lv_result_t tablet_setting_ble_close(void)
{
    network_t *net = s_ble_network;

    log_info_app("in: ");
    if (s_ble_poll_timer) {
        lv_timer_delete(s_ble_poll_timer);
        s_ble_poll_timer = NULL;
    }

    /* Mirror the emu pair page: if this page started the controller, stop it
     * on leave so the radio is free for other hosts. Our bleadv process is
     * stopped first (it owns the HCI channel), then HAL stop. */
    if (s_ble_started_here && net && net->ble) {
        bleadv_stop();
        if (net->ble->stop) {
            int ret = net->ble->stop();
            log_info_app("[BLE_DIAG] auto stop on leave ret=%d", ret);
        }
    }
    s_ble_started_here = 0;

    if (s_ble.win && lv_obj_is_valid(s_ble.win))
        lv_obj_delete(s_ble.win);
    memset(&s_ble, 0, sizeof(s_ble));
    s_ble_network = NULL;
    log_info_app("out: ");
    return LV_RESULT_OK;
}

#else
/* Stubs when CONFIG_FW_NETWORK_WIFI is not defined so linker has both symbols */
#include "tablet_setting_ble.h"
lv_result_t tablet_setting_ble_create(lv_obj_t *parent)
{
    (void)parent;
    return LV_RESULT_OK;
}
lv_result_t tablet_setting_ble_close(void)
{
    return LV_RESULT_OK;
}
#endif /* CONFIG_FW_NETWORK_WIFI */
