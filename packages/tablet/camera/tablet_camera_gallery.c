// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Nova camera gallery: list/delete photos and videos; view JPEG; play MP4.
 */
#define LOG_TAG "TABLET_CAMERA_GALLERY"

#include "tablet_camera_gallery.h"
#include "tablet_camera_nv12.h"
#include "tablet_camera_storage.h"
#include "tablet_camera_capture.h"

#include "tablet_common.h"
#include "tablet_font.h"
#include "app_main.h"
#include "multimedia.h"
#include "bitmap.h"
#include "log.h"
#include "system_memory.h"

#include "src/draw/lv_image_decoder_private.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define GALLERY_FILE_MAX            128
#define GALLERY_NAME_MAX            64
#define GALLERY_PATH_MAX            320
#define GALLERY_LIST_INPUT_BLOCK_MS 400

/* Palette — unified tokens (design board 2026-12); names kept for call sites */
#define GALLERY_COLOR_BG            TABLET_UI_COLOR_PAGE_BG
#define GALLERY_COLOR_TOPBAR        TABLET_UI_COLOR_PANEL
#define GALLERY_COLOR_CARD          TABLET_UI_COLOR_CARD
#define GALLERY_COLOR_CARD_PRESSED  TABLET_UI_COLOR_ROW_PRESSED
#define GALLERY_COLOR_ACCENT        TABLET_UI_COLOR_ACCENT
#define GALLERY_COLOR_TEXT          TABLET_UI_COLOR_TEXT_MAIN
#define GALLERY_COLOR_TEXT_DIM      TABLET_UI_COLOR_TEXT_DIM
#define GALLERY_COLOR_ICON_DIM      TABLET_UI_COLOR_TEXT_DIM /* inactive icons join text dim */
#define GALLERY_COLOR_BORDER        TABLET_UI_COLOR_BORDER

enum {
    GALLERY_PLAY_STATUS_UNPLAYING = 0,
    GALLERY_PLAY_STATUS_PLAYING = 1,
    GALLERY_PLAY_STATUS_PAUSED  = 2,
    GALLERY_PLAY_STATUS_ENDED   = 3
};

typedef struct {
    char path[GALLERY_PATH_MAX];
    char name[GALLERY_NAME_MAX];
    time_t mtime;
} gallery_item_t;

typedef struct {
    lv_obj_t *root;
    lv_obj_t *list;
    lv_obj_t *parent_hide;
    lv_obj_t *preview_root;
    lv_obj_t *preview_image;
    lv_obj_t *preview_bar;
    lv_timer_t *bar_hide_timer;
    lv_timer_t *nav_timer;
    lv_obj_t *play_img;
    lv_timer_t *play_timer;
    tablet_gallery_type_t tab;
    tablet_gallery_close_cb_t on_close;
    void *user_data;
    gallery_item_t items[GALLERY_FILE_MAX];
    int item_count;
    int preview_item_idx;
    multimedia_t *mm;
    media_player_handle_t player;
    int playing;
    int play_pending;
    uint8_t *play_buf;
    uint32_t play_w;
    uint32_t play_h;
    lv_image_dsc_t play_dsc;
    pthread_mutex_t play_lock;
    /* NV12 trailer playback state */
    FILE *nv12_fp;
    nova_preview_footer_t nv12_footer;
    uint64_t nv12_data_offset;
    pthread_t nv12_play_thread;
    volatile int nv12_play_running;
    uint8_t *nv12_raw_buf;  /* raw frame at footer dims; background thread writes here */
    uint8_t *photo_jpg;
    lv_image_dsc_t photo_dsc;

    /* video playback controls */
    lv_obj_t *video_controls;
    lv_obj_t *play_btn;
    lv_obj_t *progress_bar;
    lv_obj_t *time_label;
    int playing_status;
    long long play_total_time;
    long long play_pos_ms;
    pthread_cond_t play_cond;
    long long pending_seek_ms;
    int pending_seek_tries;

    /* Photo thumbnail grid, one RGB888 thumb decoded per timer tick. */
    lv_obj_t *cell_imgs[GALLERY_FILE_MAX];
    lv_obj_t *cell_ph[GALLERY_FILE_MAX];
    uint8_t *thumb_buf[GALLERY_FILE_MAX];
    lv_image_dsc_t thumb_dsc[GALLERY_FILE_MAX];
    lv_timer_t *thumb_timer;
    int thumb_next;
    int cell_w;
    int cell_h;
} gallery_ctx_t;

static gallery_ctx_t s_gallery;
static uint32_t s_list_block_until_tick;

static void gallery_fill_list(void);
static void event_preview_delete(lv_event_t *e);
static void event_preview_back(lv_event_t *e);
static void event_list_item(lv_event_t *e);
static void event_gallery_back(lv_event_t *e);
static void event_tab_switch(lv_event_t *e);
static void event_preview_tap(lv_event_t *e);
static void event_preview_prev(lv_event_t *e);
static void event_preview_next(lv_event_t *e);
static void event_video_play_cb(lv_event_t *e);
static void event_video_seek_cb(lv_event_t *e);
static void gallery_stop_video_play(void);
static void gallery_preview_controls_show(void);
static int gallery_start_video_play(const char *path);
static void gallery_thumbs_release(void);

static int gallery_top_h(void)
{
    /* Unified top-bar height 48 (was 64). */
    return GUI_SCALE_VER(48);
}

static lv_font_t *gallery_font(void)
{
    lv_font_t *font = tablet_font_get_freetype_font(GUI_SCALE(28));

    if (!font)
        font = tablet_font_get_montserrat_font(GUI_SCALE(26));
    return font;
}

static void gallery_obj_strip_pad(lv_obj_t *obj)
{
    if (!obj)
        return;
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
}

static int starts_with_ci(const char *s, const char *prefix)
{
    size_t n;
    size_t i;

    if (!s || !prefix)
        return 0;
    n = strlen(prefix);
    if (strlen(s) < n)
        return 0;
    for (i = 0; i < n; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i]))
            return 0;
    }
    return 1;
}

static int ends_with_ci(const char *s, const char *suffix)
{
    size_t sl;
    size_t su;
    size_t i;

    if (!s || !suffix)
        return 0;
    sl = strlen(s);
    su = strlen(suffix);
    if (sl < su)
        return 0;
    for (i = 0; i < su; i++) {
        if (tolower((unsigned char)s[sl - su + i]) != tolower((unsigned char)suffix[i]))
            return 0;
    }
    return 1;
}

static int path_is_jpeg(const char *path)
{
    return ends_with_ci(path, ".jpg") || ends_with_ci(path, ".jpeg");
}

static int path_is_mp4(const char *path)
{
    return ends_with_ci(path, ".mp4");
}

static int match_tab(const char *name, tablet_gallery_type_t tab)
{
    if (!name)
        return 0;
    if (tab == TABLET_GALLERY_PHOTO) {
        if (!starts_with_ci(name, TABLET_PHOTO_PREFIX))
            return 0;
        return path_is_jpeg(name);
    }
    if (!starts_with_ci(name, TABLET_VIDEO_PREFIX))
        return 0;
    return path_is_mp4(name);
}

static int cmp_item_desc(const void *a, const void *b)
{
    const gallery_item_t *ia = (const gallery_item_t *)a;
    const gallery_item_t *ib = (const gallery_item_t *)b;

    if (ia->mtime > ib->mtime)
        return -1;
    if (ia->mtime < ib->mtime)
        return 1;
    return 0;
}

static int gallery_frame_is_nv12(const media_frame_pixel_t *frame)
{
    if (!frame || !frame->data[0] || !frame->data[1])
        return 0;
    if (frame->data[2] == NULL)
        return 1;
    /* Interleaved UV uses a full-width stride. Planar U is width/2. */
    return frame->linesize[1] >= frame->width;
}

static void gallery_i420_to_nv12_scaled(const media_frame_pixel_t *frame,
                                        uint8_t *dst, uint32_t dw, uint32_t dh)
{
    uint32_t sw = (uint32_t)frame->width;
    uint32_t sh = (uint32_t)frame->height;
    uint32_t vis_w;
    uint32_t y;
    const uint8_t *ys = frame->data[0];
    const uint8_t *us;
    const uint8_t *vs;
    int y_stride = frame->linesize[0];
    int u_stride;
    int v_stride;
    int nv12 = gallery_frame_is_nv12(frame);
    uint8_t *yd = dst;
    uint8_t *uv = dst + dw * dh;

    if (nv12) {
        us = frame->data[1];
        vs = NULL;
        u_stride = frame->linesize[1] > 0 ? frame->linesize[1] : (int)sw;
        v_stride = 0;
    } else {
        /* Software decoder is I420 (U then V). Hardware NV12 is handled above
         * and matches the live preview, which is already the right order. */
        us = frame->data[1];
        vs = frame->data[2];
        u_stride = frame->linesize[1];
        v_stride = frame->linesize[2];
    }

    if (!ys || !us || sw < 2 || sh < 2 || dw < 2 || dh < 2)
        return;
    if (!nv12 && !vs)
        return;
    if (y_stride <= 0)
        y_stride = (int)sw;
    if (!nv12 && u_stride <= 0)
        u_stride = (int)(sw / 2u);
    if (!nv12 && v_stride <= 0)
        v_stride = (int)(sw / 2u);
    vis_w = sw;

    for (y = 0; y < dh; y++) {
        uint32_t sy = y * sh / dh;
        uint32_t x;

        for (x = 0; x < dw; x++) {
            uint32_t sx = x * vis_w / dw;

            yd[y * dw + x] = ys[sy * (uint32_t)y_stride + sx];
        }
    }
    for (y = 0; y < dh / 2; y++) {
        uint32_t sy = (y * 2) * sh / dh;
        uint32_t x;

        if (sy >= sh)
            sy = sh - 1;
        sy /= 2;
        for (x = 0; x < dw / 2; x++) {
            uint32_t sx = (x * 2) * vis_w / dw;

            if (sx >= sw)
                sx = sw - 1;
            sx /= 2;
            if (nv12) {
                const uint8_t *pair = us + sy * (uint32_t)u_stride + sx * 2u;

                uv[(y * (dw / 2) + x) * 2] = pair[0];
                uv[(y * (dw / 2) + x) * 2 + 1] = pair[1];
            } else {
                uv[(y * (dw / 2) + x) * 2] = us[sy * (uint32_t)u_stride + sx];
                uv[(y * (dw / 2) + x) * 2 + 1] = vs[sy * (uint32_t)v_stride + sx];
            }
        }
    }
}

