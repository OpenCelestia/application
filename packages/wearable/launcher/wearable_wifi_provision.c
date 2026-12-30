// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Wi-Fi QR provisioning for Luna (scan -> connect -> result).
 *
 * Preview comes from the shared gui_camera pipeline (same 240x184 top-aligned
 * geometry as the camera app). A worker thread grabs NV12 preview frames and
 * decodes QR via libzxing.so (dlopen, absolute path); the LVGL
 * thread only renders and never blocks. Connect runs on a second worker that
 * polls station state; success persists credentials to /etc/config/settings.json
 * wifi{} so boot connect_from_config() reconnects automatically.
 *
 * All worker exits are observed by the module timer; teardown (camera shutdown,
 * object delete) happens on the LVGL thread only after both workers exited.
 */
#define LOG_TAG "WEARABLE_WIFI_PROVISION"

#include "wearable_wifi_provision.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "app_globle_config.h"
#include "app_main.h"
#include "cJSON.h"
#include "gui_camera.h"
#include "gui_common.h"
#include "gui_font.h"
#include "log.h"
#include "lvgl.h"
#include "system_thread.h"
#include "system_time.h"
#include "wearable_clock.h"
#include "wearable_input.h"
#include "wearable_shade.h"

#if CONFIG_NETWORK_SUPPORTED
#include "network.h"
#endif

/* ---- design tokens (2026-12-09-luna-shade-wifi-design.md) ---- */
#define PROV_COLOR_ACCENT        0x05fbe2
#define PROV_COLOR_DANGER        0xff3b30
#define PROV_COLOR_BTN           0x2c2c2e
#define PROV_COLOR_TOAST_BG      0x202124
#define PROV_COLOR_MUTED         0x888888
#define PROV_COLOR_FAINT         0x666666
#define PROV_COLOR_TEXT_DIM      0xcccccc

#define PROV_PREVIEW_W           240
#define PROV_PREVIEW_H           184
#define PROV_TOP_BAND_H          28
#define PROV_BOTTOM_BAND_H       56
#define PROV_FRAME_BOX_X         64
#define PROV_FRAME_BOX_Y         50
#define PROV_FRAME_BOX_SZ        112
#define PROV_FRAME_ARM           16
#define PROV_FRAME_LINE_T        3
#define PROV_SCANLINE_W          (PROV_FRAME_BOX_SZ - 4)

/* Same path as the ipc_cam / nebula callers. luna_main carries
 * RPATH=/lib:/usr/lib, which the loader searches before LD_LIBRARY_PATH, so
 * the name cannot be redirected from the environment. */
#define PROV_ZXING_SO_PATH       "/usr/lib/libzxing.so"
/* Decode pacing. One attempt measures 17-27ms on the board (raw pass, then
 * the enlarged pass below). The earlier 1.3-2.5fps preview came from the
 * worker grabbing every frame it could: it shares the preview's broadcast
 * client, so each grab is a frame the preview never sees. Attempts stay well
 * below the ~21fps stream so the preview keeps most frames; between attempts
 * the worker sleeps without grabbing. */
#define PROV_ZXING_INTERVAL_MS   250
#define PROV_ZXING_IDLE_MS       20
#define PROV_GRAB_BUF_MAX        (640u * 480u * 3u / 2u)
/* The legacy ZXing engine shipped on Luna (the only one its GCC 5.5 toolchain
 * builds) finds the three finder patterns poorly in the 256x192 preview luma,
 * where a module of a hand-held code is only ~2.5px. On 289 real frames of
 * such a code it decoded 23 as-is and 126 on a plain 2x copy (the modern
 * zxing-cpp on Nova: 135). A pass that fails on the raw luma is therefore
 * retried on a 2x bilinear copy of the same frame, lightly sharpened (real
 * frames 153; rendered frames score the same with and without the sharpen).
 * The copy is only made for small frames: 2x of a 640x480 grab would not fit
 * the memory budget, and a frame that large does not need it. */
#define PROV_ZXING_UPSCALE       2   /* fixed by prov_upscale_luma_x2() */
#define PROV_ZXING_RETRY_UPSCALE 1
#define PROV_UPSCALE_SRC_MAX     (320u * 240u)
#define PROV_UPSCALE_DST_W_MAX   (320u * 2u)
/* Bench diagnostic: report every attempt at info level with a coarse motion
 * metric, and keep the luma plane of frames that differ from the previous
 * attempt (plus every successful decode) under PROV_QR_DIAG_DIR, so the exact
 * pixels can be replayed on a host. Written to the TF card, not RAM (the
 * board has ~25MB) and not over the network; falls back to /tmp when the card
 * is absent. Production build: 0. */
#define PROV_QR_DIAG             0
#define PROV_QR_DIAG_DIR         "/mnt/tfcard/qr_scan"
#define PROV_QR_DIAG_DIR_FALLBACK "/tmp/qr_scan"
#define PROV_QR_DIAG_MOTION      4     /* mean |diff| over an 8px grid that counts as a new picture */
#define PROV_QR_DIAG_MAX_FILES   400
#define PROV_QR_TEXT_MAX         384
#define PROV_SSID_LEN            33
#define PROV_PSK_LEN             64    /* network_wifi_station_config_t.passphrase size */

#define PROV_CONNECT_TIMEOUT_MS  30000
#define PROV_CONNECT_PREWAIT_MS  22000
#define PROV_CONNECT_POLL_MS     500
/* A status callback is trusted only when it cannot be the previous link's last
 * driver message re-read by the HAL: the service pass that issues the connect
 * ioctl emits CONNECTING and then, in the same pass (microseconds later),
 * re-maps that stale message (GOT_IP / PSK_FAIL / DISCONNECT). A genuine
 * status needs a driver round trip and lands on a later service pass (200ms). */
#define PROV_CONN_CB_TRUST_MS    100
#define PROV_OK_AUTOCLOSE_MS     3000
#define PROV_TOAST_SHOW_MS       1500
#define PROV_TOAST_THROTTLE_MS   2500

#define PROV_SETTINGS_PATH       "/etc/config/settings.json"

/* wifi_cred_crypto.h is not an installed framework header; resolve at runtime
 * so the link works under both the static-lib and dlopen(libnetwork) schemes.
 * wifi_psk_decrypt passes legacy plaintext through, so a plaintext fallback
 * never breaks boot reconnect. */
typedef int (*wifi_psk_crypt_fn_t)(const char *in, char *out, size_t out_len);

typedef int (*zxing_scan_qrcode_fn_t)(int width, int height,
                                      unsigned char *yuvdata, char *stack, int stacklen);

typedef enum {
    PROV_STATE_IDLE = 0,
    PROV_STATE_SCAN,        /* viewfinder + decode worker running */
    PROV_STATE_CONNECTING,  /* camera released; connect worker running */
    PROV_STATE_OK,
    PROV_STATE_FAIL,
    PROV_STATE_CLOSING,     /* hidden; waiting for workers to exit */
} prov_state_t;

typedef enum {
    PROV_CONN_RUNNING = 0,
    PROV_CONN_OK,
    PROV_CONN_TIMEOUT,
    PROV_CONN_FAILED,
    PROV_CONN_CANCELLED,
} prov_conn_result_t;

typedef enum {
    PROV_REASON_TIMEOUT = 0,
    PROV_REASON_PSK,        /* NETWORK_WIFI_STATUS_PSK_FAIL via status callback */
    PROV_REASON_NOT_FOUND,  /* NETWORK_WIFI_STATUS_AP_NOT_FOUND */
    PROV_REASON_CONNECT_FAIL, /* NETWORK_WIFI_STATUS_CONNECT_FAIL */
} prov_fail_reason_t;

typedef struct {
    lv_obj_t *root;
    lv_obj_t *preview_window;
    int camera_up;
    lv_obj_t *scan_page;
    lv_obj_t *conn_page;
    lv_obj_t *ok_page;
    lv_obj_t *fail_page;
    lv_obj_t *scanline;
    lv_obj_t *scan_status;       /* Current-network text in the scan top band */
    lv_obj_t *toast_bg;
    lv_obj_t *toast_label;
    lv_obj_t *conn_ssid_label;
    lv_obj_t *ok_ssid_label;
    lv_obj_t *ok_ip_label;
    lv_obj_t *fail_reason_label;
    lv_timer_t *timer;
    prov_state_t state;
    uint32_t ok_tick;
    uint32_t toast_hide_tick;
    uint32_t toast_last_show;

    /* scan worker */
    pthread_t scan_thread;
    volatile int scan_quit;
    volatile int scan_exited;
    volatile int zxing_dead;
    volatile int badqr_seen;
    int scan_busy;

    /* connect worker */
    pthread_t conn_thread;
    volatile int conn_quit;
    volatile int conn_exited;
    int conn_busy;
    volatile int rescan_pending;  /* cancel connect and return to scan page */
    volatile prov_conn_result_t conn_result;
    prov_fail_reason_t fail_reason;
    /* Connect verdict, written by prov_status_cb() on the HAL service thread.
     * 32-bit fields only: they are read without a lock from the worker. */
    volatile int conn_cb_armed;               /* connect() issued: callbacks count */
    volatile int conn_cb_status;              /* last trusted status (network_wifi_status_e), -1 = none */
    volatile uint32_t conn_cb_connecting_ms;  /* tick of the last CONNECTING callback */

    /* decoded credential handoff (worker -> UI, guarded by s_cred_lock) */
    char cred_ssid[PROV_SSID_LEN];
    char cred_pwd[PROV_PSK_LEN];
    volatile int cred_found;

    /* connect inputs / results (written before worker start, read after exit) */
    char conn_ssid[PROV_SSID_LEN];
    char conn_pwd[PROV_PSK_LEN];
    char ok_ssid[PROV_SSID_LEN];
    char ok_ip[64];
} prov_ctx_t;

