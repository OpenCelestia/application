// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/packages/tablet.
 *
 * bleadv - conventional NimBLE advertiser for the Settings > Bluetooth
 * diagnostics page. Makes the product discoverable by name in nRF Connect:
 * syncs the host over the ATBM6162 combo HCI ioctl channel (ble_hci_hif.c),
 * derives "Nova-XXXX" from the controller address, advertises general
 * discoverable with the complete name, and re-advertises after disconnects.
 *
 * Launched in background by tablet_setting_ble.c after net->ble->start; quit
 * via /tmp/bleadv_stop (the page killall's the process as a backstop). Logs
 * to /tmp/bleadv.log so the page can show the advertised name.
 */
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>

#include "syscfg/syscfg.h"
#include "nimble/nimble_port.h"
#include "ble_hci_ram.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "ble_hci_ioctl.h"

extern void nimble_port_init(void);
extern void nimble_port_atbmos_init(void (*host_task_fn)(void));
extern void nimble_port_release(void);

static uint8_t own_addr_type;
static char dev_name[32] = "Nova-BLE";

/* Set by SIGTERM/SIGINT (killall backstop) or by the stop file; the main loop
 * then stops advertising from host context before tearing down. */
static volatile sig_atomic_t s_quit;
static struct ble_npl_event s_adv_stop_ev;

static void on_quit_signal(int sig)
{
    (void)sig;
    s_quit = 1;
}

/* Runs on the host thread (the fork's event loop dispatches posted events).
 * The controller keeps advertising on its own once started with
 * BLE_HS_FOREVER — a host that dies without this call leaves the product
 * visible in nRF Connect even after "stop". */
static void adv_stop_ev_cb(struct ble_npl_event *ev)
{
    (void)ev;
    if (ble_gap_adv_active()) {
        ble_gap_adv_stop();
        printf("[bleadv] adv stopped\n");
    }
}

static void adv_start(void);

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        printf("[bleadv] connect status=%d\n", event->connect.status);
        if (event->connect.status)
            adv_start(); /* connect failed: resume advertising */
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        printf("[bleadv] disconnect reason=%d, re-advertise\n",
               event->disconnect.reason);
        adv_start();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        adv_start();
        break;
    default:
        break;
    }

    return 0;
}

static void adv_start(void)
{
    struct ble_hs_adv_fields fields;
    struct ble_gap_adv_params advp;
    int rc;

    if (ble_gap_adv_active())
        return;

    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    fields.name = (const uint8_t *)dev_name;
    fields.name_len = strlen(dev_name);
    fields.name_is_complete = 1;
    rc = ble_gap_adv_set_fields(&fields);
    if (rc) {
        printf("[bleadv] adv_set_fields rc=%d\n", rc);
        return;
    }

    memset(&advp, 0, sizeof(advp));
    advp.conn_mode = BLE_GAP_CONN_MODE_UND;
    advp.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &advp,
                           gap_event_cb, NULL);
    if (rc) {
        printf("[bleadv] adv_start rc=%d\n", rc);
    } else {
        printf("[bleadv] advertising as '%s'\n", dev_name);
    }
}

static void on_sync(void)
{
    uint8_t addr[6] = {0};
    int rc;

    rc = ble_hs_util_ensure_addr(0);
    if (rc) {
        printf("[bleadv] ensure_addr rc=%d\n", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc) {
        printf("[bleadv] infer_auto rc=%d\n", rc);
        return;
    }
    ble_hs_id_copy_addr(own_addr_type, addr, NULL);

    /* Name carries the controller address tail so several units are told
     * apart in nRF Connect. */
    snprintf(dev_name, sizeof(dev_name), "Nova-%02X%02X", addr[0], addr[1]);
    ble_svc_gap_device_name_set(dev_name);
    printf("[bleadv] sync ok addr=%02x:%02x:%02x:%02x:%02x:%02x name=%s\n",
           addr[5], addr[4], addr[3], addr[2], addr[1], addr[0], dev_name);

    adv_start();
}

static void host_task(void *param)
{
    (void)param;

    /* The fork's nimble_port_init() only brings up the host core and the ram
     * store/transport — the GAP and GATT services are NOT registered there
     * (upstream they come from Mynewt sysinit). Register them explicitly or
     * phones fail service discovery right after connecting (timeout). */
    ble_svc_gap_init();
    ble_svc_gatt_init();

    ble_hs_cfg.sync_cb = on_sync;
    ble_svc_gap_device_name_set(dev_name);

    nimble_port_run(); /* returns when nimble_port_release() is called */
}

/* Same teardown order as the emu host: stop the channel, then unwind the
 * porting/host allocations. nimble_port_release comes from nimble_port.h;
 * ble_gap_free/ble_hs_hci_free/ble_hs_free from the host headers. Only the
 * ATBM-specific porting hook lacks a public header. */
extern void nimble_port_atbmos_free(void);

static void host_release(void)
{
    nimble_port_atbmos_free();
    nimble_port_release();
    ble_gap_free();
    ble_hs_hci_free();
    ble_hs_free();
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    printf("[bleadv] start\n");

    signal(SIGTERM, on_quit_signal);
    signal(SIGINT, on_quit_signal);

    nimble_port_init();
    nimble_port_atbmos_init(host_task);

    hif_ioctl_init();
    ble_hs_sched_start();

    /* Run until the settings page touches the stop file (or a signal arrives,
     * which takes the same graceful path instead of skipping teardown). */
    while (!s_quit && access("/tmp/bleadv_stop", F_OK) != 0)
        usleep(200000);

    /* Stop advertising in host context before the channel goes away. */
    ble_npl_event_init(&s_adv_stop_ev, adv_stop_ev_cb, NULL);
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_adv_stop_ev);
    usleep(200000);

    (void)atbm_ble_exit();
    host_release();
    remove("/tmp/bleadv_stop");
    printf("[bleadv] stopped\n");

    return 0;
}