static void gallery_time_label_update(long long pos_ms, long long dur_ms)
{
    char buf[28];

    if (!s_gallery.time_label || !lv_obj_is_valid(s_gallery.time_label))
        return;
    if (dur_ms <= 0 || pos_ms < 0)
        return;
    lv_snprintf(buf, sizeof(buf), "%02lld:%02lld / %02lld:%02lld",
                pos_ms / 60000, pos_ms / 1000 % 60, dur_ms / 60000, dur_ms / 1000 % 60);
    if (lv_strcmp(lv_label_get_text(s_gallery.time_label), buf) != 0)
        lv_label_set_text(s_gallery.time_label, buf);
}

static void gallery_play_timer_cb(lv_timer_t *t)
{
    (void)t;
    int status;
    long long pos_ms;
    long long total_time;
    pthread_mutex_lock(&s_gallery.play_lock);
    status = s_gallery.playing_status;
    pos_ms = s_gallery.play_pos_ms;
    total_time = s_gallery.play_total_time;

    if (s_gallery.play_pending && s_gallery.play_img && s_gallery.play_buf) {
        s_gallery.play_pending = 0;
        lv_image_set_src(s_gallery.play_img, &s_gallery.play_dsc);
        lv_obj_invalidate(s_gallery.play_img);
    }
    pthread_mutex_unlock(&s_gallery.play_lock);

    /* The player may not accept a seek right after start: retry on later ticks. */
    if (s_gallery.pending_seek_ms >= 0 && s_gallery.mm && s_gallery.mm->player &&
        s_gallery.mm->player->seek && s_gallery.player) {
        if (s_gallery.mm->player->seek(s_gallery.player, s_gallery.pending_seek_ms) == 0) {
            s_gallery.pending_seek_ms = -1;
        } else if (++s_gallery.pending_seek_tries > 30) {
            log_warn("gallery: seek to %lldms gave up", s_gallery.pending_seek_ms);
            s_gallery.pending_seek_ms = -1;
        }
    }

    if (s_gallery.play_btn && lv_obj_is_valid(s_gallery.play_btn)) {
        lv_obj_t *lb = lv_obj_get_child(s_gallery.play_btn, 0);
        const char *sym = (status == GALLERY_PLAY_STATUS_PLAYING) ?
                          LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;

        if (lb && lv_strcmp(lv_label_get_text(lb), sym) != 0)
            lv_label_set_text(lb, sym);
    }

    if (s_gallery.progress_bar && lv_obj_is_valid(s_gallery.progress_bar) &&
        total_time > 0 && pos_ms >= 0 && !lv_slider_is_dragged(s_gallery.progress_bar)) {
        if (pos_ms > total_time)
            pos_ms = total_time;
        lv_slider_set_value(s_gallery.progress_bar, (int32_t)pos_ms, LV_ANIM_OFF);
        gallery_time_label_update(pos_ms, total_time);
    }
}

/* Scale NV12 to NV12. Same layout as live preview, so red stays red. */
static void gallery_nv12_scaled(const uint8_t *src, uint32_t sw, uint32_t sh,
                                uint8_t *dst, uint32_t dw, uint32_t dh)
{
    const uint8_t *sy;
    const uint8_t *suv;
    uint8_t *dy;
    uint8_t *duv;
    uint32_t vis_w;
    uint32_t x, y;

    if (!src || !dst || sw < 4 || sh < 2 || dw < 2 || dh < 2)
        return;

    vis_w = sw;

    sy = src;
    suv = src + (size_t)sw * sh;
    dy = dst;
    duv = dst + (size_t)dw * dh;

    for (y = 0; y < dh; y++) {
        uint32_t ry = y * sh / dh;

        for (x = 0; x < dw; x++) {
            uint32_t rx = x * vis_w / dw;

            dy[(size_t)y * dw + x] = sy[(size_t)ry * sw + rx];
        }
    }
    for (y = 0; y < dh / 2u; y++) {
        uint32_t ry = (y * 2u) * sh / dh;

        ry /= 2u;
        for (x = 0; x < dw / 2u; x++) {
            uint32_t rx = (x * 2u) * vis_w / dw;
            const uint8_t *pair;

            rx = (rx / 2u) * 2u;
            pair = suv + (size_t)ry * sw + rx;
            duv[((size_t)y * (dw / 2u) + x) * 2u] = pair[0];
            duv[((size_t)y * (dw / 2u) + x) * 2u + 1u] = pair[1];
        }
    }
}

static void *gallery_nv12_player_thread(void *arg)
{
    uint32_t sleep_us;

    (void)arg;

    while (s_gallery.nv12_play_running) {
        size_t frame_bytes;
        size_t n;

        if (!s_gallery.nv12_fp || !s_gallery.nv12_raw_buf) {
            usleep(20000);
            continue;
        }

        /* Sleep while paused or ended. */
        pthread_mutex_lock(&s_gallery.play_lock);
        while (s_gallery.nv12_play_running &&
               s_gallery.playing_status != GALLERY_PLAY_STATUS_PLAYING)
            pthread_cond_wait(&s_gallery.play_cond, &s_gallery.play_lock);
        pthread_mutex_unlock(&s_gallery.play_lock);
        if (!s_gallery.nv12_play_running)
            break;

        frame_bytes = nova_nv12_frame_size(s_gallery.nv12_footer.width,
                                           s_gallery.nv12_footer.height);
        pthread_mutex_lock(&s_gallery.play_lock);
        n = fread(s_gallery.nv12_raw_buf, 1, frame_bytes, s_gallery.nv12_fp);
        if (n < frame_bytes) {
            s_gallery.playing_status = GALLERY_PLAY_STATUS_ENDED;
            s_gallery.play_pos_ms = s_gallery.play_total_time;
            pthread_mutex_unlock(&s_gallery.play_lock);
            continue;
        }

        long long fpos = ftell(s_gallery.nv12_fp);
        long long idx  = (fpos - (long long)s_gallery.nv12_data_offset) / (long long)frame_bytes;
        int fps = s_gallery.nv12_footer.fps > 0 ? s_gallery.nv12_footer.fps : 30;
        s_gallery.play_pos_ms = idx * 1000 / fps;
        pthread_mutex_unlock(&s_gallery.play_lock);

        if (s_gallery.play_buf && s_gallery.play_w && s_gallery.play_h) {
            gallery_nv12_scaled(s_gallery.nv12_raw_buf,
                                s_gallery.nv12_footer.width, s_gallery.nv12_footer.height,
                                s_gallery.play_buf, s_gallery.play_w, s_gallery.play_h);
            pthread_mutex_lock(&s_gallery.play_lock);
            s_gallery.play_pending = 1;
            pthread_mutex_unlock(&s_gallery.play_lock);
        }

        sleep_us = s_gallery.nv12_footer.fps > 0 ?
                   1000000u / s_gallery.nv12_footer.fps : 66666u;
        usleep(sleep_us);
    }

    return NULL;
}

static void gallery_video_show_cb(int play_handle, media_frame_pixel_t *frame, void *user)
{
    (void)play_handle;
    (void)user;
    if (!s_gallery.playing || !frame || frame->data_count < 2)
        return;
    if (!frame->data[0] || !frame->data[1])
        return;
    if (!gallery_frame_is_nv12(frame) && !frame->data[2])
        return;
    if (frame->width <= 0 || frame->height <= 0)
        return;

    pthread_mutex_lock(&s_gallery.play_lock);
    if (s_gallery.play_buf && s_gallery.play_w && s_gallery.play_h) {
        gallery_i420_to_nv12_scaled(frame, s_gallery.play_buf, s_gallery.play_w, s_gallery.play_h);
        s_gallery.play_pending = 1;
    }

    if (frame->pts > 0)
        s_gallery.play_pos_ms = frame->pts;
    pthread_mutex_unlock(&s_gallery.play_lock);
}