static prov_ctx_t s_prov;
static pthread_mutex_t s_cred_lock = PTHREAD_MUTEX_INITIALIZER;

static void prov_timer_cb(lv_timer_t *timer);
static void *prov_scan_worker(void *arg);
static void *prov_conn_worker(void *arg);
#if CONFIG_NETWORK_SUPPORTED
static int prov_status_cb(network_wifi_status_e status);
#endif
static void prov_request_close(void);
static int prov_scan_begin(void);
static void prov_restart_scan_cb(lv_event_t *e);
static void prov_show_toast(const char *text);
static int prov_parse_wifi_cred(const char *buf, char *ssid, int ssid_len,
                                char *pwd, int pwd_len);
static int prov_save_credentials(const char *ssid, const char *psk_plain);
static int prov_ip_valid(const char *ip);
static void prov_anim_y_cb(void *var, int32_t v);

static lv_font_t *prov_font(uint16_t weight)
{
    lv_font_t *font = gui_font_get_cjk_font(weight);

    return font ? font : (lv_font_t *)&lv_font_montserrat_16;
}

static const char *prov_txt(const char *zh, const char *en)
{
    return get_lan_index() ? zh : en;
}

static void prov_enable_event_bubble(lv_obj_t *obj)
{
    uint32_t i;
    uint32_t count;

    if (!obj) {
        return;
    }

    lv_obj_add_flag(obj, LV_OBJ_FLAG_EVENT_BUBBLE);
    count = lv_obj_get_child_count(obj);
    for (i = 0; i < count; i++) {
        prov_enable_event_bubble(lv_obj_get_child(obj, (int32_t)i));
    }
}

/* Drop clicks that end a swipe (RELEASED bubbles before the swipe is emitted). */
static int prov_click_is_swipe(void)
{
    return wearable_input_swipe_active();
}

static lv_obj_t *prov_button(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h,
                             const char *text, uint32_t bg, uint32_t fg, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_t *label;

    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    label = lv_label_create(btn);
    lv_obj_remove_style_all(label);
    lv_obj_set_size(label, w, h);
    lv_obj_set_style_text_font(label, prov_font(16), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(fg), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label, text);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return btn;
}

