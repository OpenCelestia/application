#define LOG_TAG "TABLET_MUSIC_PLAYER"

#include "tablet_music_player.h"
#include <string.h>
#include "tablet_common.h"
#include "tablet_font.h"
#include "app_main.h"
#include "multimedia.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

#define MUSIC_DIR "/mnt/music"
#define MUSIC_DIR_ALT "/data/music"
#define MUSIC_DIR_ALT2 "/sdcard/music"
#define MAX_FILES 128
#define MAX_PATH_LEN 512
#define MAX_DIRS 64

#define BTN_H 32
#define BTN_H_SM 28

/* Unified tokens (design board 2026-12); accent was app-local blue. */
#define COLOR_BG TABLET_UI_COLOR_PAGE_BG
#define COLOR_PANEL TABLET_UI_COLOR_CARD
#define COLOR_PANEL_DARK TABLET_UI_COLOR_PANEL
#define COLOR_ACCENT TABLET_UI_COLOR_ACCENT
#define COLOR_TEXT TABLET_UI_COLOR_TEXT_MAIN
#define COLOR_SUB TABLET_UI_COLOR_TEXT_DIM
#define COLOR_ACTIVE TABLET_UI_COLOR_ACCENT

typedef struct {
    lv_obj_t *main;
    lv_obj_t *window;
    lv_font_t *font;
    lv_font_t *font_small;
    lv_obj_t *list;
    lv_obj_t *status;
    lv_obj_t *dir_label;
    lv_obj_t *now_title;
    lv_obj_t *now_info;
    lv_obj_t *play_btn_label;
    lv_obj_t *progress;
    lv_obj_t *progress_label;
    lv_obj_t *volume_slider;
    lv_obj_t *volume_label;
    lv_timer_t *progress_timer;
    uint32_t play_start_tick;
    uint32_t play_elapsed_ms;   /* accumulated played time excluding pauses */
    uint32_t pause_tick;        /* lv_tick when paused (for resume rebase) */
    uint32_t play_duration_ms;
    char files[MAX_FILES][MAX_PATH_LEN];
    int file_count;
    char dirs[MAX_DIRS][MAX_PATH_LEN];
    int dir_count;
    char scan_dir[MAX_PATH_LEN];
    char current[MAX_PATH_LEN];
    int current_index;
    int playing;
    int paused;
    int volume;
    int progress_updating;      /* 1 while the timer sets the slider itself */
    media_player_handle_t player;
} context_t;

static context_t context;

static const char *i18n_text(const char *en, const char *zh)
{
    return (get_lan_index() == 1) ? zh : en;
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, context.font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_TEXT), 0);
    lv_label_set_text(l, text);
    return l;
}

static lv_obj_t *make_small_label(lv_obj_t *parent, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, context.font_small, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_SUB), 0);
    lv_label_set_text(l, text);
    return l;
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, int w, int h)
{
    /* Unified secondary capsule (design board 2026-12); was r6 blue 32px. */
    lv_obj_t *btn = tablet_ui_create_button(parent, TABLET_UI_BTN_SECONDARY, text, w, h);
    if (btn && h < 40)
        lv_obj_set_style_pad_hor(btn, GUI_SCALE(12), 0); /* compact controls keep fit */
    return btn;
}

static int has_music_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot)
        return 0;
    /* SDK decoder: wav/pcm, raw mp3, raw aac, g711. Soft path: m4a, flac, ogg, opus. */
    if (strcasecmp(dot, ".wav") == 0 || strcasecmp(dot, ".pcm") == 0)
        return 1;
    if (strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".aac") == 0)
        return 1;
    if (strcasecmp(dot, ".m4a") == 0 || strcasecmp(dot, ".flac") == 0)
        return 1;
    if (strcasecmp(dot, ".ogg") == 0 || strcasecmp(dot, ".oga") == 0 ||
        strcasecmp(dot, ".opus") == 0)
        return 1;
    return 0;
}