static void gallery_stop_video_play(void)
{
    if (s_gallery.play_timer) {
        lv_timer_delete(s_gallery.play_timer);
        s_gallery.play_timer = NULL;
    }
    s_gallery.playing = 0;
    s_gallery.play_pending = 0;
    s_gallery.playing_status = GALLERY_PLAY_STATUS_UNPLAYING;
    s_gallery.play_total_time = 0;
    s_gallery.play_pos_ms = 0;
    s_gallery.pending_seek_ms = -1;
    s_gallery.pending_seek_tries = 0;

    /* Stop NV12 background player thread before touching shared state */
    if (s_gallery.nv12_play_running) {
        pthread_mutex_lock(&s_gallery.play_lock);
        s_gallery.nv12_play_running = 0;
        pthread_cond_broadcast(&s_gallery.play_cond);
        pthread_mutex_unlock(&s_gallery.play_lock);
        pthread_join(s_gallery.nv12_play_thread, NULL);
    }

    if (s_gallery.mm && s_gallery.mm->player && s_gallery.player) {
        s_gallery.mm->player->set_video_show_callback(s_gallery.player, NULL, NULL);
        s_gallery.mm->player->stop(s_gallery.player);
        s_gallery.mm->player->destroy(s_gallery.player);
        s_gallery.player = NULL;
    }
    if (s_gallery.nv12_fp) {
        fclose(s_gallery.nv12_fp);
        s_gallery.nv12_fp = NULL;
    }
    if (s_gallery.nv12_raw_buf) {
        system_free(s_gallery.nv12_raw_buf);
        s_gallery.nv12_raw_buf = NULL;
    }
    memset(&s_gallery.nv12_footer, 0, sizeof(s_gallery.nv12_footer));
    s_gallery.nv12_data_offset = 0;
    if (s_gallery.play_img && lv_obj_is_valid(s_gallery.play_img))
        lv_image_set_src(s_gallery.play_img, NULL);
    if (s_gallery.play_buf) {
        bitmap_buffer_free(s_gallery.play_buf);
        s_gallery.play_buf = NULL;
    }
    memset(&s_gallery.play_dsc, 0, sizeof(s_gallery.play_dsc));
    s_gallery.play_w = 0;
    s_gallery.play_h = 0;
}

static void gallery_close_preview(void)
{
    gallery_stop_video_play();
    s_gallery.preview_item_idx = -1;
    if (s_gallery.nav_timer) {
        lv_timer_delete(s_gallery.nav_timer);
        s_gallery.nav_timer = NULL;
    }
    if (s_gallery.bar_hide_timer) {
        lv_timer_delete(s_gallery.bar_hide_timer);
        s_gallery.bar_hide_timer = NULL;
    }
    if (s_gallery.preview_root) {
        lv_obj_delete(s_gallery.preview_root);
        s_gallery.preview_root = NULL;
        s_gallery.preview_image = NULL;
        s_gallery.preview_bar = NULL;
        s_gallery.play_img = NULL;
        s_gallery.video_controls = NULL;
        s_gallery.play_btn = NULL;
        s_gallery.progress_bar = NULL;
        s_gallery.time_label = NULL;
    }
    if (s_gallery.photo_jpg) {
        free(s_gallery.photo_jpg);
        s_gallery.photo_jpg = NULL;
    }
    memset(&s_gallery.photo_dsc, 0, sizeof(s_gallery.photo_dsc));
}

static void gallery_close_all(void)
{
    gallery_close_preview();
    gallery_thumbs_release();
    if (s_gallery.root) {
        lv_obj_delete(s_gallery.root);
        s_gallery.root = NULL;
    }
    if (s_gallery.parent_hide)
        lv_obj_remove_flag(s_gallery.parent_hide, LV_OBJ_FLAG_HIDDEN);
    if (s_gallery.on_close)
        s_gallery.on_close(s_gallery.user_data);
    s_list_block_until_tick = 0;
    pthread_mutex_destroy(&s_gallery.play_lock);
    pthread_cond_destroy(&s_gallery.play_cond);
    memset(&s_gallery, 0, sizeof(s_gallery));
    pthread_mutex_init(&s_gallery.play_lock, NULL);
    pthread_cond_init(&s_gallery.play_cond, NULL);
}

static void preview_close_defer_cb(lv_timer_t *t)
{
    lv_timer_delete(t);
    gallery_close_preview();
}

static void gallery_schedule_preview_close(void)
{
    lv_timer_t *tm;

    s_list_block_until_tick = lv_tick_get() + GALLERY_LIST_INPUT_BLOCK_MS;
    tm = lv_timer_create(preview_close_defer_cb, 50, NULL);
    if (tm)
        lv_timer_set_repeat_count(tm, 1);
}

static int gallery_scan(tablet_gallery_type_t tab)
{
    char dir[GALLERY_PATH_MAX];
    DIR *d;
    struct dirent *ent;
    const char *subdir = (tab == TABLET_GALLERY_PHOTO) ? TABLET_PHOTO_SUBDIR : TABLET_RECORD_SUBDIR;

    s_gallery.item_count = 0;
    /* Listing only reads; a read-only card must still show saved files. */
    if (tablet_album_subdir_path(subdir, dir, sizeof(dir)) != 0)
        return 0;

    d = opendir(dir);
    if (!d)
        return 0;

    while ((ent = readdir(d)) != NULL && s_gallery.item_count < GALLERY_FILE_MAX) {
        char full[GALLERY_PATH_MAX];
        struct stat st;

        if (ent->d_name[0] == '.')
            continue;
        if (!match_tab(ent->d_name, tab))
            continue;
        if (snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name) >= (int)sizeof(full))
            continue;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        snprintf(s_gallery.items[s_gallery.item_count].path,
                 sizeof(s_gallery.items[s_gallery.item_count].path), "%s", full);
        snprintf(s_gallery.items[s_gallery.item_count].name,
                 sizeof(s_gallery.items[s_gallery.item_count].name), "%s", ent->d_name);
        s_gallery.items[s_gallery.item_count].mtime = st.st_mtime;
        s_gallery.item_count++;
    }
    closedir(d);

    if (s_gallery.item_count > 1)
        qsort(s_gallery.items, (size_t)s_gallery.item_count, sizeof(gallery_item_t), cmp_item_desc);
    return s_gallery.item_count;
}

/* Full-screen transparent control layer: bottom Delete/Back pills + side
 * prev/next arrows. Hidden by default; a tap anywhere shows it for 3 s. */