static lv_obj_t *prov_label(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h,
                            const char *text, uint16_t size, uint32_t color,
                            lv_text_align_t align)
{
    lv_obj_t *label = lv_label_create(parent);

    lv_obj_remove_style_all(label);
    lv_obj_set_size(label, w, h);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_style_text_font(label, prov_font(size), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(label, align, 0);
    lv_label_set_text(label, text);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}

static void prov_back_click_cb(lv_event_t *e)
{
    (void)e;
    if (prov_click_is_swipe()) {
        return;
    }
    prov_request_close();
}

static void prov_cancel_click_cb(lv_event_t *e)
{
    (void)e;
    if (prov_click_is_swipe()) {
        return;
    }
    prov_request_close();
}

static void prov_done_click_cb(lv_event_t *e)
{
    (void)e;
    if (prov_click_is_swipe()) {
        return;
    }
    prov_request_close();
}

static void prov_fail_back_click_cb(lv_event_t *e)
{
    (void)e;
    if (prov_click_is_swipe()) {
        return;
    }
    prov_request_close();
}

/* ---- MeCard WIFI:S:..;T:..;P:.. parsing (port of tablet_setting_qr_scan.c;
 *      field order free, escapes like "\;" not handled — same as tablet) ---- */
static char *prov_mecard_find_field(const char *buf, char key)
{
    char pat[3] = { key, ':', '\0' };
    const char *p = buf;

    if (!buf || !buf[0]) {
        return NULL;
    }
    while ((p = strstr(p, pat)) != NULL) {
        if (p == buf || p[-1] == ';' ||
            (p == buf + 5 && (strncmp(buf, "WIFI:", 5) == 0 || strncmp(buf, "wifi:", 5) == 0))) {
            return (char *)(p + 2);
        }
        p++;
    }
    return NULL;
}

static int prov_mecard_copy_field(const char *src, char *dst, int dst_len)
{
    int n = 0;

    if (!src || !dst || dst_len <= 1) {
        return 0;
    }
    for (int i = 0; src[i] != '\0' && src[i] != ';'; i++) {
        if (n >= dst_len - 1) {
            break;
        }
        dst[n++] = src[i];
    }
    dst[n] = '\0';
    return n;
}

static int prov_parse_wifi_cred(const char *buf, char *ssid, int ssid_len,
                                char *pwd, int pwd_len)
{
    const char *field;

    if (!buf || !ssid || !pwd) {
        return -1;
    }
    ssid[0] = '\0';
    pwd[0] = '\0';

    field = prov_mecard_find_field(buf, 'S');
    if (!field) {
        field = prov_mecard_find_field(buf, 's');
    }
    if (!field || prov_mecard_copy_field(field, ssid, ssid_len) <= 0) {
        return -1;
    }

    field = prov_mecard_find_field(buf, 'P');
    if (!field) {
        field = prov_mecard_find_field(buf, 'p');
    }
    if (field) {
        (void)prov_mecard_copy_field(field, pwd, pwd_len);
    }
    return 0;
}

/* ---- scan worker ---- */
static zxing_scan_qrcode_fn_t prov_load_zxing(void)
{
    void *dl;
    zxing_scan_qrcode_fn_t fn;

    dl = dlopen(PROV_ZXING_SO_PATH, RTLD_NOW | RTLD_GLOBAL);
    if (!dl) {
        log_warn("dlopen %s failed: %s (QR decode unavailable)", PROV_ZXING_SO_PATH,
                 dlerror() ? dlerror() : "(null)");
        return NULL;
    }
    fn = (zxing_scan_qrcode_fn_t)dlsym(dl, "zxing_scan_qrcode");
    if (!fn) {
        log_warn("dlsym zxing_scan_qrcode failed");
    }
    return fn;
}

#if PROV_QR_DIAG
/* Motion grid: one luma sample per 8x8 block of the largest grab buffer (640x480). */
#define PROV_QR_DIAG_GRID_W      (640u / 8u)
#define PROV_QR_DIAG_GRID_H      (480u / 8u)
#define PROV_QR_DIAG_TMP_FILES   24    /* RAM-backed fallback keeps far fewer frames */

static unsigned char s_diag_prev[PROV_QR_DIAG_GRID_W * PROV_QR_DIAG_GRID_H];
static uint32_t s_diag_prev_w;
static uint32_t s_diag_prev_h;
static int s_diag_have_prev;
static char s_diag_dir[80];
static uint32_t s_diag_files;
static int s_diag_disabled;

static void prov_diag_reset(void)
{
    s_diag_have_prev = 0;
    s_diag_dir[0] = '\0';
    s_diag_files = 0;
    s_diag_disabled = 0;
}

/* Mean |diff| against the previous attempt, sampled on the 8px grid. */
static uint32_t prov_diag_motion(const unsigned char *y, uint32_t w, uint32_t h)
{
    uint32_t gw = w / 8u;
    uint32_t gh = h / 8u;
    uint32_t sum = 0;
    uint32_t n = 0;
    uint32_t gx;
    uint32_t gy;

    if (gw > PROV_QR_DIAG_GRID_W) {
        gw = PROV_QR_DIAG_GRID_W;
    }
    if (gh > PROV_QR_DIAG_GRID_H) {
        gh = PROV_QR_DIAG_GRID_H;
    }
    for (gy = 0; gy < gh; gy++) {
        for (gx = 0; gx < gw; gx++) {
            unsigned char v = y[gy * 8u * w + gx * 8u];

            if (s_diag_have_prev && gw == s_diag_prev_w && gh == s_diag_prev_h) {
                sum += (uint32_t)abs((int)v - (int)s_diag_prev[gy * gw + gx]);
                n++;
            }
            s_diag_prev[gy * gw + gx] = v;
        }
    }
    s_diag_prev_w = gw;
    s_diag_prev_h = gh;
    s_diag_have_prev = 1;
    return n ? (sum + n / 2u) / n : 0;
}

static void prov_diag_open_dir(void)
{
    struct stat st;
    const char *base = PROV_QR_DIAG_DIR;

    if ((mkdir(base, 0755) != 0 && errno != EEXIST) || stat(base, &st) != 0 ||
        !S_ISDIR(st.st_mode)) {
        base = PROV_QR_DIAG_DIR_FALLBACK;
        (void)mkdir(base, 0755);
    }
    /* One directory per session (uptime seconds), so sessions never mix. */
    snprintf(s_diag_dir, sizeof(s_diag_dir), "%s/%u", base,
             (unsigned)(system_get_sys_run_time64() / 1000u));
    if (mkdir(s_diag_dir, 0755) != 0 && errno != EEXIST) {
        s_diag_disabled = 1;
    }
    log_info("qr diag: frames -> %s", s_diag_dir);
}

/* Keep the first attempt, every decode hit and every attempt whose picture
 * changed since the previous one; a static scene is written once. */
static void prov_diag_dump(const unsigned char *y, uint32_t w, uint32_t h, uint32_t attempt,
                           uint32_t motion, int hit)
{
    char path[112];
    FILE *fp;
    uint32_t cap = PROV_QR_DIAG_MAX_FILES;

    if (s_diag_disabled) {
        return;
    }
    if (s_diag_dir[0] == '\0') {
        prov_diag_open_dir();
    }
    if (s_diag_disabled || (motion < PROV_QR_DIAG_MOTION && !hit && attempt != 1)) {
        return;
    }
    if (strncmp(s_diag_dir, PROV_QR_DIAG_DIR_FALLBACK, strlen(PROV_QR_DIAG_DIR_FALLBACK)) == 0) {
        cap = PROV_QR_DIAG_TMP_FILES;
    }
    if (s_diag_files >= cap) {
        return;
    }
    snprintf(path, sizeof(path), "%s/%05u_%s.y", s_diag_dir, (unsigned)attempt,
             hit ? "hit" : "miss");
    fp = fopen(path, "wb");
    if (!fp) {
        log_warn("qr diag: cannot write %s, frame dump off", path);
        s_diag_disabled = 1;
        return;
    }
    fwrite(y, 1, (size_t)w * h, fp);
    fclose(fp);
    s_diag_files++;
}
#endif

#if PROV_ZXING_RETRY_UPSCALE
/* Light unsharp mask, in place: c + (4c - N - S - E - W) / 2. Bilinear
 * enlargement softens the module edges; this restores them. A stronger kernel
 * was not better: it rang on clean renders and cost a fifth of them. */
static void prov_sharpen_luma(unsigned char *img, uint32_t w, uint32_t h)
{
    unsigned char prev[PROV_UPSCALE_DST_W_MAX]; /* unsharpened row above */
    unsigned char cur[PROV_UPSCALE_DST_W_MAX];  /* unsharpened row being written */
    uint32_t x;
    uint32_t y;

    if (w > PROV_UPSCALE_DST_W_MAX) {
        return;
    }
    memcpy(cur, img, w);
    for (y = 0; y < h; y++) {
        const unsigned char *up = (y == 0) ? cur : prev;
        const unsigned char *down = (y + 1 < h) ? img + (size_t)(y + 1) * w : cur;
        unsigned char *row = img + (size_t)y * w;

        for (x = 0; x < w; x++) {
            int c = cur[x];
            int left = cur[(x > 0) ? x - 1 : x];
            int right = cur[(x + 1 < w) ? x + 1 : x];
            int v = c + ((4 * c - up[x] - down[x] - left - right) >> 1);

            row[x] = (unsigned char)((v < 0) ? 0 : (v > 255) ? 255 : v);
        }
        if (y + 1 < h) {
            memcpy(prev, cur, w);
            memcpy(cur, row + w, w); /* next row, still unsharpened */
        }
    }
}

/* Enlarge the luma plane 2x with bilinear interpolation: even output samples
 * are the source pixels, odd ones the half-way points between neighbours. No
 * information is added; the legacy engine just needs a module to span more
 * pixels before it can find the finder patterns. */
static void prov_upscale_luma_x2(const unsigned char *src, uint32_t w, uint32_t h,
                                 unsigned char *dst)
{
    uint32_t dw = w * PROV_ZXING_UPSCALE;
    uint32_t x;
    uint32_t y;

    for (y = 0; y < h; y++) {
        const unsigned char *r0 = src + (size_t)y * w;
        const unsigned char *r1 = (y + 1 < h) ? r0 + w : r0;
        unsigned char *d0 = dst + (size_t)y * PROV_ZXING_UPSCALE * dw;
        unsigned char *d1 = d0 + dw;

        for (x = 0; x < w; x++) {
            int a = r0[x];
            int b = (x + 1 < w) ? r0[x + 1] : a;
            int c = r1[x];
            int d = (x + 1 < w) ? r1[x + 1] : c;
            unsigned char *o = d0 + x * PROV_ZXING_UPSCALE;

            o[0] = (unsigned char)a;
            o[1] = (unsigned char)((a + b + 1) >> 1);
            d1[x * PROV_ZXING_UPSCALE] = (unsigned char)((a + c + 1) >> 1);
            d1[x * PROV_ZXING_UPSCALE + 1] = (unsigned char)((a + b + c + d + 2) >> 2);
        }
    }
    prov_sharpen_luma(dst, dw, h * PROV_ZXING_UPSCALE);
}

/* Buffer for the enlarged luma; NULL when the frame is too large for the
 * memory budget (such a frame does not need enlarging either). */
static unsigned char *prov_upscale_alloc(uint32_t w, uint32_t h)
{
    if (w == 0 || h == 0 || w * h > PROV_UPSCALE_SRC_MAX ||
        w > 0xFFFFFFFFu / PROV_ZXING_UPSCALE || h > 0xFFFFFFFFu / PROV_ZXING_UPSCALE) {
        return NULL;
    }
    return malloc((size_t)w * h * PROV_ZXING_UPSCALE * PROV_ZXING_UPSCALE);
}
#endif

static void *prov_scan_worker(void *arg)
{
    zxing_scan_qrcode_fn_t fn;
    unsigned char *nv12;
#if PROV_ZXING_RETRY_UPSCALE
    unsigned char *luma2x = NULL; /* allocated on first failed pass, freed at exit */
    uint32_t luma2x_w = 0;        /* geometry luma2x was sized for */
    uint32_t luma2x_h = 0;
#endif
    char qr_text[PROV_QR_TEXT_MAX];
    char ssid[PROV_SSID_LEN];
    char pwd[PROV_PSK_LEN];
    uint32_t frames = 0;
    uint32_t decodes = 0;
    uint32_t decode_ms_total = 0;
    uint32_t retries = 0;
    uint32_t retry_hits = 0;
    long long next_decode_run = 0;
    uint32_t w = 0;
    uint32_t h = 0;

    (void)arg;
    (void)thread_set_current_name("wifi_qr");

    fn = prov_load_zxing();
    nv12 = fn ? malloc(PROV_GRAB_BUF_MAX) : NULL;
    if (!nv12) {
        s_prov.zxing_dead = 1;
        s_prov.scan_exited = 1;
        return NULL;
    }
#if PROV_QR_DIAG
    prov_diag_reset();
#endif

    while (!s_prov.scan_quit) {
        if (system_get_sys_run_time64() < next_decode_run) {
            system_sleep_ms(PROV_ZXING_IDLE_MS);
            continue;
        }
        if (gui_camera_grab_nv12_frame(nv12, PROV_GRAB_BUF_MAX, &w, &h) != 0) {
            system_sleep_ms(50); /* grab waits up to 500ms inside; short idle on miss */
            continue;
        }
        frames++;
        memset(qr_text, 0, sizeof(qr_text));
        {
            long long t0 = system_get_sys_run_time64();
            int ret = fn((int)w, (int)h, nv12, qr_text, (int)sizeof(qr_text));
            int upscaled = 0;
            uint32_t dt;

#if PROV_ZXING_RETRY_UPSCALE
            /* Retry the same frame enlarged (see PROV_ZXING_UPSCALE). */
            if (ret <= 0 && !s_prov.scan_quit) {
                if (luma2x_w != w || luma2x_h != h) { /* stream geometry changed */
                    free(luma2x);
                    luma2x = prov_upscale_alloc(w, h);
                    luma2x_w = w;
                    luma2x_h = h;
                }
                if (luma2x) {
                    prov_upscale_luma_x2(nv12, w, h, luma2x);
                    ret = fn((int)(w * PROV_ZXING_UPSCALE), (int)(h * PROV_ZXING_UPSCALE),
                             luma2x, qr_text, (int)sizeof(qr_text));
                    retries++;
                    upscaled = (ret > 0);
                    retry_hits += (uint32_t)upscaled;
                }
            }
#endif
            dt = (uint32_t)(system_get_sys_run_time64() - t0);

            decodes++;
            decode_ms_total += dt;
            /* Re-arm AFTER the decode so a slow pass delays the next one. */
            next_decode_run = system_get_sys_run_time64() + PROV_ZXING_INTERVAL_MS;
#if PROV_QR_DIAG
            {
                uint32_t motion = prov_diag_motion(nv12, w, h);

                prov_diag_dump(nv12, w, h, decodes, motion, ret > 0);
                log_info("qr diag: decode #%u ret=%d %ums up=%d frame=%ux%u motion=%u", decodes, ret,
                         dt, upscaled, (unsigned)w, (unsigned)h, (unsigned)motion);
            }
#else
            log_debug("qr decode #%u took %u ms%s", decodes, dt, upscaled ? " (2x)" : "");
#endif
            /* zxing_scan_qrcode returns the payload length (> 0) on success and
             * -1 on failure — same contract as the tablet / nebula callers.
             * (A "!= 0 means failure" check here used to discard every valid
             * decode, so scanning could never succeed.) */
            if (ret <= 0 || qr_text[0] == '\0') {
                continue;
            }
        }
        log_info("qr decoded %u byte(s)", (unsigned)strlen(qr_text));
        if (prov_parse_wifi_cred(qr_text, ssid, sizeof(ssid), pwd, sizeof(pwd)) == 0) {
            pthread_mutex_lock(&s_cred_lock);
            snprintf(s_prov.cred_ssid, sizeof(s_prov.cred_ssid), "%s", ssid);
            snprintf(s_prov.cred_pwd, sizeof(s_prov.cred_pwd), "%s", pwd);
            s_prov.cred_found = 1;
            pthread_mutex_unlock(&s_cred_lock);
            break;
        }
        log_info("qr text is not a Wi-Fi code");
        s_prov.badqr_seen = 1;
    }

    free(nv12);
#if PROV_ZXING_RETRY_UPSCALE
    free(luma2x);
#endif
    s_prov.scan_exited = 1;
    log_info("scan worker exit (frames=%u decodes=%u decode_ms=%u retries=%u retry_hits=%u quit=%d)",
             frames, decodes, decode_ms_total, retries, retry_hits, s_prov.scan_quit);
    return NULL;
}

/* ---- connect worker ---- */
#if CONFIG_NETWORK_SUPPORTED
/* Runs on the HAL service thread (never blocks, touches no LVGL object). */
static int prov_status_cb(network_wifi_status_e status)
{
    uint32_t now = (uint32_t)system_get_sys_run_time64();

    if (!s_prov.conn_cb_armed) {
        return 0; /* before connect(): only the old link's stale message can arrive */
    }
    if (status == NETWORK_WIFI_STATUS_CONNECTING) {
        s_prov.conn_cb_connecting_ms = now;
        return 0;
    }
    if ((uint32_t)(now - s_prov.conn_cb_connecting_ms) < PROV_CONN_CB_TRUST_MS) {
        return 0; /* same service pass as the CONNECTING callback: stale re-read */
    }
    s_prov.conn_cb_status = (int)status;
    if (status == NETWORK_WIFI_STATUS_PSK_FAIL) {
        s_prov.fail_reason = PROV_REASON_PSK;
    } else if (status == NETWORK_WIFI_STATUS_AP_NOT_FOUND) {
        s_prov.fail_reason = PROV_REASON_NOT_FOUND;
    } else if (status == NETWORK_WIFI_STATUS_CONNECT_FAIL) {
        s_prov.fail_reason = PROV_REASON_CONNECT_FAIL;
    }
    log_info("provision: wifi status=%d", (int)status);
    return 0;
}
#endif

static void prov_monotonic_sleep_ms(uint32_t ms)
{
    struct timespec req;

    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &req, &req) != 0) {
        if (errno != EINTR) {
            break;
        }
    }
}