static void scan_dir(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.')
            continue;
        char full[MAX_PATH_LEN];
        snprintf(full, MAX_PATH_LEN, "%s/%s", dir, ent->d_name);
        if (has_music_ext(ent->d_name)) {
            if (context.file_count >= MAX_FILES)
                continue;
            snprintf(context.files[context.file_count], MAX_PATH_LEN, "%s", full);
            context.file_count++;
        } else {
            DIR *sub = opendir(full);
            if (!sub)
                continue;
            closedir(sub);
            if (context.dir_count >= MAX_DIRS)
                continue;
            snprintf(context.dirs[context.dir_count], MAX_PATH_LEN, "%s", full);
            context.dir_count++;
        }
    }
    closedir(d);
}

static void scan_music(void)
{
    context.file_count = 0;
    context.dir_count = 0;
    scan_dir(context.scan_dir);
}

static const char *base_name(const char *path)
{
    const char *p = strrchr(path, '/');
    return p ? p + 1 : path;
}

static void player_release(int do_stop)
{
    multimedia_t *m = (multimedia_t *)app_main_get_multimedia();

    if (context.player && m && m->player) {
        if (do_stop && m->player->stop)
            m->player->stop(context.player);
        if (m->player->destroy)
            m->player->destroy(context.player);
    }
    context.player = NULL;
    context.playing = 0;
    context.paused = 0;
}

static void apply_volume(void)
{
    multimedia_t *m = (multimedia_t *)app_main_get_multimedia();
    if (context.player && m && m->player && m->player->set_volume)
        m->player->set_volume(context.player, context.volume);
}

static void play_time_reset(void)
{
    context.play_start_tick = lv_tick_get();
    context.play_elapsed_ms = 0;
    context.pause_tick = 0;
}

static uint32_t play_time_elapsed(void)
{
    if (context.paused)
        return context.play_elapsed_ms;
    return context.play_elapsed_ms + lv_tick_elaps(context.play_start_tick);
}

static void play_time_pause(void)
{
    if (context.paused)
        return;
    context.play_elapsed_ms = play_time_elapsed();
    context.pause_tick = lv_tick_get();
    context.paused = 1;
}

static void play_time_resume(void)
{
    if (!context.paused)
        return;
    context.play_start_tick = lv_tick_get();
    context.paused = 0;
}

static int play_file(const char *path)
{
    multimedia_t *m = (multimedia_t *)app_main_get_multimedia();
    int ret;
    long long ms = 0;

    player_release(1);
    if (!m || !m->player || !m->player->create || !m->player->set_input_file ||
        !m->player->prepare || !m->player->start)
        return -1;
    ret = m->player->create(&context.player);
    if (ret != 0 || !context.player) {
        context.player = NULL;
        return -1;
    }
    ret = m->player->set_input_file(context.player, path);
    if (ret != 0) {
        player_release(0);
        return -1;
    }
    ret = m->player->prepare(context.player);
    if (ret != 0) {
        player_release(0);
        return -1;
    }
    if (m->player->set_volume)
        m->player->set_volume(context.player, context.volume);
    ret = m->player->start(context.player);
    if (ret != 0) {
        player_release(0);
        return -1;
    }
    context.playing = 1;
    context.paused = 0;
    play_time_reset();
    context.play_duration_ms = 0;
    if (m->player->get_duration &&
        m->player->get_duration(context.player, &ms) == 0 && ms > 0)
        context.play_duration_ms = (uint32_t)ms;
    return 0;
}

static void stop_playback(void)
{
    player_release(1);
}

/* Progress comes from the framework's playout clock, so the bar follows the
 * sound instead of how fast the file was read from disk. */
static uint32_t player_position_ms(void)
{
    multimedia_t *m = (multimedia_t *)app_main_get_multimedia();
    long long ms = 0;

    if (context.player && m && m->player && m->player->get_position) {
        if (m->player->get_position(context.player, &ms) == 0 && ms > 0) {
            if (context.play_duration_ms > 0 && ms > (long long)context.play_duration_ms)
                ms = context.play_duration_ms;
            return (uint32_t)ms;
        }
    }
    /* No position from the framework (unknown format): fall back to the clock. */
    return play_time_elapsed();
}