static lv_obj_t *gallery_create_preview_action_bar(lv_obj_t *parent)
{
    lv_obj_t *bar = lv_obj_create(parent);

    gallery_obj_strip_pad(bar);
    lv_obj_set_size(bar, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    /* Tapping the controls layer itself keeps it on screen. */
    lv_obj_add_event_cb(bar, event_preview_tap, LV_EVENT_CLICKED, NULL);
    s_gallery.preview_bar = bar;
    return bar;
}

/* Round prev/next button. Icon-only: keep the default symbol font (FreeType
 * Chinese.ttf has no FontAwesome range), do not apply gallery_font(). */
static lv_obj_t *gallery_make_icon_btn(lv_obj_t *parent, const char *sym, int size,
                                       lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lb;

    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, size / 2, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_40, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_30, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lb = lv_label_create(btn);
    lv_label_set_text(lb, sym);
    lv_obj_set_style_text_color(lb, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_font(lb, tablet_font_get_montserrat_font(GUI_SCALE_VER(size*0.75)), 0);
    lv_obj_center(lb);
    return btn;
}

static int gallery_player_replay(void)
{
    multimedia_t *mm = s_gallery.mm;

    if (!mm || !mm->player || !s_gallery.player)
        return -1;
    if (mm->player->start(s_gallery.player) != 0)
        return -1;
    if (mm->player->set_video_show_callback)
        mm->player->set_video_show_callback(s_gallery.player, gallery_video_show_cb, NULL);

    pthread_mutex_lock(&s_gallery.play_lock);
    s_gallery.playing_status = GALLERY_PLAY_STATUS_PLAYING;
    s_gallery.play_pos_ms = 0;
    s_gallery.pending_seek_ms = -1;
    s_gallery.pending_seek_tries = 0;
    pthread_mutex_unlock(&s_gallery.play_lock);
    return 0;
}

static void gallery_create_video_controls(lv_obj_t *bar)
{
    lv_obj_t *row, *btn, *mid;
    int row_h = GUI_SCALE_VER(64);

    if (s_gallery.video_controls && lv_obj_is_valid(s_gallery.video_controls))
        return;
    row = lv_obj_create(bar);
    gallery_obj_strip_pad(row);
    lv_obj_set_size(row, lv_pct(100), row_h);
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, -TABLET_HOME_BAR_H);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    s_gallery.video_controls = row;

    btn = gallery_make_icon_btn(row, LV_SYMBOL_PAUSE, GUI_SCALE_VER(44), event_video_play_cb);
    s_gallery.play_btn = btn;
    lv_obj_align(btn, LV_ALIGN_LEFT_MID, GUI_SCALE(12), 0);

    btn = gallery_make_icon_btn(row, LV_SYMBOL_TRASH, GUI_SCALE_VER(44), event_preview_delete);
    lv_obj_align(btn, LV_ALIGN_RIGHT_MID, -GUI_SCALE(12), 0);

    mid = lv_obj_create(row);
    gallery_obj_strip_pad(mid);
    lv_obj_set_size(mid, lv_pct(85), GUI_SCALE_VER(48));
    lv_obj_align(mid, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_opa(mid, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(mid, LV_OBJ_FLAG_SCROLLABLE);

    if (!s_gallery.nv12_fp) {
        s_gallery.time_label = lv_label_create(mid);
        lv_label_set_text(s_gallery.time_label, "00:00 / 00:00");
        lv_obj_set_style_text_color(s_gallery.time_label, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_font(s_gallery.time_label,
                               tablet_font_get_freetype_font(GUI_SCALE_VER(20)), 0);
        lv_obj_align(s_gallery.time_label, LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_add_flag(s_gallery.time_label, LV_OBJ_FLAG_HIDDEN);
    }
    s_gallery.progress_bar = lv_slider_create(mid);
    lv_obj_set_width(s_gallery.progress_bar, lv_pct(100));
    lv_obj_set_height(s_gallery.progress_bar, GUI_SCALE_VER(3));
    lv_obj_align(s_gallery.progress_bar, LV_ALIGN_BOTTOM_MID, 0, -GUI_SCALE_VER(12));
    /* Larger knob + taller hit band so the thin 3 px track is easy to drag. */
    lv_obj_set_style_pad_all(s_gallery.progress_bar, GUI_SCALE_VER(6), LV_PART_KNOB);
    lv_obj_set_style_radius(s_gallery.progress_bar, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    /* Do not grow the knob while pressed (default theme's LV_STATE_PRESSED grow). */
    lv_obj_set_style_transform_width(s_gallery.progress_bar, 0, LV_PART_KNOB | LV_STATE_PRESSED);
    lv_obj_set_style_transform_height(s_gallery.progress_bar, 0, LV_PART_KNOB | LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(s_gallery.progress_bar, GUI_SCALE_VER(16));
    lv_obj_set_style_bg_color(s_gallery.progress_bar, lv_color_hex(0xffffff), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_gallery.progress_bar, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_bg_color(s_gallery.progress_bar, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_gallery.progress_bar, LV_OPA_30, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_gallery.progress_bar, lv_color_hex(0xffffff), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_gallery.progress_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_slider_set_range(s_gallery.progress_bar, 0, 100);
    lv_slider_set_value(s_gallery.progress_bar, 0, LV_ANIM_OFF);
    lv_obj_add_event_cb(s_gallery.progress_bar, event_video_seek_cb,
                        LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_gallery.progress_bar, event_video_seek_cb,
                        LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_gallery.progress_bar, event_video_seek_cb,
                        LV_EVENT_PRESSING, NULL);
    lv_obj_add_flag(s_gallery.progress_bar, LV_OBJ_FLAG_HIDDEN);
}

static void gallery_add_preview_actions(lv_obj_t *bar)
{
    int nav_size = GUI_SCALE_VER(64);
    lv_obj_t *del;

    if (s_gallery.tab == TABLET_GALLERY_PHOTO) {
        del = gallery_make_icon_btn(bar, LV_SYMBOL_TRASH, GUI_SCALE_VER(48),
                                    event_preview_delete);
        lv_obj_align(del, LV_ALIGN_BOTTOM_RIGHT, -GUI_SCALE(12), -GUI_SCALE(12));
    } else {
        gallery_create_video_controls(bar);
    }

    /* Side arrows for prev/next; only useful with more than one item. */
    if (s_gallery.item_count > 1) {
        lv_obj_t *prev = gallery_make_icon_btn(bar, LV_SYMBOL_LEFT, nav_size,
                                               event_preview_prev);
        lv_obj_t *next = gallery_make_icon_btn(bar, LV_SYMBOL_RIGHT, nav_size,
                                               event_preview_next);

        lv_obj_align(prev, LV_ALIGN_LEFT_MID, GUI_SCALE(10), 0);
        lv_obj_align(next, LV_ALIGN_RIGHT_MID, -GUI_SCALE(10), 0);
        /* On the first item prev is inert: dim it and make it unpressable. */
        if (s_gallery.preview_item_idx <= 0) {
            lv_obj_set_style_opa(prev, LV_OPA_30, 0);
            lv_obj_clear_flag(prev, LV_OBJ_FLAG_CLICKABLE);
        }
    }
}

static void gallery_preview_bar_hide_cb(lv_timer_t *t)
{
    lv_timer_delete(t);
    s_gallery.bar_hide_timer = NULL;
    if (s_gallery.preview_bar && lv_obj_is_valid(s_gallery.preview_bar))
        lv_obj_add_flag(s_gallery.preview_bar, LV_OBJ_FLAG_HIDDEN);
}

/* Show controls (re)arm the 3 s auto-hide. */
static void gallery_preview_controls_show(void)
{
    if (!s_gallery.preview_bar || !lv_obj_is_valid(s_gallery.preview_bar))
        return;
    lv_obj_remove_flag(s_gallery.preview_bar, LV_OBJ_FLAG_HIDDEN);
    if (s_gallery.bar_hide_timer) {
        lv_timer_reset(s_gallery.bar_hide_timer);
    } else {
        s_gallery.bar_hide_timer = lv_timer_create(gallery_preview_bar_hide_cb, 3000, NULL);
        lv_timer_set_repeat_count(s_gallery.bar_hide_timer, 1);
    }
}

static void event_preview_tap(lv_event_t *e)
{
    (void)e;
    gallery_preview_controls_show();
}

static void event_video_play_cb(lv_event_t *e)
{
    (void)e;
    if (!s_gallery.playing)
        return;
    if (s_gallery.nv12_fp) {
        pthread_mutex_lock(&s_gallery.play_lock);
        if (s_gallery.playing_status == GALLERY_PLAY_STATUS_PLAYING) {
            s_gallery.playing_status = GALLERY_PLAY_STATUS_PAUSED;
        } else {
            if (s_gallery.playing_status == GALLERY_PLAY_STATUS_ENDED) {
                fseek(s_gallery.nv12_fp, (long)s_gallery.nv12_data_offset, SEEK_SET);
                s_gallery.play_pos_ms = 0;
            }
            s_gallery.playing_status = GALLERY_PLAY_STATUS_PLAYING;
            pthread_cond_signal(&s_gallery.play_cond);
        }
        pthread_mutex_unlock(&s_gallery.play_lock);
    } else if (s_gallery.playing_status == GALLERY_PLAY_STATUS_ENDED) {
        if (gallery_player_replay() != 0)
            show_toast_note(lan("Play failed"), 2000, 1);
    } else if (s_gallery.playing_status == GALLERY_PLAY_STATUS_PAUSED) {
        s_gallery.mm->player->resume(s_gallery.player);
        s_gallery.playing_status = GALLERY_PLAY_STATUS_PLAYING;
    } else {
        s_gallery.mm->player->pause(s_gallery.player);
        s_gallery.playing_status = GALLERY_PLAY_STATUS_PAUSED;
    }
    gallery_preview_controls_show();
}

static void event_video_seek_cb(lv_event_t *e)
{
    long long ms;
    lv_obj_t *slider = lv_event_get_target(e);
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_PRESSING) {
        gallery_preview_controls_show();
        return;
    }

    if (!s_gallery.playing || s_gallery.play_total_time <= 0)
        return;

    ms = (long long)lv_slider_get_value(slider);
    if (ms > s_gallery.play_total_time)
        ms = s_gallery.play_total_time;

    if (code == LV_EVENT_VALUE_CHANGED) {
        if (lv_slider_is_dragged(slider))
            gallery_time_label_update(ms, s_gallery.play_total_time);
        return;
    }

    if (s_gallery.nv12_fp) {
        size_t frame_size = nova_nv12_frame_size(s_gallery.nv12_footer.width,
                                                 s_gallery.nv12_footer.height);
        long long frame_index = s_gallery.nv12_footer.fps > 0 ?
                                ms * s_gallery.nv12_footer.fps / 1000 : 0;

        if (frame_index >= s_gallery.nv12_footer.n_frames)
            frame_index = s_gallery.nv12_footer.n_frames ? s_gallery.nv12_footer.n_frames - 1 : 0;

        pthread_mutex_lock(&s_gallery.play_lock);
        fseek(s_gallery.nv12_fp,
              (long)(s_gallery.nv12_data_offset + (uint64_t)frame_index * frame_size), SEEK_SET);
        s_gallery.play_pos_ms = ms;
        s_gallery.playing_status = GALLERY_PLAY_STATUS_PLAYING;
        pthread_cond_signal(&s_gallery.play_cond);
        pthread_mutex_unlock(&s_gallery.play_lock);
    } else if (s_gallery.mm && s_gallery.mm->player && s_gallery.player &&
               s_gallery.mm->player->seek) {
        if (s_gallery.playing_status == GALLERY_PLAY_STATUS_ENDED) {
            int idx = s_gallery.preview_item_idx;

            if (idx >= 0 && idx < s_gallery.item_count)
                gallery_start_video_play(s_gallery.items[idx].path);
        }

        s_gallery.pending_seek_ms = ms;
        s_gallery.pending_seek_tries = 0;
    }
}

static void gallery_show_photo_preview(const char *path, int idx)
{
    lv_obj_t *img;
    lv_obj_t *action_bar;
    char fs_path[GALLERY_PATH_MAX + 8];
    lv_display_t *disp = lv_display_get_default();

    gallery_close_preview();
    /* Set before the UI builds: the prev/next arrows dim themselves from it. */
    s_gallery.preview_item_idx = idx;

    s_gallery.preview_root = lv_obj_create(lv_display_get_screen_active(disp));
    gallery_obj_strip_pad(s_gallery.preview_root);
    lv_obj_set_size(s_gallery.preview_root, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_gallery.preview_root, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_gallery.preview_root, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_gallery.preview_root, LV_OBJ_FLAG_SCROLLABLE);

    /* Full-bleed like video playback; CONTAIN letterboxes on black and the
     * action bar floats over the bottom. */
    img = lv_image_create(s_gallery.preview_root);
    s_gallery.preview_image = img;
    lv_obj_set_size(img, lv_pct(100), lv_pct(100));
    lv_obj_align(img, LV_ALIGN_TOP_MID, 0, 0);

    {
        void *sub = NULL;
        size_t sub_len = 0;
        unsigned sub_w = 0;
        unsigned sub_h = 0;

        if (tablet_camera_photo_load_sub(path, &sub, &sub_len, &sub_w, &sub_h) == 0 &&
            sub && sub_w > 0 && sub_h > 0) {
            s_gallery.photo_jpg = (uint8_t *)sub;
            memset(&s_gallery.photo_dsc, 0, sizeof(s_gallery.photo_dsc));
            s_gallery.photo_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
            s_gallery.photo_dsc.header.cf = LV_COLOR_FORMAT_RGB888;
            s_gallery.photo_dsc.header.w = (uint16_t)sub_w;
            s_gallery.photo_dsc.header.h = (uint16_t)sub_h;
            /* RGB888 row stride; without it LVGL mis-addresses every line. */
            s_gallery.photo_dsc.header.stride = (uint16_t)(sub_w * 3u);
            s_gallery.photo_dsc.data = s_gallery.photo_jpg;
            s_gallery.photo_dsc.data_size = (uint32_t)sub_len;
            lv_image_set_src(img, &s_gallery.photo_dsc);
            log_info("gallery: photo sub jpeg %ux%u", sub_w, sub_h);
        } else {
            snprintf(fs_path, sizeof(fs_path), "%c:%s", LV_FS_STDIO_LETTER, path);
            lv_image_set_src(img, fs_path);
        }
    }
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CONTAIN);

    /* Taps anywhere (controls hidden) bring the controls back. */
    lv_obj_add_event_cb(s_gallery.preview_root, event_preview_tap, LV_EVENT_CLICKED, NULL);

    action_bar = gallery_create_preview_action_bar(s_gallery.preview_root);
    gallery_add_preview_actions(action_bar);
    gallery_preview_controls_show();
    tablet_create_home_bar(s_gallery.preview_root, event_preview_back, NULL);
}

static int gallery_check_nv12_trailer(const char *path,
                                      nova_preview_footer_t *out_footer,
                                      uint64_t *out_data_offset)
{
    FILE *fp;
    long file_size;
    nova_preview_footer_t f;
    uint64_t expected_data;

    fp = fopen(path, "rb");
    if (!fp)
        return -1;

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return -1;
    }
    file_size = ftell(fp);
    if (file_size < (long)sizeof(nova_preview_footer_t)) {
        fclose(fp);
        return -1;
    }

    if (fseek(fp, -(long)sizeof(nova_preview_footer_t), SEEK_END) != 0) {
        fclose(fp);
        return -1;
    }
    if (fread(&f, 1, sizeof(f), fp) != sizeof(f)) {
        fclose(fp);
        return -1;
    }
    fclose(fp);

    if (memcmp(f.magic, NOVA_PREVIEW_MAGIC, 8) != 0)
        return -1;
    if (f.width == 0 || f.height == 0 || f.n_frames == 0 || f.fps == 0)
        return -1;

    expected_data = (uint64_t)f.n_frames * nova_nv12_frame_size(f.width, f.height);
    if (f.data_size != expected_data)
        return -1;
    if ((uint64_t)file_size < f.data_size + sizeof(nova_preview_footer_t))
        return -1;

    *out_footer = f;
    *out_data_offset = (uint64_t)file_size - f.data_size - sizeof(nova_preview_footer_t);
    return 0;
}

static void gallery_grid_cell_size(void)
{
    lv_display_t *disp = lv_display_get_default();
    int w = disp ? (int)lv_display_get_horizontal_resolution(disp) : LV_HOR_RES;
    int cw = (w - GUI_SCALE(12) * 2 - GUI_SCALE(10) * 2) / 3;

    cw &= ~1;
    s_gallery.cell_w = cw;
    s_gallery.cell_h = (cw * 3 / 5) & ~1;
}

/* Nearest-neighbor RGB888 downscale; stride is in bytes. */
static void gallery_rgb888_downscale(const uint8_t *src, int sw, int sh, int stride,
                                     uint8_t *dst, int dw, int dh)
{
    int x;
    int y;

    for (y = 0; y < dh; y++) {
        const uint8_t *srow = src + (size_t)(y * sh / dh) * stride;
        uint8_t *drow = dst + (size_t)y * dw * 3;

        for (x = 0; x < dw; x++) {
            const uint8_t *p = srow + (size_t)(x * sw / dw) * 3;

            drow[x * 3] = p[0];
            drow[x * 3 + 1] = p[1];
            drow[x * 3 + 2] = p[2];
        }
    }
}

static void gallery_thumb_store(int idx, uint8_t *buf, uint32_t tw, uint32_t th)
{
    lv_image_dsc_t *d = &s_gallery.thumb_dsc[idx];

    s_gallery.thumb_buf[idx] = buf;
    memset(d, 0, sizeof(*d));
    d->header.magic = LV_IMAGE_HEADER_MAGIC;
    d->header.cf = LV_COLOR_FORMAT_RGB888;
    d->header.w = (uint16_t)tw;
    d->header.h = (uint16_t)th;
    d->header.stride = (uint16_t)(tw * 3u);
    d->data = buf;
    d->data_size = tw * th * 3u;
}

static int gallery_thumb_decode_photo(const char *path, int idx)
{
    void *sub = NULL;
    size_t sub_len = 0;
    unsigned sw = 0;
    unsigned sh = 0;
    lv_image_dsc_t jpeg_dsc;
    lv_image_decoder_dsc_t dsc;
    lv_image_decoder_args_t args;
    const lv_draw_buf_t *decoded;
    uint32_t tw;
    uint32_t th;
    int ret = -1;

    tw = (uint32_t)((s_gallery.cell_w / 2) & ~1);
    th = (uint32_t)((s_gallery.cell_h / 2) & ~1);
    if (tw < 2 || th < 2)
        return -1;
    if (tablet_camera_photo_load_sub(path, &sub, &sub_len, &sw, &sh) != 0 || !sub)
        return -1;

    memset(&jpeg_dsc, 0, sizeof(jpeg_dsc));
    jpeg_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    jpeg_dsc.header.cf = LV_COLOR_FORMAT_RGB888;
    jpeg_dsc.header.w = (uint16_t)sw;
    jpeg_dsc.header.h = (uint16_t)sh;
    jpeg_dsc.data = sub;
    jpeg_dsc.data_size = (uint32_t)sub_len;

    /* no_cache: the full-size decode exceeds LV_CACHE_DEF_SIZE anyway and
     * the small thumb is kept on our side. */
    memset(&args, 0, sizeof(args));
    args.no_cache = 1;
    memset(&dsc, 0, sizeof(dsc));
    if (lv_image_decoder_open(&dsc, &jpeg_dsc, &args) != LV_RESULT_OK || !dsc.decoded)
        goto out;

    decoded = dsc.decoded;
    if (decoded->header.cf == LV_COLOR_FORMAT_RGB888 &&
        decoded->header.w >= 2 && decoded->header.h >= 2) {
        uint8_t *out = (uint8_t *)system_malloc((size_t)tw * th * 3u);

        if (out) {
            gallery_rgb888_downscale(decoded->data,
                                     (int)decoded->header.w, (int)decoded->header.h,
                                     (int)decoded->header.stride,
                                     out, (int)tw, (int)th);
            gallery_thumb_store(idx, out, tw, th);
            ret = 0;
        }
    }
    lv_image_decoder_close(&dsc);
out:
    free(sub);
    return ret;
}

/* One photo per tick, paused while a preview is open. */
static void gallery_thumb_timer_cb(lv_timer_t *t)
{
    int i;

    if (!s_gallery.list || !lv_obj_is_valid(s_gallery.list) || s_gallery.thumb_timer != t) {
        if (s_gallery.thumb_timer == t) {
            lv_timer_delete(t);
            s_gallery.thumb_timer = NULL;
        }
        return;
    }
    if (s_gallery.preview_root && lv_obj_is_valid(s_gallery.preview_root))
        return;

    i = s_gallery.thumb_next;
    if (i >= s_gallery.item_count) {
        lv_timer_delete(t);
        s_gallery.thumb_timer = NULL;
        return;
    }
    s_gallery.thumb_next++;

    if (s_gallery.thumb_buf[i])
        return;
    if (!s_gallery.cell_imgs[i] || !lv_obj_is_valid(s_gallery.cell_imgs[i]))
        return;

    gallery_thumb_decode_photo(s_gallery.items[i].path, i);

    if (s_gallery.thumb_buf[i] && lv_obj_is_valid(s_gallery.cell_imgs[i])) {
        lv_image_set_src(s_gallery.cell_imgs[i], &s_gallery.thumb_dsc[i]);
        if (s_gallery.cell_ph[i] && lv_obj_is_valid(s_gallery.cell_ph[i]))
            lv_obj_add_flag(s_gallery.cell_ph[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void gallery_thumbs_release(void)
{
    int i;

    if (s_gallery.thumb_timer) {
        lv_timer_delete(s_gallery.thumb_timer);
        s_gallery.thumb_timer = NULL;
    }
    for (i = 0; i < GALLERY_FILE_MAX; i++) {
        if (s_gallery.thumb_buf[i]) {
            system_free(s_gallery.thumb_buf[i]);
            s_gallery.thumb_buf[i] = NULL;
        }
        memset(&s_gallery.thumb_dsc[i], 0, sizeof(s_gallery.thumb_dsc[i]));
        s_gallery.cell_imgs[i] = NULL;
        s_gallery.cell_ph[i] = NULL;
    }
    s_gallery.thumb_next = 0;
}

/* All-zero NV12 is green; chroma must sit at 128 for black. */
static void gallery_fill_nv12_black(uint8_t *buf, uint32_t w, uint32_t h)
{
    size_t y_size = (size_t)w * (size_t)h;

    memset(buf, 0, y_size);
    memset(buf + y_size, 128, y_size / 2u);
}

/* DMA NV12 so the GPU draws it. The LVGL software blender rejects NV12. */
static int gallery_bind_nv12_view(uint32_t dw, uint32_t view_h)
{
    size_t bytes = (size_t)dw * (size_t)view_h * 3u / 2u;

    s_gallery.play_buf = (uint8_t *)bitmap_buffer_alloc((uint32_t)bytes);
    if (!s_gallery.play_buf)
        return -1;
    gallery_fill_nv12_black(s_gallery.play_buf, dw, view_h);
    s_gallery.play_w = dw;
    s_gallery.play_h = view_h;
    s_gallery.play_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_gallery.play_dsc.header.cf = LV_COLOR_FORMAT_NV12;
    s_gallery.play_dsc.header.w = (uint16_t)dw;
    s_gallery.play_dsc.header.h = (uint16_t)view_h;
    s_gallery.play_dsc.header.stride = (uint16_t)dw;
    s_gallery.play_dsc.data = s_gallery.play_buf;
    s_gallery.play_dsc.data_size = (uint32_t)bytes;
    if (!s_gallery.play_img) {
        s_gallery.play_img = lv_image_create(s_gallery.preview_root);
        lv_obj_set_size(s_gallery.play_img, lv_pct(100), (int)view_h);
        lv_obj_align(s_gallery.play_img, LV_ALIGN_TOP_MID, 0, 0);
    }
    lv_image_set_src(s_gallery.play_img, &s_gallery.play_dsc);
    /* Video frame is created after the action bar; keep the bar (and its
     * translucent buttons) composited on top of the playing video. */
    if (s_gallery.preview_bar && lv_obj_is_valid(s_gallery.preview_bar))
        lv_obj_move_foreground(s_gallery.preview_bar);
    return 0;
}

/* Runs on the playback thread. */
static void gallery_player_event_cb(media_player_handle_t handle, int event,
                                    int what, int extra, void *user_data)
{
    (void)handle;
    (void)what;
    (void)extra;
    (void)user_data;
    if (event != MEDIA_PLAYER_EVENT_PLAYBACK_COMPLETE)
        return;
    pthread_mutex_lock(&s_gallery.play_lock);
    s_gallery.playing_status = GALLERY_PLAY_STATUS_ENDED;
    if (s_gallery.play_total_time > 0)
        s_gallery.play_pos_ms = s_gallery.play_total_time;
    pthread_mutex_unlock(&s_gallery.play_lock);
}

static int gallery_start_video_play(const char *path)
{
    lv_display_t *disp = lv_display_get_default();
    uint32_t dw = disp ? (uint32_t)lv_display_get_horizontal_resolution(disp) : (uint32_t)LV_HOR_RES;
    uint32_t dh = disp ? (uint32_t)lv_display_get_vertical_resolution(disp) : (uint32_t)LV_VER_RES;
    uint32_t view_h;
    nova_preview_footer_t footer;
    uint64_t nv12_offset;
    lv_font_t *font;

    if (!path)
        return -1;

    gallery_stop_video_play();

    /* Full-bleed video; the translucent action bar floats over the bottom. */
    view_h = dh;
    dw    &= ~1u;
    view_h &= ~1u;
    if (dw < 2 || view_h < 2)
        return -1;

    if (!s_gallery.preview_root)
        return -1;

    if (gallery_check_nv12_trailer(path, &footer, &nv12_offset) == 0) {
        /* Has NOVAPREV trailer: background thread reads+scales NV12 frames,
         * gallery_play_timer_cb (reused) flips play_pending on LVGL thread. */
        size_t raw_bytes;

        if (footer.width < 2 || footer.height < 2)
            goto no_preview;
        if (gallery_bind_nv12_view(dw, view_h) != 0)
            goto no_preview;

        /* raw_buf at footer dimensions for background thread reads */
        raw_bytes = nova_nv12_frame_size(footer.width, footer.height);
        s_gallery.nv12_raw_buf = (uint8_t *)system_malloc(raw_bytes);
        if (!s_gallery.nv12_raw_buf) {
            gallery_stop_video_play();
            goto no_preview;
        }

        s_gallery.nv12_fp = fopen(path, "rb");
        if (!s_gallery.nv12_fp) {
            gallery_stop_video_play();
            goto no_preview;
        }
        fseek(s_gallery.nv12_fp, (long)nv12_offset, SEEK_SET);
        s_gallery.nv12_footer      = footer;
        s_gallery.nv12_data_offset = nv12_offset;

        s_gallery.playing          = 1;
        s_gallery.nv12_play_running = 1;
        s_gallery.play_total_time = footer.fps > 0 ?
                                    (long long)footer.n_frames * 1000 / footer.fps : 0;
        s_gallery.playing_status = GALLERY_PLAY_STATUS_PLAYING;
        if (pthread_create(&s_gallery.nv12_play_thread, NULL,
                           gallery_nv12_player_thread, NULL) != 0) {
            s_gallery.nv12_play_running = 0;
            gallery_stop_video_play();
            goto no_preview;
        }
        /* Reuse gallery_play_timer_cb: it checks play_pending set by the thread */
        s_gallery.play_timer = lv_timer_create(gallery_play_timer_cb, 33, NULL);

        log_info("gallery: NV12 trailer %ux%u @%ufps %u frames offset=%llu display=%ux%u",
                 footer.width, footer.height, footer.fps, footer.n_frames,
                 (unsigned long long)nv12_offset, dw, view_h);
        return 0;
    }

    /* New recordings store preview_bg H.264 as video track 1. Do not fall back to the 8MP track. */
    if (!s_gallery.mm || !s_gallery.mm->player || !s_gallery.mm->player->create ||
        !s_gallery.mm->player->set_video_track || !s_gallery.mm->player->set_input_file ||
        !s_gallery.mm->player->prepare || !s_gallery.mm->player->start) {
        goto no_preview;
    }
    {
        int pret;
        long long duration = 0;

        if (gallery_bind_nv12_view(dw, view_h) != 0)
            goto no_preview;

        pret = s_gallery.mm->player->create(&s_gallery.player);
        if (pret != 0 || !s_gallery.player)
            goto player_fail;
        pret = s_gallery.mm->player->set_input_file(s_gallery.player, path);
        if (pret != 0)
            goto player_fail;
        pret = s_gallery.mm->player->set_video_track(s_gallery.player, 1);
        if (pret != 0)
            goto player_fail;
        s_gallery.playing = 1;
        pret = s_gallery.mm->player->prepare(s_gallery.player);
        if (pret != 0)
            goto player_fail;
        pret = s_gallery.mm->player->start(s_gallery.player);
        if (pret != 0)
            goto player_fail;
        pret = s_gallery.mm->player->set_video_show_callback(s_gallery.player,
                                                            gallery_video_show_cb, NULL);
        if (pret != 0)
            goto player_fail;

        if (s_gallery.mm->player->set_event_callback)
            s_gallery.mm->player->set_event_callback(s_gallery.player,
                                                     gallery_player_event_cb, NULL);
        if (s_gallery.mm->player->get_duration)
            (void)s_gallery.mm->player->get_duration(s_gallery.player, &duration);
        if (duration > 0)
            s_gallery.play_total_time = duration;
        s_gallery.playing_status = GALLERY_PLAY_STATUS_PLAYING;
        s_gallery.play_timer = lv_timer_create(gallery_play_timer_cb, 33, NULL);
        log_info("gallery: decode sub H.264 track %s display=%ux%u", path, dw, view_h);
        return 0;

player_fail:
        log_warn("gallery: sub H.264 track unavailable in %s", path);
        gallery_stop_video_play();
    }

no_preview:
    /* Old NOVAPREV files already returned above. Track 1 missing or decode failed. */
    font = gallery_font();
    {
        lv_obj_t *msg = lv_label_create(s_gallery.preview_root);

        lv_label_set_text(msg, lan("Preview unavailable"));
        lv_obj_set_width(msg, lv_pct(80));
        lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
        lv_obj_align(msg, LV_ALIGN_CENTER, 0, -GUI_SCALE_VER(8));
        lv_obj_set_style_text_color(msg, lv_color_hex(GALLERY_COLOR_TEXT_DIM), 0);
        lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
        if (font)
            lv_obj_set_style_text_font(msg, font, 0);
    }
    log_info("gallery: preview unavailable for %s", path);
    return 0;
}

static void gallery_show_video_preview(const char *path, const char *name, int idx)
{
    lv_obj_t *action_bar;
    lv_display_t *disp = lv_display_get_default();

    (void)name;
    gallery_close_preview();
    /* Set before the UI builds: the prev/next arrows dim themselves from it. */
    s_gallery.preview_item_idx = idx;

    s_gallery.preview_root = lv_obj_create(lv_display_get_screen_active(disp));
    gallery_obj_strip_pad(s_gallery.preview_root);
    lv_obj_set_size(s_gallery.preview_root, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_gallery.preview_root, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_gallery.preview_root, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_gallery.preview_root, LV_OBJ_FLAG_SCROLLABLE);

    /* Taps anywhere (controls hidden) bring the controls back. */
    lv_obj_add_event_cb(s_gallery.preview_root, event_preview_tap, LV_EVENT_CLICKED, NULL);

    action_bar = gallery_create_preview_action_bar(s_gallery.preview_root);
    gallery_add_preview_actions(action_bar);
    /* Tap-to-view plays immediately, same as photo preview. */
    if (gallery_start_video_play(path) != 0)
        show_toast_note(lan("Play failed"), 2000, 1);

    if (s_gallery.play_total_time > 0) {
        if (s_gallery.progress_bar && lv_obj_is_valid(s_gallery.progress_bar)) {
            lv_slider_set_range(s_gallery.progress_bar, 0, (int32_t)s_gallery.play_total_time);
            lv_slider_set_value(s_gallery.progress_bar, 0, LV_ANIM_OFF);
            lv_obj_remove_flag(s_gallery.progress_bar, LV_OBJ_FLAG_HIDDEN);
        }
        /* The label only exists for player (non-NV12) videos. */
        if (s_gallery.time_label && lv_obj_is_valid(s_gallery.time_label)) {
            lv_obj_remove_flag(s_gallery.time_label, LV_OBJ_FLAG_HIDDEN);
            gallery_time_label_update(0, s_gallery.play_total_time);
        }
    }

    gallery_preview_controls_show();
    tablet_create_home_bar(s_gallery.preview_root, event_preview_back, NULL);
}

static void event_preview_delete(lv_event_t *e)
{
    const char *path;
    int idx;

    (void)e;
    idx = s_gallery.preview_item_idx;
    if (idx < 0 || idx >= s_gallery.item_count)
        return;

    path = s_gallery.items[idx].path;
    gallery_stop_video_play();
    if (unlink(path) != 0) {
        show_toast_note(lan("Delete failed"), 2000, 1);
        return;
    }

    gallery_schedule_preview_close();
    gallery_fill_list();
}

static void event_preview_back(lv_event_t *e)
{
    (void)e;
    gallery_schedule_preview_close();
}

/* Reopen the preview on the neighbour item. Deferred: the tap lands on a
 * button inside preview_root, and the reopen deletes that subtree. */
static void preview_nav_defer_cb(lv_timer_t *t)
{
    int idx;

    lv_timer_delete(t);
    s_gallery.nav_timer = NULL;
    idx = s_gallery.preview_item_idx;
    if (idx < 0 || idx >= s_gallery.item_count)
        return;
    if (s_gallery.tab == TABLET_GALLERY_PHOTO)
        gallery_show_photo_preview(s_gallery.items[idx].path, idx);
    else
        gallery_show_video_preview(s_gallery.items[idx].path, s_gallery.items[idx].name, idx);
}

static void gallery_preview_nav(int dir)
{
    int n = s_gallery.item_count;
    int idx = s_gallery.preview_item_idx + dir;

    if (n < 2 || s_gallery.preview_item_idx < 0 || s_gallery.preview_item_idx >= n)
        return;
    /* Stop at the ends: past the last item only a hint, not a wrap. */
    if (idx < 0 || idx >= n) {
        show_toast_note(lan("Last one"), 1500, 0);
        return;
    }
    s_gallery.preview_item_idx = idx;
    if (s_gallery.nav_timer)
        return;
    s_gallery.nav_timer = lv_timer_create(preview_nav_defer_cb, 30, NULL);
    lv_timer_set_repeat_count(s_gallery.nav_timer, 1);
}

static void event_preview_prev(lv_event_t *e)
{
    (void)e;
    gallery_preview_nav(-1);
}

static void event_preview_next(lv_event_t *e)
{
    (void)e;
    gallery_preview_nav(1);
}

static void event_list_item(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);

    if (lv_tick_get() < s_list_block_until_tick)
        return;
    if (idx < 0 || idx >= s_gallery.item_count)
        return;

    /* idx goes in before the UI builds: the prev/next arrows dim themselves
     * from preview_item_idx while the action bar is created. */
    if (s_gallery.tab == TABLET_GALLERY_PHOTO)
        gallery_show_photo_preview(s_gallery.items[idx].path, idx);
    else
        gallery_show_video_preview(s_gallery.items[idx].path, s_gallery.items[idx].name, idx);
}

static void gallery_add_empty_state(lv_obj_t *parent, const char *text)
{
    lv_obj_t *wrap;
    lv_obj_t *col;
    lv_obj_t *icon;
    lv_obj_t *lb;
    lv_font_t *font_big = tablet_font_get_montserrat_font(GUI_SCALE(48));
    lv_font_t *font = gallery_font();

    /* Flex-column list needs a full-size wrapper to center the content. */
    wrap = lv_obj_create(parent);
    gallery_obj_strip_pad(wrap);
    lv_obj_set_size(wrap, lv_pct(100), lv_pct(100));
    lv_obj_clear_flag(wrap, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    col = lv_obj_create(wrap);
    gallery_obj_strip_pad(col);
    lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(col, LV_ALIGN_CENTER, 0, -GUI_SCALE_VER(24));
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, GUI_SCALE_VER(12), 0);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(col, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    icon = lv_label_create(col);
    lv_label_set_text(icon, LV_SYMBOL_IMAGE);
    lv_obj_set_style_text_color(icon, lv_color_hex(GALLERY_COLOR_ICON_DIM), 0);
    if (font_big)
        lv_obj_set_style_text_font(icon, font_big, 0);

    lb = lv_label_create(col);
    lv_label_set_text(lb, text);
    lv_obj_set_style_text_color(lb, lv_color_hex(GALLERY_COLOR_TEXT_DIM), 0);
    lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, 0);
    if (font)
        lv_obj_set_style_text_font(lb, font, 0);
}

static lv_obj_t *gallery_create_item_card(lv_obj_t *parent, const gallery_item_t *item,
                                          int idx, int is_video)
{
    lv_obj_t *card;
    lv_obj_t *tile;
    lv_obj_t *icon;
    lv_obj_t *col;
    lv_obj_t *name;
    lv_obj_t *date;
    lv_obj_t *chev;
    lv_font_t *font = gallery_font();
    lv_font_t *font_small = tablet_font_get_freetype_font(GUI_SCALE(22));
    struct tm tmv;
    char tbuf[32];

    card = lv_button_create(parent);
    lv_obj_set_size(card, lv_pct(100), GUI_SCALE_VER(76));
    lv_obj_set_style_radius(card, GUI_SCALE(16), 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(GALLERY_COLOR_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(GALLERY_COLOR_BORDER), 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, GUI_SCALE(12), 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(GALLERY_COLOR_CARD_PRESSED), LV_STATE_PRESSED);
    lv_obj_add_event_cb(card, event_list_item, LV_EVENT_CLICKED, NULL);
    lv_obj_set_user_data(card, (void *)(intptr_t)idx);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    tile = lv_obj_create(card);
    gallery_obj_strip_pad(tile);
    lv_obj_set_size(tile, GUI_SCALE_VER(52), GUI_SCALE_VER(52));
    lv_obj_align(tile, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(tile, GUI_SCALE(12), 0);
    lv_obj_set_style_bg_color(tile, lv_color_hex(GALLERY_COLOR_CARD_PRESSED), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_clear_flag(tile, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    icon = lv_label_create(tile);
    lv_label_set_text(icon, is_video ? LV_SYMBOL_PLAY : LV_SYMBOL_IMAGE);
    lv_obj_set_style_text_color(icon, lv_color_hex(GALLERY_COLOR_ACCENT), 0);
    lv_obj_center(icon);

    col = lv_obj_create(card);
    gallery_obj_strip_pad(col);
    lv_obj_set_size(col, GUI_SCALE(520), LV_SIZE_CONTENT);
    lv_obj_align(col, LV_ALIGN_LEFT_MID, GUI_SCALE_VER(52) + GUI_SCALE(14), 0);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, GUI_SCALE_VER(4), 0);
    lv_obj_clear_flag(col, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    name = lv_label_create(col);
    lv_label_set_text(name, item->name);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_width(name, lv_pct(100));
    lv_obj_set_style_text_color(name, lv_color_hex(GALLERY_COLOR_TEXT), 0);
    if (font)
        lv_obj_set_style_text_font(name, font, 0);

    date = lv_label_create(col);
    if (localtime_r(&item->mtime, &tmv))
        strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M", &tmv);
    else
        tbuf[0] = '\0';
    lv_label_set_text(date, tbuf);
    lv_label_set_long_mode(date, LV_LABEL_LONG_DOT);
    lv_obj_set_width(date, lv_pct(100));
    lv_obj_set_style_text_color(date, lv_color_hex(GALLERY_COLOR_TEXT_DIM), 0);
    if (font_small)
        lv_obj_set_style_text_font(date, font_small, 0);

    chev = lv_label_create(card);
    lv_label_set_text(chev, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_color(chev, lv_color_hex(GALLERY_COLOR_TEXT_DIM), 0);
    lv_obj_align(chev, LV_ALIGN_RIGHT_MID, -GUI_SCALE(4), 0);
    lv_obj_clear_flag(chev, LV_OBJ_FLAG_CLICKABLE);

    return card;
}

/* Photo cell: a dim placeholder icon until the thumbnail is decoded. */
static lv_obj_t *gallery_create_grid_cell(lv_obj_t *parent, int idx)
{
    lv_obj_t *cell;
    lv_obj_t *img;
    lv_obj_t *ph;
    lv_font_t *font_big = tablet_font_get_montserrat_font(GUI_SCALE(32));

    cell = lv_button_create(parent);
    lv_obj_set_size(cell, s_gallery.cell_w, s_gallery.cell_h);
    lv_obj_set_style_radius(cell, GUI_SCALE(8), 0);
    lv_obj_set_style_bg_color(cell, lv_color_hex(GALLERY_COLOR_CARD), 0);
    lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cell, 1, 0);
    lv_obj_set_style_border_color(cell, lv_color_hex(GALLERY_COLOR_BORDER), 0);
    lv_obj_set_style_shadow_width(cell, 0, 0);
    lv_obj_set_style_pad_all(cell, 0, 0);
    lv_obj_set_style_bg_color(cell, lv_color_hex(GALLERY_COLOR_CARD_PRESSED), LV_STATE_PRESSED);
    lv_obj_add_event_cb(cell, event_list_item, LV_EVENT_CLICKED, NULL);
    lv_obj_set_user_data(cell, (void *)(intptr_t)idx);
    lv_obj_clear_flag(cell, LV_OBJ_FLAG_SCROLLABLE);

    img = lv_image_create(cell);
    s_gallery.cell_imgs[idx] = img;
    gallery_obj_strip_pad(img);
    lv_obj_set_size(img, lv_pct(100), lv_pct(100));
    lv_obj_align(img, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(img, GUI_SCALE(8), 0);
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_COVER);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);

    ph = lv_label_create(cell);
    s_gallery.cell_ph[idx] = ph;
    lv_label_set_text(ph, LV_SYMBOL_IMAGE);
    lv_obj_set_style_text_color(ph, lv_color_hex(GALLERY_COLOR_ICON_DIM), 0);
    if (font_big)
        lv_obj_set_style_text_font(ph, font_big, 0);
    lv_obj_center(ph);
    lv_obj_clear_flag(ph, LV_OBJ_FLAG_CLICKABLE);

    return cell;
}

static void gallery_fill_list(void)
{
    int i;
    int is_video = (s_gallery.tab == TABLET_GALLERY_VIDEO);

    if (!s_gallery.list)
        return;
    gallery_thumbs_release();
    lv_obj_clean(s_gallery.list);

    if (!tablet_album_is_ready()) {
        gallery_add_empty_state(s_gallery.list, lan("Cannot save"));
        return;
    }

    gallery_scan(s_gallery.tab);
    if (s_gallery.item_count == 0) {
        gallery_add_empty_state(s_gallery.list, lan("No files"));
        return;
    }

    if (is_video) {
        lv_obj_set_flex_flow(s_gallery.list, LV_FLEX_FLOW_COLUMN);
        for (i = 0; i < s_gallery.item_count; i++)
            gallery_create_item_card(s_gallery.list, &s_gallery.items[i], i, is_video);
        return;
    }

    lv_obj_set_flex_flow(s_gallery.list, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(s_gallery.list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    gallery_grid_cell_size();
    for (i = 0; i < s_gallery.item_count; i++)
        gallery_create_grid_cell(s_gallery.list, i);

    s_gallery.thumb_next = 0;
    s_gallery.thumb_timer = lv_timer_create(gallery_thumb_timer_cb, 30, NULL);
}

static void event_gallery_back(lv_event_t *e)
{
    (void)e;
    gallery_close_all();
}

static void event_tab_switch(lv_event_t *e)
{
    tablet_gallery_type_t tab = (tablet_gallery_type_t)(intptr_t)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_target(e);

    gallery_close_preview();
    s_gallery.tab = tab;
    if (btn) {
        lv_obj_t *tabs = lv_obj_get_parent(btn);
        uint32_t i;
        uint32_t cnt = tabs ? lv_obj_get_child_count(tabs) : 0;

        for (i = 0; i < cnt; i++) {
            lv_obj_t *ch = lv_obj_get_child(tabs, (int32_t)i);
            lv_obj_t *lb;
            lv_obj_t *ind;
            int active = (ch == btn);

            /* Skip non-tab buttons (e.g. Back) in the top bar. */
            if (!ch || lv_obj_get_user_data(ch) == NULL)
                continue;
            lb = lv_obj_get_child(ch, 0);
            if (lb)
                lv_obj_set_style_text_color(lb, lv_color_hex(active ?
                                            GALLERY_COLOR_ACCENT : GALLERY_COLOR_TEXT_DIM), 0);
            ind = lv_obj_get_child(ch, 1);
            if (ind)
                lv_obj_set_style_bg_opa(ind, active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        }
    }
    gallery_fill_list();
}

static lv_obj_t *create_tab_button(lv_obj_t *parent, const char *text, int x,
                                   tablet_gallery_type_t tab, int active)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lb;
    lv_obj_t *ind;
    lv_font_t *font = gallery_font();

    lv_obj_set_size(btn, GUI_SCALE(160), gallery_top_h());
    lv_obj_align(btn, LV_ALIGN_LEFT_MID, x, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, event_tab_switch, LV_EVENT_CLICKED, (void *)(intptr_t)tab);
    /* Tag tab buttons so event_tab_switch can skip other top-bar buttons.
     * +1: TABLET_GALLERY_PHOTO is 0 and a NULL tag would be skipped. */
    lv_obj_set_user_data(btn, (void *)(intptr_t)(tab + 1));
    lb = lv_label_create(btn);
    lv_label_set_text(lb, text);
    if (font)
        lv_obj_set_style_text_font(lb, font, 0);
    lv_obj_set_style_text_color(lb, lv_color_hex(active ?
                                GALLERY_COLOR_ACCENT : GALLERY_COLOR_TEXT_DIM), 0);
    lv_obj_center(lb);
    /* Active-tab underline indicator, toggled in event_tab_switch. */
    ind = lv_obj_create(btn);
    gallery_obj_strip_pad(ind);
    lv_obj_set_size(ind, GUI_SCALE(56), GUI_SCALE_VER(4));
    lv_obj_align(ind, LV_ALIGN_BOTTOM_MID, 0, -GUI_SCALE_VER(6));
    lv_obj_set_style_radius(ind, GUI_SCALE_VER(2), 0);
    lv_obj_set_style_bg_color(ind, lv_color_hex(GALLERY_COLOR_ACCENT), 0);
    lv_obj_set_style_bg_opa(ind, active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(ind, LV_OBJ_FLAG_CLICKABLE);
    return btn;
}

int tablet_camera_gallery_show(lv_obj_t *parent_hide, tablet_gallery_type_t initial_tab,
                               tablet_gallery_close_cb_t on_close, void *user_data)
{
    lv_obj_t *screen;
    lv_obj_t *tabs;
    lv_display_t *disp;
    int scr_h;

    if (s_gallery.root)
        gallery_close_all();

    disp = lv_display_get_default();
    scr_h = disp ? (int)lv_display_get_vertical_resolution(disp) : LV_VER_RES;
    screen = lv_display_get_screen_active(disp);
    memset(&s_gallery, 0, sizeof(s_gallery));
    pthread_mutex_init(&s_gallery.play_lock, NULL);
    pthread_cond_init(&s_gallery.play_cond, NULL);
    s_gallery.parent_hide = parent_hide;
    s_gallery.tab = initial_tab;
    s_gallery.on_close = on_close;
    s_gallery.user_data = user_data;
    s_gallery.preview_item_idx = -1;
    s_gallery.mm = (multimedia_t *)app_main_get_multimedia();
    s_list_block_until_tick = 0;

    if (parent_hide)
        lv_obj_add_flag(parent_hide, LV_OBJ_FLAG_HIDDEN);

    s_gallery.root = lv_obj_create(screen);
    gallery_obj_strip_pad(s_gallery.root);
    lv_obj_set_size(s_gallery.root, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_gallery.root, lv_color_hex(GALLERY_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_gallery.root, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_gallery.root, LV_OBJ_FLAG_SCROLLABLE);
    tablet_create_home_bar(s_gallery.root, event_gallery_back, NULL);

    tabs = lv_obj_create(s_gallery.root);
    gallery_obj_strip_pad(tabs);
    lv_obj_set_size(tabs, lv_pct(100), gallery_top_h());
    lv_obj_align(tabs, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(tabs, lv_color_hex(GALLERY_COLOR_TOPBAR), 0);
    lv_obj_set_style_bg_opa(tabs, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(tabs, 1, 0);
    lv_obj_set_style_border_color(tabs, lv_color_hex(GALLERY_COLOR_BORDER), 0);
    lv_obj_set_style_border_side(tabs, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_clear_flag(tabs, LV_OBJ_FLAG_SCROLLABLE);

    create_tab_button(tabs, lan("Photos"), GUI_SCALE(20), TABLET_GALLERY_PHOTO,
                      initial_tab == TABLET_GALLERY_PHOTO);
    create_tab_button(tabs, lan("Videos"), GUI_SCALE(200), TABLET_GALLERY_VIDEO,
                      initial_tab == TABLET_GALLERY_VIDEO);

    s_gallery.list = lv_list_create(s_gallery.root);
    lv_obj_set_style_pad_all(s_gallery.list, GUI_SCALE(12), 0);
    lv_obj_set_style_pad_row(s_gallery.list, GUI_SCALE(10), 0);
    lv_obj_set_style_pad_column(s_gallery.list, GUI_SCALE(10), 0);
    lv_obj_set_style_border_width(s_gallery.list, 0, 0);
    lv_obj_set_flex_flow(s_gallery.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_gallery.list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_gallery.list, LV_DIR_VER);
    lv_obj_set_size(s_gallery.list, lv_pct(100), scr_h - gallery_top_h());
    lv_obj_align(s_gallery.list, LV_ALIGN_TOP_LEFT, 0, gallery_top_h());
    lv_obj_set_style_bg_color(s_gallery.list, lv_color_hex(GALLERY_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_gallery.list, LV_OPA_COVER, 0);

    gallery_fill_list();
    return 0;
}

void tablet_camera_gallery_close(void)
{
    if (s_gallery.root)
        gallery_close_all();
}