static int prov_ip_valid(const char *ip)
{
    return (ip && ip[0] != '\0' && strcmp(ip, "0.0.0.0") != 0);
}

static void *prov_conn_worker(void *arg)
{
#if CONFIG_NETWORK_SUPPORTED
    network_t *network = (network_t *)app_main_get_network();
    network_wifi_station_config_t config;
    char ip[64];
    struct timespec t0;
    uint32_t elapsed_ms = 0;

    (void)arg;
    (void)thread_set_current_name("wifi_conn");

    if (!network || !network->wifi || !network->wifi->station) {
        log_warn("provision: network station ops missing");
        s_prov.conn_result = PROV_CONN_TIMEOUT;
        s_prov.conn_busy = 0;
        s_prov.conn_exited = 1;
        return NULL;
    }

    /* Boot connect thread may not have run init yet; it is idempotent. */
    if (network->wifi->station->init) {
        (void)network->wifi->station->init();
    }
    s_prov.conn_cb_armed = 0;
    if (network->wifi->set_status_callback) {
        (void)network->wifi->set_status_callback(prov_status_cb);
    }

    /* Wait for any connect attempt issued by the boot retry thread to reach
     * a verdict. The firmware serializes wlan_start_sta() in one task for up
     * to 20s; issuing another connect meanwhile would queue behind the old
     * one and its stale failure could be attributed to this attempt. */
    {
        int waited_ms = 0;

        while (waited_ms < PROV_CONNECT_PREWAIT_MS) {
            network_wifi_station_state_e state = NETWORK_WIFI_STATION_STATE_DISCONNECTED;

            if (s_prov.conn_quit) {
                s_prov.conn_result = PROV_CONN_CANCELLED;
                if (network->wifi->set_status_callback) {
                    (void)network->wifi->set_status_callback(NULL);
                }
                s_prov.conn_busy = 0;
                s_prov.conn_exited = 1;
                return NULL;
            }
            if (!network->wifi->station->get_state ||
                network->wifi->station->get_state(&state) != NETWORK_OK ||
                state != NETWORK_WIFI_STATION_STATE_CONNECTING) {
                break;
            }
            prov_monotonic_sleep_ms(200);
            waited_ms += 200;
        }
        if (waited_ms > 0) {
            log_info("provision: waited %dms for previous connect", waited_ms);
        }
    }

    /* Replace the current network: disconnect first (no-op when idle). */
    if (network->wifi->station->disconnect) {
        (void)network->wifi->station->disconnect();
    }

    memset(&config, 0, sizeof(config));
    snprintf(config.ssid, sizeof(config.ssid), "%s", s_prov.conn_ssid);
    snprintf(config.passphrase, sizeof(config.passphrase), "%s", s_prov.conn_pwd);
    config.security_type = 2; /* WPA2; station layer only uses ssid/passphrase */

    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (network->wifi->station->connect(&config) != NETWORK_OK) {
        log_warn("provision: connect() rejected");
        s_prov.conn_result = PROV_CONN_TIMEOUT;
        if (network->wifi->set_status_callback) {
            (void)network->wifi->set_status_callback(NULL);
        }
        s_prov.conn_busy = 0;
        s_prov.conn_exited = 1;
        return NULL;
    }

    /* From here on a callback describes the new attempt (see prov_status_cb).
     * get_state() polling is NOT used for the verdict: after the disconnect
     * above, hal_wifi_sta_status() reports ADDRESSED as long as vnet0 keeps
     * the previous link's address, and the aic8800 backend re-reads the
     * previous link's GOT_IP message until a new driver message arrives. */
    s_prov.fail_reason = PROV_REASON_TIMEOUT;
    s_prov.conn_cb_status = -1;
    s_prov.conn_cb_connecting_ms = 0;
    s_prov.conn_cb_armed = 1;

    for (;;) {
        int connected = 0;

        prov_monotonic_sleep_ms(PROV_CONNECT_POLL_MS);
        {
            struct timespec now;

            clock_gettime(CLOCK_MONOTONIC, &now);
            elapsed_ms = (uint32_t)((now.tv_sec - t0.tv_sec) * 1000 +
                                    (now.tv_nsec - t0.tv_nsec) / 1000000);
        }

        if (s_prov.conn_quit) {
            (void)network->wifi->station->disconnect();
            s_prov.conn_result = PROV_CONN_CANCELLED;
            break;
        }

        /* A definite failure status ends the attempt immediately; waiting
         * until the 30s deadline would misreport it as a timeout. */
        if (s_prov.conn_cb_status == NETWORK_WIFI_STATUS_PSK_FAIL ||
            s_prov.conn_cb_status == NETWORK_WIFI_STATUS_AP_NOT_FOUND ||
            s_prov.conn_cb_status == NETWORK_WIFI_STATUS_CONNECT_FAIL) {
            log_warn("provision: connect failed (reason=%d last_status=%d)",
                     (int)s_prov.fail_reason, s_prov.conn_cb_status);
            s_prov.conn_result = PROV_CONN_FAILED;
            break;
        }

        /* Success = a trusted ADDRESSED callback (driver reported GOT_IP) plus
         * an address on the interface. A stale callback alone never passes:
         * the interface address is only consulted behind that callback. */
        if (s_prov.conn_cb_status == NETWORK_WIFI_STATUS_ADDRESSED ||
            s_prov.conn_cb_status == NETWORK_WIFI_STATUS_CONNECTED) {
            ip[0] = '\0';
            if (network->wifi->station->get_ip_address(ip, sizeof(ip)) == NETWORK_OK &&
                prov_ip_valid(ip)) {
                connected = 1;
            }
        }

        if (connected) {
            /* Same rule as the tablet QR pair: stale IP must not count as success. */
            snprintf(s_prov.ok_ssid, sizeof(s_prov.ok_ssid), "%s", s_prov.conn_ssid);
            snprintf(s_prov.ok_ip, sizeof(s_prov.ok_ip), "%s", ip);
            if (prov_save_credentials(s_prov.conn_ssid, s_prov.conn_pwd) != 0) {
                log_warn("provision: save credentials failed for ssid=%s",
                         s_prov.conn_ssid);
            }
            s_prov.conn_result = PROV_CONN_OK;
            break;
        }

        if (elapsed_ms >= PROV_CONNECT_TIMEOUT_MS) {
            log_warn("provision: connect timeout (reason=%d last_status=%d)",
                     (int)s_prov.fail_reason, s_prov.conn_cb_status);
            s_prov.conn_result = PROV_CONN_TIMEOUT;
            break;
        }
    }

    s_prov.conn_cb_armed = 0;
    if (network->wifi->set_status_callback) {
        (void)network->wifi->set_status_callback(NULL);
    }
    log_info("connect worker exit result=%d", (int)s_prov.conn_result);
    s_prov.conn_busy = 0;
    s_prov.conn_exited = 1;
    return NULL;
#else
    (void)arg;
    (void)thread_set_current_name("wifi_conn");
    s_prov.conn_result = PROV_CONN_TIMEOUT;
    s_prov.conn_busy = 0;
    s_prov.conn_exited = 1;
    return NULL;
#endif
}