static void progress_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!context.progress)
        return;
    if (!context.playing && !context.paused) {
        context.progress_updating = 1;
        lv_slider_set_value(context.progress, 0, LV_ANIM_OFF);
        context.progress_updating = 0;
        if (context.progress_label)
            lv_label_set_text(context.progress_label, "00:00 / --:--");
        return;
    }
    uint32_t elapsed = player_position_ms();
    if (context.play_duration_ms > 0) {
        if (elapsed > context.play_duration_ms)
            elapsed = context.play_duration_ms;
        /* lv_slider_set_value() itself fires VALUE_CHANGED; without this guard
         * every refresh would look like a user drag and seek back to the bar. */
        context.progress_updating = 1;
        lv_slider_set_value(context.progress, (int32_t)((elapsed * 100) / context.play_duration_ms), LV_ANIM_OFF);
        context.progress_updating = 0;
    }
    if (context.progress_label) {
        if (context.play_duration_ms > 0) {
            lv_label_set_text_fmt(context.progress_label, "%02u:%02u / %02u:%02u",
                                  (unsigned)(elapsed / 60000), (unsigned)((elapsed / 1000) % 60),
                                  (unsigned)(context.play_duration_ms / 60000),
                                  (unsigned)((context.play_duration_ms / 1000) % 60));
        } else {
            lv_label_set_text_fmt(context.progress_label, "%02u:%02u / --:--",
                                  (unsigned)(elapsed / 60000), (unsigned)((elapsed / 1000) % 60));
        }
    }
}

static void update_now_playing(void)
{
    if (context.now_title) {
        if (context.current[0])
            lv_label_set_text(context.now_title, base_name(context.current));
        else
            lv_label_set_text(context.now_title, i18n_text("No track selected", "未选择曲目"));
    }
    if (context.now_info) {
        if (context.current[0])
            lv_label_set_text(context.now_info, context.current);
        else
            lv_label_set_text(context.now_info, i18n_text("Pick a song from the list", "从列表选择歌曲"));
    }
    if (context.play_btn_label)
        lv_label_set_text(context.play_btn_label, context.playing ? i18n_text("Pause", "暂停") : i18n_text("Play", "播放"));
}

static void refresh_list(void);

static void update_dir_label(void)
{
    if (context.dir_label)
        lv_label_set_text(context.dir_label, context.scan_dir);
}

static void open_dir_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    intptr_t idx = (intptr_t)lv_obj_get_user_data(btn);
    if (idx < 0 || idx >= context.dir_count)
        return;
    snprintf(context.scan_dir, MAX_PATH_LEN, "%s", context.dirs[idx]);
    context.current_index = -1;
    update_dir_label();
    refresh_list();
}

static void up_dir_cb(lv_event_t *e)
{
    (void)e;
    char *slash = strrchr(context.scan_dir, '/');
    if (!slash || slash == context.scan_dir)
        return;
    *slash = '\0';
    context.current_index = -1;
    update_dir_label();
    refresh_list();
}

static void rescan_cb(lv_event_t *e)
{
    (void)e;
    update_dir_label();
    refresh_list();
}

static void start_index(int idx)
{
    if (idx < 0 || idx >= context.file_count)
        return;
    context.current_index = idx;
    snprintf(context.current, MAX_PATH_LEN, "%s", context.files[idx]);
    if (play_file(context.current) != 0) {
        context.playing = 0;
        if (context.status)
            lv_label_set_text(context.status, i18n_text("Cannot play this file", "无法播放"));
        update_now_playing();
        return;
    }
    if (context.status)
        lv_label_set_text_fmt(context.status, "%s: %s", i18n_text("Playing", "正在播放"), base_name(context.current));
    update_now_playing();
}

static void list_item_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    intptr_t idx = (intptr_t)lv_obj_get_user_data(btn);
    start_index((int)idx);
    refresh_list();
}

