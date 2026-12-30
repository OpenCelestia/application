// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 */
#ifndef APPLICATION_TABLET_SETTING_H
#define APPLICATION_TABLET_SETTING_H

#ifdef __cplusplus
extern "C" {
#endif

#include "tablet_common.h"

/* Dark theme shared across all setting UI modules.
 * Unified design-board tokens (2026-12): every value aliases TABLET_UI_* from
 * tablet_common.h so setting pages render with the platform-wide style.
 * Accent is the unified amber (#FFCC00); cards use the standard card skin
 * (#26262C / 1px #2C2C32, shadow removed). */
#define SETTING_PAGE_BG     TABLET_UI_COLOR_PAGE_BG
#define SETTING_CONTENT_BG  TABLET_UI_COLOR_PAGE_BG
#define SETTING_SIDEBAR_BG  TABLET_UI_COLOR_PAGE_BG
#define SETTING_SIDEBAR_SEL TABLET_UI_COLOR_BTN_SECONDARY
#define SETTING_TEXT        TABLET_UI_COLOR_TEXT_MAIN
#define SETTING_TEXT_SEC    TABLET_UI_COLOR_TEXT_DIM
#define SETTING_TEXT_DIM    TABLET_UI_COLOR_TEXT_DIM
#define SETTING_ACCENT      TABLET_UI_COLOR_ACCENT
#define SETTING_ACCENT_DEEP TABLET_UI_COLOR_ACCENT  /* gradient buttons now solid primary */
#define SETTING_ACCENT_OK   TABLET_UI_COLOR_OK
#define SETTING_ERR         TABLET_UI_COLOR_DANGER
#define SETTING_CARD_BG     TABLET_UI_COLOR_CARD
/* Nested interactive elements inside a #26262C card lift to #3A3A3C so
 * rows/inputs/dropdowns read against the card surface (design board). */
#define SETTING_CARD_ITEM   TABLET_UI_COLOR_BTN_SECONDARY
#define SETTING_BORDER      TABLET_UI_COLOR_BORDER
/* Legacy launcher frosted-card values; card blocks now call tablet_ui_style_card(). */
#define SETTING_CARD_BORDER_OPA ((lv_opa_t)LV_OPA_COVER)
#define SETTING_HIGHLIGHT_OPA   ((lv_opa_t)LV_OPA_TRANSP)

#ifdef CONFIG_APP_TABLET_SETTING
void tablet_setting_flat_container(lv_obj_t *obj);
lv_result_t tablet_setting_create(lv_obj_t *main);
void tablet_setting_hide_for_restart(void);
#endif

#ifdef __cplusplus
}
#endif

#endif