/* ---- credential persistence (connect worker context) ---- */
static int prov_save_credentials(const char *ssid, const char *psk_plain)
{
    FILE *fp;
    char *buf = NULL;
    char *printed = NULL;
    cJSON *root;
    cJSON *wifi;
    long size;
    size_t n;
    int ret = -1;

    if (!ssid || ssid[0] == '\0') {
        return -1;
    }

    fp = fopen(PROV_SETTINGS_PATH, "rb");
    root = NULL;
    if (fp) {
        if (fseek(fp, 0, SEEK_END) == 0) {
            size = ftell(fp);
            if (size > 0 && size < (1024 * 1024)) {
                rewind(fp);
                buf = (char *)malloc((size_t)size + 1);
                if (buf) {
                    n = fread(buf, 1, (size_t)size, fp);
                    buf[n] = '\0';
                    root = cJSON_Parse(buf);
                }
            }
        }
        fclose(fp);
    }
    free(buf);

    if (!root) {
        root = cJSON_CreateObject();
    }
    if (!root) {
        log_error("provision save: cJSON root failed");
        return -1;
    }

    wifi = cJSON_GetObjectItem(root, "wifi");
    if (!cJSON_IsObject(wifi)) {
        cJSON_DeleteItemFromObject(root, "wifi");
        wifi = cJSON_CreateObject();
        if (!wifi || !cJSON_AddItemToObject(root, "wifi", wifi)) {
            cJSON_Delete(root);
            return -1;
        }
    }

    {
        /* Obfuscate when the framework helper is resident; plaintext is the
         * legacy-compatible fallback (wifi_psk_decrypt passes it through). */
        wifi_psk_crypt_fn_t encrypt = (wifi_psk_crypt_fn_t)dlsym(RTLD_DEFAULT, "wifi_psk_encrypt");
        char enc[196] = { 0 };
        const char *stored = psk_plain ? psk_plain : "";

        if (encrypt && psk_plain && psk_plain[0] != '\0' &&
            encrypt(psk_plain, enc, sizeof(enc)) == 0 && enc[0] != '\0') {
            stored = enc;
        }
        cJSON_DeleteItemFromObject(wifi, "ssid");
        cJSON_AddStringToObject(wifi, "ssid", ssid);
        cJSON_DeleteItemFromObject(wifi, "psk");
        cJSON_AddStringToObject(wifi, "psk", stored);
        cJSON_DeleteItemFromObject(wifi, "auto_connect");
        cJSON_AddNumberToObject(wifi, "auto_connect", 1);
        if (!cJSON_GetObjectItem(wifi, "enable")) {
            cJSON_AddNumberToObject(wifi, "enable", 1);
        }
        /* Never log the psk. */
        log_info("provision save: ssid=%s auto_connect=1 psk=%s",
                 ssid, (stored != psk_plain) ? "enc:v1:.." : "plain");
    }

    printed = cJSON_Print(root);
    cJSON_Delete(root);
    if (!printed) {
        log_error("provision save: print failed");
        return -1;
    }

    fp = fopen(PROV_SETTINGS_PATH, "wb");
    if (!fp) {
        log_error("provision save: open %s failed", PROV_SETTINGS_PATH);
        free(printed);
        return -1;
    }
    fputs(printed, fp);
    fclose(fp);
    free(printed);
    ret = 0;
    log_info("provision save: wrote %s", PROV_SETTINGS_PATH);
    return ret;
}

/* ---- UI pages ---- */
static void prov_scan_page_add_corners(lv_obj_t *parent)
{
    const int32_t x0 = PROV_FRAME_BOX_X;
    const int32_t y0 = PROV_FRAME_BOX_Y;
    const int32_t x1 = PROV_FRAME_BOX_X + PROV_FRAME_BOX_SZ;
    const int32_t y1 = PROV_FRAME_BOX_Y + PROV_FRAME_BOX_SZ;
    const int32_t arm = PROV_FRAME_ARM;
    const int32_t t = PROV_FRAME_LINE_T;
    const int32_t coords[8][2] = {
        /* horizontal bars */ { x0, y0 }, { x1 - arm, y0 }, { x0, y1 - t }, { x1 - arm, y1 - t },
        /* vertical bars   */ { x0, y0 }, { x1 - t, y0 }, { x0, y1 - arm }, { x1 - t, y1 - arm },
    };
    const int32_t sizes[8][2] = {
        { arm, t }, { arm, t }, { arm, t }, { arm, t },
        { t, arm }, { t, arm }, { t, arm }, { t, arm },
    };
    int i;

    for (i = 0; i < 8; i++) {
        lv_obj_t *bar = lv_obj_create(parent);

        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, sizes[i][0], sizes[i][1]);
        lv_obj_set_pos(bar, coords[i][0], coords[i][1]);
        lv_obj_set_style_bg_color(bar, lv_color_hex(PROV_COLOR_ACCENT), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    }
}