static void refresh_list(void)
{
    if (!context.list)
        return;
    lv_obj_clean(context.list);

    scan_music();

    for (int i = 0; i < context.dir_count; i++) {
        lv_obj_t *btn = lv_list_add_btn(context.list, LV_SYMBOL_DIRECTORY, base_name(context.dirs[i]));
        lv_obj_set_style_text_font(btn, context.font_small, 0);
        lv_obj_set_style_text_color(btn, lv_color_hex(COLOR_SUB), 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(COLOR_PANEL_DARK), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_min_height(btn, BTN_H_SM, 0);
        lv_obj_set_style_pad_ver(btn, 2, 0);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, open_dir_cb, LV_EVENT_CLICKED, NULL);
    }

    if (context.file_count == 0 && context.dir_count == 0) {
        make_small_label(context.list, i18n_text("No music files found in this folder", "此目录下未找到音乐文件"));
        return;
    }

    for (int i = 0; i < context.file_count; i++) {
        lv_obj_t *btn = lv_list_add_btn(context.list, LV_SYMBOL_AUDIO, base_name(context.files[i]));
        lv_obj_set_style_text_font(btn, context.font_small, 0);
        /* Dark text on the accent (yellow) current row for contrast. */
        lv_obj_set_style_text_color(btn, lv_color_hex(
            i == context.current_index ? 0x1A1A1F : COLOR_TEXT), 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(i == context.current_index ? COLOR_ACTIVE : COLOR_PANEL_DARK), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_min_height(btn, BTN_H_SM, 0);
        lv_obj_set_style_pad_ver(btn, 2, 0);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, list_item_cb, LV_EVENT_CLICKED, NULL);
    }
}

static void play_btn_cb(lv_event_t *e)
{
    (void)e;
    if (context.file_count == 0) {
        if (context.status)
            lv_label_set_text(context.status, i18n_text("No music files", "没有音乐文件"));
        return;
    }
    if (context.playing && context.player) {
        multimedia_t *m = (multimedia_t *)app_main_get_multimedia();
        if (!context.paused && m && m->player && m->player->pause) {
            m->player->pause(context.player);
            play_time_pause();
            context.playing = 0;
            if (context.status)
                lv_label_set_text(context.status, i18n_text("Paused", "已暂停"));
        } else if (context.paused && m && m->player && m->player->resume) {
            m->player->resume(context.player);
            play_time_resume();
            context.playing = 1;
            if (context.status)
                lv_label_set_text(context.status, i18n_text("Playing", "正在播放"));
        }
        update_now_playing();
        return;
    }
    if (context.current[0])
        start_index(context.current_index);
    else
        start_index(0);
    refresh_list();
}

static void prev_btn_cb(lv_event_t *e)
{
    (void)e;
    if (context.file_count == 0)
        return;
    int idx = context.current_index - 1;
    if (idx < 0)
        idx = context.file_count - 1;
    start_index(idx);
    refresh_list();
}

static void next_btn_cb(lv_event_t *e)
{
    (void)e;
    if (context.file_count == 0)
        return;
    int idx = context.current_index + 1;
    if (idx >= context.file_count)
        idx = 0;
    start_index(idx);
    refresh_list();
}

static void volume_cb(lv_event_t *e)
{
    (void)e;
    if (!context.volume_slider)
        return;
    context.volume = (int)lv_slider_get_value(context.volume_slider);
    if (context.volume_label)
        lv_label_set_text_fmt(context.volume_label, "%s: %d", i18n_text("Volume", "音量"), context.volume);
    apply_volume();
}

static void progress_cb(lv_event_t *e)
{
    multimedia_t *m = (multimedia_t *)app_main_get_multimedia();
    int32_t v;
    uint32_t target_ms;

    (void)e;
    if (!context.progress || context.play_duration_ms == 0)
        return;
    /* Our own refresh, not a user drag: do not seek. */
    if (context.progress_updating)
        return;
    v = lv_slider_get_value(context.progress);
    target_ms = (uint32_t)(((long long)context.play_duration_ms * (long long)v) / 100);

    /* Seek the file itself, so the sound follows the bar. The framework maps
     * the target time onto a byte offset and the audio loop re-reads from
     * there; the playout clock is rebased to match. */
    if (context.player && m && m->player && m->player->seek)
        m->player->seek(context.player, (long long)target_ms);

    /* Keep the wall-clock fallback in step for formats the framework cannot
     * index (it reports no position for those). */
    context.play_start_tick = lv_tick_get();
    context.play_elapsed_ms = target_ms;
}

