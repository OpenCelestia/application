// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/packages/tablet.
 *
 * Stella LVGL entry: display init, main loop, and demo launcher.
 */
/*********************
 *      INCLUDES
 *********************/
#include "tablet_gui.h"

#include "config.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

#include "lv_port.h"

#include "tablet_font.h"
#include "tablet_home.h"

#define LOG_TAG "TABLET_GUI"
#include "log.h"

#include "hardware.h"
#include "system_thread.h"

#include "soc_platform.h"
#include "bitmap.h"

#include <pthread.h>

#include "app_globle_config.h"

#include "tablet_common.h"
#define GUI_THREAD_STACK_SIZE       (256 * 1024)
/* Max sleep between lv_timer_handler() calls, in ms. Stay responsive to
 * input and short camera-preview timers without a 1 ms idle poll. */
#define GUI_SLEEP_MAX_MS            5u
static volatile int s_gui_thread_running = 0;
static pthread_t s_gui_thread_id = (pthread_t)0;
static int s_gui_thread_created = 0;
static int s_lv_opened = 0;

/* GUI yield hook. A fullscreen app sets it when it starts and clears it
 * on exit. While set, this loop does not call lv_timer_handler, so desktop
 * rendering, timers, and incoming-call checks freeze and the app owns fb,
 * IPU, and AO. When the hook returns, LVGL resumes. The app invalidates
 * the screen once. Set and clear happen on the GUI thread, same as this
 * loop, so no lock is required. */
static int (*s_gui_yield_hook)(void) = NULL;

void app_gui_set_yield_hook(int (*hook)(void))
{
    s_gui_yield_hook = hook;
}


/*********************
 *      DEFINES
 *********************/

/**********************
 *      TYPEDEFS
 **********************/

/**********************
 *  EXTERN PROTOTYPES
 **********************/
/**********************
 *  STATIC PROTOTYPES
 **********************/

/**********************
 *  STATIC VARIABLES
 **********************/


/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/
void *gui_thread(void *argv)
{
    (void)argv;
    (void)thread_set_current_name("GuiThread");
    /* LVGL init */
    lv_init();

    lv_port_init();

    /* Initialize font */
    tablet_font_init();

    // main of gui
    tablet_home();

    while (s_gui_thread_running)
    {
        if (s_gui_yield_hook) {
            /* Yield: run the fullscreen app frame loop, then resume LVGL. */
            (void)s_gui_yield_hook();
            continue;
        }
        /* LVGL 9.3 lv_timer_handler() returns milliseconds until the next
         * timer (0xFFFFFFFF when there is none). Sleep that long, capped at
         * 5 ms, instead of a fixed usleep(1000). Idle GuiThread CPU drops
         * the same way as wearable_gui.c. */
        uint32_t sleep_ms = lv_timer_handler();
        if (sleep_ms > GUI_SLEEP_MAX_MS)
            sleep_ms = GUI_SLEEP_MAX_MS;
        if (sleep_ms > 0)
            usleep((useconds_t)sleep_ms * 1000u);
    }

#ifdef CONFIG_APP_TABLET_LV_DEMO_STORAGE
    msgbox_hold_restart_frame_if_needed();
#endif /* CONFIG_APP_TABLET_LV_DEMO_STORAGE */

    lv_port_deinit();
    lv_deinit();

    return NULL;
}


int app_lv_open(const char* cfg_path)
{
    if (s_lv_opened) {
        return 0;
    }
    if (cfg_path == NULL)
    {
        return -1;
    }

    g_app_lv_data = (struct app_lv_data *)malloc(sizeof(struct app_lv_data));
    if (g_app_lv_data == NULL)
    {
        log_error("malloc app_lv_data failed\n");
        return -1;
    }

    {
        size_t cfg_len = sizeof(g_app_lv_data->cfg_path);
        strncpy(g_app_lv_data->cfg_path, cfg_path, cfg_len - 1);
        g_app_lv_data->cfg_path[cfg_len - 1] = '\0';
    }
    app_lv_read_config();

    bitmap_init();
#if 1
    int core = 1;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core, &cpuset);
#endif
    /* Create gui thread */
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0)
    {
        pthread_attr_setstacksize(&attr, GUI_THREAD_STACK_SIZE);
    }

    pthread_t GuiThreadId;
    s_gui_thread_running = 1;
    int err = pthread_create(&GuiThreadId, &attr, gui_thread, NULL);
    if (err < 0)
    {
        log_error("failed to create gui thread\n");
        s_gui_thread_running = 0;
        free(g_app_lv_data);
        g_app_lv_data = NULL;
        return -1;
    }
    s_gui_thread_id = GuiThreadId;
    s_gui_thread_created = 1;
    s_lv_opened = 1;

    /* Set thread CPU affinity */
    pthread_setaffinity_np(GuiThreadId, sizeof(cpu_set_t), &cpuset);

    return 0;
}

void app_lv_stop_gui_loop(void)
{
    s_gui_thread_running = 0;
}

int app_lv_close( void )
{
    if (!s_lv_opened) {
        return 0;
    }

    s_gui_thread_running = 0;
    if (s_gui_thread_created) {
        (void)pthread_join(s_gui_thread_id, NULL);
        s_gui_thread_created = 0;
        s_gui_thread_id = (pthread_t)0;
    }

    (void)bitmap_release();
    if (g_app_lv_data) {
        free(g_app_lv_data);
        g_app_lv_data = NULL;
    }
    s_lv_opened = 0;
    return 0;
}