static lv_obj_t *prov_build_page_bg(lv_obj_t *parent)
{
    lv_obj_t *page = lv_obj_create(parent);

    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, PROV_PREVIEW_W, PROV_PREVIEW_W);
    lv_obj_set_pos(page, 0, 0);
    lv_obj_set_style_bg_color(page, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_add_flag(page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(page, LV_OBJ_FLAG_HIDDEN);
    return page;
}

static void prov_build_scan_page(lv_obj_t *parent)
{
    lv_obj_t *page = prov_build_page_bg(parent);
    lv_obj_t *band;
    lv_obj_t *btn_back;
    lv_obj_t *label;
    lv_obj_t *toast;
    lv_anim_t anim;

    /* This page floats ABOVE the camera preview window (prov_camera_start
     * raises it): it must not paint its own background, or the viewfinder is
     * hidden under an opaque sheet — seen on-device as a full black screen
     * while frames kept flowing. The opaque root behind provides the black
     * chrome below the 184px preview band. */
    lv_obj_set_style_bg_opa(page, LV_OPA_TRANSP, 0);

    s_prov.scan_page = page;

    /* Viewfinder corners + scan line (above the preview window; raised later). */
    prov_scan_page_add_corners(page);

    s_prov.scanline = lv_obj_create(page);
    lv_obj_remove_style_all(s_prov.scanline);
    lv_obj_set_size(s_prov.scanline, PROV_SCANLINE_W, 2);
    lv_obj_set_pos(s_prov.scanline, PROV_FRAME_BOX_X + 2, PROV_FRAME_BOX_Y + 2);
    lv_obj_set_style_bg_color(s_prov.scanline, lv_color_hex(PROV_COLOR_ACCENT), 0);
    lv_obj_set_style_bg_opa(s_prov.scanline, LV_OPA_70, 0);
    lv_obj_set_style_radius(s_prov.scanline, 1, 0);
    lv_obj_clear_flag(s_prov.scanline, LV_OBJ_FLAG_CLICKABLE);
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, s_prov.scanline);
    lv_anim_set_exec_cb(&anim, prov_anim_y_cb);
    lv_anim_set_values(&anim, PROV_FRAME_BOX_Y + 2,
                       PROV_FRAME_BOX_Y + PROV_FRAME_BOX_SZ - 4);
    lv_anim_set_time(&anim, 900);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
    lv_anim_set_reverse_duration(&anim, 900);
    lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&anim);

    /* Top band: back / title / current-network state. */
    band = lv_obj_create(page);
    lv_obj_remove_style_all(band);
    lv_obj_set_size(band, PROV_PREVIEW_W, PROV_TOP_BAND_H);
    lv_obj_set_pos(band, 0, 0);
    lv_obj_set_style_bg_color(band, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(band, LV_OPA_60, 0);
    lv_obj_clear_flag(band, LV_OBJ_FLAG_CLICKABLE);

    btn_back = lv_obj_create(band);
    lv_obj_remove_style_all(btn_back);
    lv_obj_set_size(btn_back, 48, PROV_TOP_BAND_H);
    lv_obj_set_pos(btn_back, 0, 0);
    lv_obj_add_flag(btn_back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn_back, prov_back_click_cb, LV_EVENT_CLICKED, NULL);
    label = lv_label_create(btn_back);
    lv_obj_remove_style_all(label);
    lv_label_set_text(label, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xffffff), 0);
    lv_obj_center(label);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);

    (void)prov_label(band, 48, 0, 144, PROV_TOP_BAND_H,
                     prov_txt("扫码配网", "Scan Wi-Fi QR"), 14, 0xffffff, LV_TEXT_ALIGN_CENTER);
    s_prov.scan_status = prov_label(band, 176, 0, 60, PROV_TOP_BAND_H,
                                    prov_txt("未连接", "Off"), 12, PROV_COLOR_MUTED,
                                    LV_TEXT_ALIGN_RIGHT);

    /* Bottom band: two-line hint. */
    band = lv_obj_create(page);
    lv_obj_remove_style_all(band);
    lv_obj_set_size(band, PROV_PREVIEW_W, PROV_BOTTOM_BAND_H);
    lv_obj_set_pos(band, 0, PROV_PREVIEW_H);
    lv_obj_set_style_bg_color(band, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(band, LV_OPA_COVER, 0);
    lv_obj_clear_flag(band, LV_OBJ_FLAG_CLICKABLE);
    (void)prov_label(band, 0, 4, PROV_PREVIEW_W, 22,
                     prov_txt("对准手机上的 Wi-Fi 二维码", "Point at the phone QR code"),
                     14, 0xffffff, LV_TEXT_ALIGN_CENTER);
    (void)prov_label(band, 0, 26, PROV_PREVIEW_W, 18,
                     prov_txt("安卓 WLAN 分享 · iOS 密码 App",
                              "Android WLAN share / iOS Passwords"),
                     12, PROV_COLOR_MUTED, LV_TEXT_ALIGN_CENTER);

    /* Transient toast for non-Wi-Fi codes. */
    /* Keep the toast on the flow root so it can also report a rescan while
     * the connecting page is shown. */
    toast = lv_obj_create(parent);
    lv_obj_remove_style_all(toast);
    lv_obj_set_size(toast, 200, 36);
    lv_obj_set_pos(toast, 20, PROV_PREVIEW_H + 12);
    lv_obj_set_style_bg_color(toast, lv_color_hex(PROV_COLOR_TOAST_BG), 0);
    lv_obj_set_style_bg_opa(toast, LV_OPA_90, 0);
    lv_obj_set_style_radius(toast, 18, 0);
    lv_obj_clear_flag(toast, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(toast, LV_OBJ_FLAG_HIDDEN);
    s_prov.toast_bg = toast;
    s_prov.toast_label = prov_label(toast, 0, 0, 200, 36,
                                    "", 14, 0xffffff, LV_TEXT_ALIGN_CENTER);
}

static void prov_build_conn_page(lv_obj_t *parent)
{
    lv_obj_t *page = prov_build_page_bg(parent);
    lv_obj_t *spinner;

    s_prov.conn_page = page;

    spinner = lv_spinner_create(page);
    lv_obj_set_size(spinner, 48, 48);
    lv_obj_set_pos(spinner, 96, 58);
    lv_spinner_set_anim_params(spinner, 900, 120);
    lv_obj_set_style_arc_color(spinner, lv_color_hex(PROV_COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spinner, lv_color_hex(0x2c2c2c), LV_PART_MAIN);
    lv_obj_clear_flag(spinner, LV_OBJ_FLAG_CLICKABLE);

    (void)prov_label(page, 0, 118, PROV_PREVIEW_W, 28,
                     prov_txt("正在连接…", "Connecting…"), 18, 0xffffff, LV_TEXT_ALIGN_CENTER);
    s_prov.conn_ssid_label = prov_label(page, 0, 148, PROV_PREVIEW_W, 22,
                                        "", 14, PROV_COLOR_MUTED, LV_TEXT_ALIGN_CENTER);
    (void)prov_label(page, 0, 170, PROV_PREVIEW_W, 18,
                     prov_txt("已从二维码读取网络信息", "Credentials read from the QR code"),
                     12, PROV_COLOR_FAINT, LV_TEXT_ALIGN_CENTER);
    (void)prov_button(page, 72, 200, 96, 36,
                      prov_txt("取消", "Cancel"), PROV_COLOR_BTN, 0xffffff, prov_cancel_click_cb);
}

static void prov_build_ok_page(lv_obj_t *parent)
{
    lv_obj_t *page = prov_build_page_bg(parent);
    lv_obj_t *circle;
    lv_obj_t *line;
    /* Tick inside the 64x64 accent circle (font has no U+2713). */
    static const lv_point_precise_t tick_points[] = {
        { 18, 33 }, { 27, 42 }, { 46, 22 },
    };

    s_prov.ok_page = page;

    circle = lv_obj_create(page);
    lv_obj_remove_style_all(circle);
    lv_obj_set_size(circle, 64, 64);
    lv_obj_set_pos(circle, 88, 40);
    lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(circle, lv_color_hex(PROV_COLOR_ACCENT), 0);
    lv_obj_set_style_bg_opa(circle, LV_OPA_COVER, 0);
    lv_obj_clear_flag(circle, LV_OBJ_FLAG_CLICKABLE);

    line = lv_line_create(circle);
    lv_line_set_points(line, tick_points, 3);
    lv_obj_set_style_line_width(line, 5, 0);
    lv_obj_set_style_line_color(line, lv_color_hex(0x000000), 0);
    lv_obj_set_style_line_rounded(line, true, 0);
    lv_obj_center(line);
    lv_obj_clear_flag(line, LV_OBJ_FLAG_CLICKABLE);

    (void)prov_label(page, 0, 116, PROV_PREVIEW_W, 28,
                     prov_txt("配网成功", "Connected"), 20, 0xffffff, LV_TEXT_ALIGN_CENTER);
    s_prov.ok_ssid_label = prov_label(page, 0, 148, PROV_PREVIEW_W, 22,
                                      "", 14, PROV_COLOR_TEXT_DIM, LV_TEXT_ALIGN_CENTER);
    s_prov.ok_ip_label = prov_label(page, 0, 172, PROV_PREVIEW_W, 24,
                                    "", 16, PROV_COLOR_ACCENT, LV_TEXT_ALIGN_CENTER);
    (void)prov_button(page, 72, 204, 96, 36,
                      prov_txt("完成", "Done"), PROV_COLOR_BTN, 0xffffff, prov_done_click_cb);
}

static void prov_build_fail_page(lv_obj_t *parent)
{
    lv_obj_t *page = prov_build_page_bg(parent);
    lv_obj_t *circle;
    lv_obj_t *label;

    s_prov.fail_page = page;

    circle = lv_obj_create(page);
    lv_obj_remove_style_all(circle);
    lv_obj_set_size(circle, 64, 64);
    lv_obj_set_pos(circle, 88, 40);
    lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(circle, lv_color_hex(PROV_COLOR_DANGER), 0);
    lv_obj_set_style_bg_opa(circle, LV_OPA_COVER, 0);
    lv_obj_clear_flag(circle, LV_OBJ_FLAG_CLICKABLE);

    label = lv_label_create(circle);
    lv_obj_remove_style_all(label);
    lv_label_set_text(label, "!");
    lv_obj_set_style_text_font(label, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xffffff), 0);
    lv_obj_center(label);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);

    (void)prov_label(page, 0, 116, PROV_PREVIEW_W, 28,
                     prov_txt("连接失败", "Connect failed"), 20, 0xffffff, LV_TEXT_ALIGN_CENTER);
    s_prov.fail_reason_label = prov_label(page, 0, 148, PROV_PREVIEW_W, 22,
                                          "", 14, PROV_COLOR_TEXT_DIM, LV_TEXT_ALIGN_CENTER);
    (void)prov_label(page, 0, 170, PROV_PREVIEW_W, 18,
                     prov_txt("也可能是网络不在范围内或连接超时",
                              "Out of range or timed out"),
                     12, PROV_COLOR_FAINT, LV_TEXT_ALIGN_CENTER);
    (void)prov_button(page, 8, 204, 108, 36,
                      prov_txt("重新扫码", "Rescan"), PROV_COLOR_ACCENT, 0x000000,
                      prov_restart_scan_cb);
    (void)prov_button(page, 124, 204, 108, 36,
                      prov_txt("返回", "Back"), PROV_COLOR_BTN, 0xffffff, prov_fail_back_click_cb);
}