static void event_handler_btn_back(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_user_data(e);
    if (context.progress_timer) {
        lv_timer_delete(context.progress_timer);
        context.progress_timer = NULL;
    }
    stop_playback();
    if (obj) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(obj);
    }
    if (context.window)
        lv_obj_delete(context.window);
    memset(&context, 0, sizeof(context));
}

lv_result_t tablet_music_player_create(lv_obj_t *main)
{
    lv_obj_t *body;
    lv_obj_t *left;
    lv_obj_t *right;

    if (context.window)
        return LV_RESULT_INVALID;
    memset(&context, 0, sizeof(context));
    context.main = main;
    context.font = tablet_font_get_freetype_font(22);
    if (!context.font)
        context.font = tablet_font_get_montserrat_font(24);
    context.font_small = tablet_font_get_freetype_font(TABLET_UI_SIZE_TEXT_S);
    if (!context.font_small)
        context.font_small = context.font;
    context.current_index = -1;
    /* 0-100 maps to ASLC -80..+20dB; 60% is -20dB (too quiet), 80% ≈ 0dB. */
    context.volume = 80;
    snprintf(context.scan_dir, MAX_PATH_LEN, "%s", MUSIC_DIR);

    context.window = lv_obj_create(lv_display_get_screen_active(lv_display_get_default()));
    lv_obj_remove_style_all(context.window);
    lv_obj_set_size(context.window, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(context.window, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(context.window, LV_OPA_COVER, 0);
    tablet_create_top(context.window, i18n_text("Music Player", "音乐播放器"), event_handler_btn_back, main);

    body = lv_obj_create(context.window);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, LV_PCT(100), LV_PCT(90));
    lv_obj_align(body, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_pad_all(body, 10, 0);
    lv_obj_set_style_pad_bottom(body, 10 + TABLET_HOME_BAR_H, 0);
    lv_obj_set_style_pad_column(body, 10, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(body, LV_DIR_NONE);

    /* left: fixed now playing panel, never scrolls */
    left = lv_obj_create(body);
    lv_obj_remove_style_all(left);
    lv_obj_set_size(left, LV_PCT(40), LV_PCT(100));
    lv_obj_remove_flag(left, LV_OBJ_FLAG_FLEX_IN_NEW_TRACK);
    lv_obj_set_style_bg_color(left, lv_color_hex(COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(left, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(left, 8, 0);
    lv_obj_set_style_pad_all(left, 10, 0);
    lv_obj_set_style_pad_row(left, 8, 0);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(left, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(left, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(left, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(left, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *cover = make_label(left, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(cover, tablet_font_get_freetype_font(32), 0);
    lv_obj_set_style_text_color(cover, lv_color_hex(COLOR_ACCENT), 0);

    context.now_title = make_label(left, "");
    lv_obj_set_width(context.now_title, LV_PCT(100));
    lv_obj_set_style_text_align(context.now_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(context.now_title, LV_LABEL_LONG_WRAP);

    context.now_info = make_small_label(left, "");
    lv_obj_set_width(context.now_info, LV_PCT(100));
    lv_obj_set_style_text_align(context.now_info, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(context.now_info, LV_LABEL_LONG_WRAP);

    context.progress = lv_slider_create(left);
    lv_obj_set_width(context.progress, LV_PCT(100));
    lv_obj_set_height(context.progress, 8);
    tablet_ui_style_slider(context.progress);
    lv_slider_set_range(context.progress, 0, 100);
    lv_slider_set_value(context.progress, 0, LV_ANIM_OFF);
    lv_obj_add_event_cb(context.progress, progress_cb, LV_EVENT_VALUE_CHANGED, NULL);

    context.progress_label = make_small_label(left, "00:00 / 00:00");
    lv_obj_set_width(context.progress_label, LV_PCT(100));
    lv_obj_set_style_text_align(context.progress_label, LV_TEXT_ALIGN_CENTER, 0);

    context.status = make_small_label(left, "");
    lv_obj_set_width(context.status, LV_PCT(100));
    lv_obj_set_style_text_align(context.status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(context.status, LV_LABEL_LONG_WRAP);

    /* transport controls on the left panel: prev / play / next */
    lv_obj_t *ctrl = lv_obj_create(left);
    lv_obj_remove_style_all(ctrl);
    lv_obj_set_size(ctrl, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_remove_flag(ctrl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_column(ctrl, 6, 0);
    lv_obj_set_flex_flow(ctrl, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ctrl, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *prev = make_button(ctrl, i18n_text("Prev", "上一曲"), 84, BTN_H);
    lv_obj_add_event_cb(prev, prev_btn_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *play = make_button(ctrl, i18n_text("Play", "播放"), 84, BTN_H);
    context.play_btn_label = lv_obj_get_child(play, 0);
    lv_obj_add_event_cb(play, play_btn_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *next = make_button(ctrl, i18n_text("Next", "下一曲"), 84, BTN_H);
    lv_obj_add_event_cb(next, next_btn_cb, LV_EVENT_CLICKED, NULL);

    /* volume control */
    context.volume_label = make_small_label(left, "");
    lv_obj_set_width(context.volume_label, LV_PCT(100));
    lv_obj_set_style_text_align(context.volume_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text_fmt(context.volume_label, "%s: %d", i18n_text("Volume", "音量"), context.volume);

    context.volume_slider = lv_slider_create(left);
    lv_obj_set_width(context.volume_slider, LV_PCT(100));
    lv_obj_set_height(context.volume_slider, 8);
    tablet_ui_style_slider(context.volume_slider);
    lv_slider_set_range(context.volume_slider, 0, 100);
    lv_slider_set_value(context.volume_slider, context.volume, LV_ANIM_OFF);
    lv_obj_add_event_cb(context.volume_slider, volume_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* right: local playlist */
    right = lv_obj_create(body);
    lv_obj_remove_style_all(right);
    lv_obj_set_size(right, LV_PCT(60), LV_PCT(100));
    lv_obj_remove_flag(right, LV_OBJ_FLAG_FLEX_IN_NEW_TRACK);
    lv_obj_set_style_pad_row(right, 6, 0);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(right, LV_DIR_NONE);

    lv_obj_t *head = make_small_label(right, i18n_text("Tap a song to play", "点选歌曲开始播放"));
    lv_obj_set_width(head, LV_PCT(100));

    /* directory operations: open folder / go to parent / rescan */
    lv_obj_t *dirbar = lv_obj_create(right);
    lv_obj_remove_style_all(dirbar);
    lv_obj_set_size(dirbar, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_remove_flag(dirbar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_column(dirbar, 6, 0);
    lv_obj_set_flex_flow(dirbar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dirbar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *btn_up = make_button(dirbar, i18n_text("Up", "上一级"), 96, BTN_H);
    lv_obj_add_event_cb(btn_up, up_dir_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_rescan = make_button(dirbar, i18n_text("Rescan", "重新扫描"), 120, BTN_H);
    lv_obj_add_event_cb(btn_rescan, rescan_cb, LV_EVENT_CLICKED, NULL);

    context.dir_label = make_small_label(right, context.scan_dir);
    lv_obj_set_width(context.dir_label, LV_PCT(100));
    lv_label_set_long_mode(context.dir_label, LV_LABEL_LONG_DOT);

    context.list = lv_list_create(right);
    lv_obj_set_width(context.list, LV_PCT(100));
    lv_obj_set_flex_grow(context.list, 1);
    lv_obj_set_style_bg_color(context.list, lv_color_hex(COLOR_PANEL), 0);
    lv_obj_set_style_bg_opa(context.list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(context.list, 0, 0);
    lv_obj_set_style_text_color(context.list, lv_color_hex(COLOR_TEXT), 0);
    lv_obj_set_style_text_color(context.list, lv_color_hex(COLOR_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(context.list, lv_color_hex(COLOR_PANEL_DARK), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(context.list, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_text_font(context.list, context.font_small, LV_PART_ITEMS);
    lv_obj_set_style_pad_all(context.list, 4, 0);
    lv_obj_set_style_pad_row(context.list, 2, 0);
    lv_obj_set_style_radius(context.list, 6, 0);
    lv_obj_set_style_text_font(context.list, context.font_small, 0);

    context.progress_timer = lv_timer_create(progress_timer_cb, 500, NULL);

    update_now_playing();
    refresh_list();
    apply_volume();

    return LV_RESULT_OK;
}
