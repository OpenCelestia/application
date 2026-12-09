#define LOG_TAG "TABLET_APP_ENTRY_MUSIC_PLAYER"

#include "tablet_music_player.h"

#define APP_ENTRY_EXPORT __attribute__((visibility("default"))) __attribute__((used))

APP_ENTRY_EXPORT int app_entry_start_music_player(lv_obj_t *main)
{
    if (!main)
        return -1;
    if (tablet_music_player_create(main) != LV_RESULT_OK)
        return -1;
    lv_obj_add_flag(main, LV_OBJ_FLAG_HIDDEN);
    return 0;
}

static int (*const s_keep_app_entry_music_player)(lv_obj_t *) = app_entry_start_music_player;