static void prov_show_page(lv_obj_t *page)
{
    lv_obj_t *pages[4];
    int i;

    pages[0] = s_prov.scan_page;
    pages[1] = s_prov.conn_page;
    pages[2] = s_prov.ok_page;
    pages[3] = s_prov.fail_page;
    for (i = 0; i < 4; i++) {
        if (!pages[i]) {
            continue;
        }
        if (pages[i] == page) {
            lv_obj_remove_flag(pages[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(pages[i]);
        } else {
            lv_obj_add_flag(pages[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_prov.toast_bg &&
        !lv_obj_has_flag(s_prov.toast_bg, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_move_foreground(s_prov.toast_bg);
    }
}

static void prov_refresh_scan_status(void)
{
    int connected = 0;

    if (!s_prov.scan_status) {
        return;
    }
#if CONFIG_NETWORK_SUPPORTED
    {
        network_t *network = (network_t *)app_main_get_network();
        network_wifi_station_state_e state;
        char ip[64];

        if (network && network->wifi && network->wifi->station) {
            ip[0] = '\0';
            if (network->wifi->station->get_ip_address(ip, sizeof(ip)) == NETWORK_OK &&
                prov_ip_valid(ip)) {
                connected = 1;
            } else if (network->wifi->station->get_state(&state) == NETWORK_OK &&
                       state == NETWORK_WIFI_STATION_STATE_CONNECTED) {
                connected = 1;
            }
        }
    }
#endif
    lv_label_set_text(s_prov.scan_status,
                      connected ? prov_txt("已连接", "On") : prov_txt("未连接", "Off"));
}

/* ---- camera lifecycle (LVGL thread only) ---- */
static int prov_camera_start(void)
{
    gui_camera_opts_t opts;
    lv_result_t res;

    memset(&opts, 0, sizeof(opts));
    opts.on_back = NULL;             /* our own back button in the top band */
    opts.user_data = NULL;
    opts.out_window = &s_prov.preview_window;
    opts.hide_top_bar = 1;
    opts.preview_cover = 0;
    opts.preview_align_top = 1;
    opts.preview_display_w = PROV_PREVIEW_W;
    opts.preview_display_h = PROV_PREVIEW_H;
    opts.preview_y_offset = 0;
    opts.preview_rgb565 = 1;
    opts.preview_nv21 = 0;

    res = gui_camera_create_ex(s_prov.root, &opts);
    if (res != LV_RESULT_OK || !s_prov.preview_window) {
        log_error("provision: camera create failed");
        s_prov.preview_window = NULL;
        s_prov.camera_up = 0;
        return -1;
    }
    /* create_ex transparent-izes the parent; restore the opaque black root. */
    lv_obj_set_style_bg_color(s_prov.root, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_prov.root, LV_OPA_COVER, 0);
    s_prov.camera_up = 1;

    if (gui_camera_start_preview() != 0) {
        log_warn("provision: preview start failed (no frames yet)");
    }
    gui_camera_refresh_preview();
    if (s_prov.scan_page) {
        lv_obj_move_foreground(s_prov.scan_page);
    }
    return 0;
}

static void prov_camera_stop(void)
{
    if (!s_prov.camera_up) {
        return;
    }
    gui_camera_set_preview_paused(0);
    gui_camera_shutdown();
    /* gui_camera_shutdown is designed for the caller to delete the window. */
    if (s_prov.preview_window) {
        lv_obj_delete(s_prov.preview_window);
        s_prov.preview_window = NULL;
    }
    s_prov.camera_up = 0;
}

/* ---- state transitions ---- */
static void prov_begin_connecting(void)
{
    pthread_mutex_lock(&s_cred_lock);
    snprintf(s_prov.conn_ssid, sizeof(s_prov.conn_ssid), "%s", s_prov.cred_ssid);
    snprintf(s_prov.conn_pwd, sizeof(s_prov.conn_pwd), "%s", s_prov.cred_pwd);
    s_prov.cred_found = 0;
    pthread_mutex_unlock(&s_cred_lock);

    s_prov.scan_quit = 1; /* worker exits; camera stopped by the timer after exit */
    s_prov.conn_quit = 0;
    s_prov.conn_exited = 0;
    s_prov.conn_busy = 0;
    s_prov.rescan_pending = 0;
    s_prov.conn_result = PROV_CONN_RUNNING;
    s_prov.fail_reason = PROV_REASON_TIMEOUT;
    s_prov.state = PROV_STATE_CONNECTING;
    s_prov.toast_hide_tick = 0;
    log_info("provision: connecting to ssid=%s", s_prov.conn_ssid);
}

static void prov_show_connecting_page(void)
{
    prov_camera_stop();
    if (s_prov.conn_ssid_label) {
        lv_label_set_text(s_prov.conn_ssid_label, s_prov.conn_ssid);
    }
    prov_show_page(s_prov.conn_page);
    if (!s_prov.conn_busy) {
        if (pthread_create(&s_prov.conn_thread, NULL, prov_conn_worker, NULL) == 0) {
            s_prov.conn_busy = 1;
            (void)pthread_detach(s_prov.conn_thread);
        } else {
            s_prov.conn_result = PROV_CONN_TIMEOUT;
            s_prov.conn_exited = 1;
        }
    }
}

static void prov_show_result_pages(void)
{
    if (s_prov.conn_result == PROV_CONN_OK) {
        if (s_prov.ok_ssid_label) {
            lv_label_set_text(s_prov.ok_ssid_label, s_prov.ok_ssid);
        }
        if (s_prov.ok_ip_label) {
            char buf[80];

            snprintf(buf, sizeof(buf), "IP %s", s_prov.ok_ip);
            lv_label_set_text(s_prov.ok_ip_label, buf);
        }
        s_prov.ok_tick = lv_tick_get();
        s_prov.state = PROV_STATE_OK;
        prov_show_page(s_prov.ok_page);
        log_info("provision: ok ssid=%s ip=%s", s_prov.ok_ssid, s_prov.ok_ip);
    } else if (s_prov.conn_result == PROV_CONN_CANCELLED) {
        prov_request_close();
    } else {
        const char *reason;

        if (s_prov.fail_reason == PROV_REASON_PSK) {
            reason = prov_txt("密码错误，请重新扫码", "Wrong password, scan again");
        } else if (s_prov.fail_reason == PROV_REASON_NOT_FOUND) {
            reason = prov_txt("找不到该网络", "Network not found");
        } else if (s_prov.fail_reason == PROV_REASON_CONNECT_FAIL) {
            reason = prov_txt("连接失败，请重新扫码", "Connect failed, scan again");
        } else {
            reason = prov_txt("连接超时", "Connection timed out");
        }
        if (s_prov.fail_reason_label) {
            lv_label_set_text(s_prov.fail_reason_label, reason);
        }
        s_prov.state = PROV_STATE_FAIL;
        prov_show_page(s_prov.fail_page);
    }
}

static int prov_scan_begin(void)
{
    s_prov.scan_quit = 0;
    s_prov.scan_exited = 0;
    s_prov.conn_quit = 0;
    s_prov.conn_exited = 1;
    s_prov.conn_busy = 0;
    s_prov.rescan_pending = 0;
    s_prov.zxing_dead = 0;
    s_prov.badqr_seen = 0;
    s_prov.cred_found = 0;
    s_prov.cred_ssid[0] = '\0';
    s_prov.cred_pwd[0] = '\0';
    prov_refresh_scan_status();
    prov_show_page(s_prov.scan_page);
    s_prov.state = PROV_STATE_SCAN;
    if (prov_camera_start() != 0) {
        prov_show_toast(prov_txt("相机启动失败", "Camera start failed"));
    }
    if (pthread_create(&s_prov.scan_thread, NULL, prov_scan_worker, NULL) == 0) {
        s_prov.scan_busy = 1;
        (void)pthread_detach(s_prov.scan_thread);
    } else {
        log_warn("provision: scan worker create failed");
        /* Keep the state machine movable: no worker means no frames. */
        s_prov.scan_quit = 1;
        s_prov.scan_exited = 1;
    }
    log_info("provision: scan started");
    return 0;
}

static void prov_restart_scan_cb(lv_event_t *e)
{
    (void)e;
    if (prov_click_is_swipe()) {
        return;
    }
    if (s_prov.state != PROV_STATE_FAIL) {
        return;
    }
    (void)prov_scan_begin();
}

static void prov_anim_y_cb(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, v);
}

/* ---- toast ---- */
static void prov_show_toast(const char *text)
{
    uint32_t now = lv_tick_get();

    if (!s_prov.toast_bg) {
        return;
    }
    if (s_prov.toast_last_show != 0 &&
        now - s_prov.toast_last_show < PROV_TOAST_THROTTLE_MS) {
        return;
    }
    lv_label_set_text(s_prov.toast_label, text);
    lv_obj_remove_flag(s_prov.toast_bg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_prov.toast_bg);
    s_prov.toast_last_show = now;
    s_prov.toast_hide_tick = now + PROV_TOAST_SHOW_MS;
}

/* Cancel the in-flight connect and fall back to the scan page. The connect
 * worker's exit is observed by prov_timer_cb(), which restarts the viewfinder. */
static void prov_abort_to_scan(const char *toast_text)
{
    if (s_prov.state != PROV_STATE_CONNECTING) {
        return;
    }
    log_info("provision: aborting connect and returning to scan");
    s_prov.cred_found = 0;
    s_prov.rescan_pending = 1;
    s_prov.conn_quit = 1;
    if (toast_text) {
        /* Make the popup visible even if a recent toast is being throttled. */
        s_prov.toast_last_show = 0;
        prov_show_toast(toast_text);
    }
}

/* ---- close / teardown ---- */
static void prov_request_close(void)
{
    if (s_prov.state == PROV_STATE_IDLE || s_prov.state == PROV_STATE_CLOSING) {
        return;
    }
    if (s_prov.state == PROV_STATE_SCAN) {
        s_prov.scan_quit = 1;
    } else if (s_prov.state == PROV_STATE_CONNECTING) {
        s_prov.conn_quit = 1;
    }
    lv_obj_add_flag(s_prov.root, LV_OBJ_FLAG_HIDDEN);
    s_prov.state = PROV_STATE_CLOSING;
    log_info("provision: close requested");
}

static void prov_teardown(void)
{
    prov_camera_stop();
#if CONFIG_NETWORK_SUPPORTED
    {
        network_t *network = (network_t *)app_main_get_network();

        if (network && network->wifi && network->wifi->set_status_callback) {
            (void)network->wifi->set_status_callback(NULL);
        }
    }
#endif
    if (s_prov.timer) {
        lv_timer_delete(s_prov.timer);
        s_prov.timer = NULL;
    }
    if (s_prov.root) {
        lv_obj_delete(s_prov.root);
        s_prov.root = NULL;
    }
    s_prov.preview_window = NULL;
    s_prov.scan_page = NULL;
    s_prov.conn_page = NULL;
    s_prov.ok_page = NULL;
    s_prov.fail_page = NULL;
    s_prov.scanline = NULL;
    s_prov.scan_status = NULL;
    s_prov.toast_bg = NULL;
    s_prov.toast_label = NULL;
    s_prov.conn_ssid_label = NULL;
    s_prov.ok_ssid_label = NULL;
    s_prov.ok_ip_label = NULL;
    s_prov.fail_reason_label = NULL;
    s_prov.scan_busy = 0;
    s_prov.conn_busy = 0;
    s_prov.cred_found = 0;
    s_prov.rescan_pending = 0;
    s_prov.conn_result = PROV_CONN_RUNNING;
    s_prov.state = PROV_STATE_IDLE;
    wearable_clock_set_wifi_retry_suspended(0);
    wearable_shade_refresh();
    log_info("provision: teardown done");
}

/* ---- module timer (100ms): drives all transitions on the LVGL thread ---- */
static void prov_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    if (s_prov.toast_hide_tick != 0 && lv_tick_get() >= s_prov.toast_hide_tick) {
        s_prov.toast_hide_tick = 0;
        if (s_prov.toast_bg) {
            lv_obj_add_flag(s_prov.toast_bg, LV_OBJ_FLAG_HIDDEN);
        }
    }

    switch (s_prov.state) {
    case PROV_STATE_SCAN:
        if (s_prov.cred_found) {
            prov_begin_connecting();
        } else if (s_prov.zxing_dead) {
            prov_show_toast(prov_txt("二维码解码不可用", "QR decoder unavailable"));
        } else if (s_prov.badqr_seen) {
            s_prov.badqr_seen = 0;
            prov_show_toast(prov_txt("不是 Wi-Fi 二维码", "Not a Wi-Fi QR code"));
        }
        break;

    case PROV_STATE_CONNECTING:
        /* A second QR decode while connecting (or an explicit open request)
         * aborts the attempt and returns to the viewfinder. */
        if (s_prov.cred_found && !s_prov.rescan_pending) {
            s_prov.cred_found = 0;
            prov_abort_to_scan(prov_txt("识别到新二维码，已取消当前配网",
                                        "New QR detected, cancelling"));
        }
        /* Wait for the scan worker to release its last grab before stopping
         * the camera (grab uses the registered preview client). */
        if (!s_prov.scan_exited) {
            break;
        }
        if (s_prov.rescan_pending) {
            if (s_prov.scan_page &&
                !lv_obj_has_flag(s_prov.scan_page, LV_OBJ_FLAG_HIDDEN)) {
                /* Connect worker was not started yet. */
                s_prov.conn_exited = 1;
            } else if (!s_prov.conn_exited) {
                s_prov.conn_quit = 1;
                break;
            }
            s_prov.rescan_pending = 0;
            s_prov.conn_quit = 0;
            s_prov.conn_busy = 0;
            s_prov.toast_last_show = 0;
            if (prov_scan_begin() == 0) {
                prov_show_toast(prov_txt("已终止当前配网，请重新扫码",
                                         "Cancelled, scan again"));
            }
            break;
        }
        if (s_prov.scan_page && !lv_obj_has_flag(s_prov.scan_page, LV_OBJ_FLAG_HIDDEN)) {
            prov_show_connecting_page();
            break;
        }
        if (s_prov.conn_exited) {
            prov_show_result_pages();
        }
        break;

    case PROV_STATE_OK:
        if (lv_tick_get() - s_prov.ok_tick >= PROV_OK_AUTOCLOSE_MS) {
            prov_request_close();
        }
        break;

    case PROV_STATE_CLOSING:
        if (s_prov.scan_exited && s_prov.conn_exited) {
            prov_teardown();
        }
        break;

    case PROV_STATE_FAIL:
    case PROV_STATE_IDLE:
    default:
        break;
    }
}

/* ---- public API ---- */
int wearable_wifi_provision_is_open(void)
{
    return s_prov.state != PROV_STATE_IDLE;
}

int wearable_wifi_provision_open(lv_obj_t *parent)
{
    if (!parent) {
        return -1;
    }
    if (s_prov.state == PROV_STATE_CLOSING) {
        log_warn("provision: still closing, try again");
        return -1;
    }
    if (s_prov.state == PROV_STATE_CONNECTING) {
        prov_abort_to_scan(prov_txt("正在配网，已取消当前连接",
                                    "Provisioning cancelled, scan again"));
        return 0;
    }
    if (s_prov.state != PROV_STATE_IDLE) {
        return 0;
    }

    memset(&s_prov, 0, sizeof(s_prov));
    s_prov.state = PROV_STATE_SCAN;
    /* No connect worker is running yet; CLOSING waits on both exited flags and
     * would hang forever (camera streaming under a hidden root) when a session
     * closes straight out of the SCAN state. */
    s_prov.conn_exited = 1;

    s_prov.root = lv_obj_create(parent);
    if (!s_prov.root) {
        s_prov.state = PROV_STATE_IDLE;
        return -1;
    }
    lv_obj_remove_style_all(s_prov.root);
    lv_obj_set_size(s_prov.root, PROV_PREVIEW_W, PROV_PREVIEW_W);
    lv_obj_set_pos(s_prov.root, 0, 0);
    lv_obj_set_style_bg_color(s_prov.root, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_prov.root, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_prov.root, LV_OBJ_FLAG_CLICKABLE);

    prov_build_scan_page(s_prov.root);
    prov_build_conn_page(s_prov.root);
    prov_build_ok_page(s_prov.root);
    prov_build_fail_page(s_prov.root);
    prov_enable_event_bubble(s_prov.root);

    if (prov_camera_start() != 0) {
        lv_obj_delete(s_prov.root);
        memset(&s_prov, 0, sizeof(s_prov));
        return -1;
    }
    prov_show_page(s_prov.scan_page);
    prov_refresh_scan_status();

    if (pthread_create(&s_prov.scan_thread, NULL, prov_scan_worker, NULL) == 0) {
        s_prov.scan_busy = 1;
        (void)pthread_detach(s_prov.scan_thread);
    } else {
        log_warn("provision: scan worker create failed");
        s_prov.scan_quit = 1;
        s_prov.scan_exited = 1;
    }

    /* The boot retry loop must not re-issue connect_from_config() with the old
     * credentials while this flow owns the station. */
    wearable_clock_set_wifi_retry_suspended(1);
    s_prov.timer = lv_timer_create(prov_timer_cb, 100, NULL);
    log_info("provision: opened (qr decode via %s)", PROV_ZXING_SO_PATH);
    return 0;
}

int wearable_wifi_provision_on_gesture(gui_shell_gesture_t gesture)
{
    if (gesture == GUI_SHELL_GESTURE_SWIPE_UP) {
        prov_request_close();
    }
    /* Everything is swallowed: the flow owns the whole screen. */
    return 1;
}
