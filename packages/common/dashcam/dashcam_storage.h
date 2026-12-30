// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Storage helpers for the shared dashcam core: mount detection, dashcam tree
 * layout, capacity query, and loop-recording cleanup. Mount point / root name
 * / detection mode come from dashcam_platform.h (per-form Makefile overrides).
 *
 * Layout on the recording volume (names identical on Luna and Nova):
 *   <mount>/<DASHCAM_STORAGE_ROOT_NAME>/
 *     LoopVideo/      — loop video (current recorder output)
 *     Photo/          — photo
 *     AlarmEvent/     — alarm event (reserved)
 *     ParkingEvent/   — parking event (reserved)
 *
 * The tree is dashcam-owned and must never be shared with other apps: the
 * loop cleanup unlinks oldest *.mp4 inside LoopVideo/ only.
 */
#ifndef APPLICATION_DASHCAM_STORAGE_H
#define APPLICATION_DASHCAM_STORAGE_H

#include <stddef.h>

/** Subdirectories under the dashcam root (English names; Chinese in comments). */
typedef enum {
    DASHCAM_DIR_LOOP_VIDEO = 0, /**< LoopVideo — loop video */
    DASHCAM_DIR_PHOTO,          /**< Photo — photo */
    DASHCAM_DIR_ALARM,          /**< AlarmEvent — alarm event */
    DASHCAM_DIR_PARKING,        /**< ParkingEvent — parking event */
    DASHCAM_DIR_COUNT
} dashcam_storage_dir_e;

int dashcam_storage_init(void);
void dashcam_storage_deinit(void);

/** @return 1 when the recording volume is mounted and writable, 0 otherwise. */
int dashcam_storage_is_ready(void);

/**
 * @brief Ensure the dashcam root and all standard subdirs exist.
 * @return 0 on success, negative when the volume is absent or mkdir fails.
 */
int dashcam_storage_ensure_dirs(void);

/**
 * @brief Resolve (and create) one dashcam subdirectory.
 * @param which Subdir enum (loop / photo / alarm / parking).
 * @return 0 on success, negative on failure.
 */
int dashcam_storage_get_subdir(dashcam_storage_dir_e which,
                               char *out_path, size_t out_len);

/**
 * @brief Resolve the loop-video directory (<root>/LoopVideo).
 * @details Used by the recorder; equivalent to
 *          dashcam_storage_get_subdir(DASHCAM_DIR_LOOP_VIDEO, ...).
 */
int dashcam_storage_get_dir(char *out_path, size_t out_len);

/** @return free space of the recording volume in MiB, or negative on error. */
long dashcam_storage_get_free_mb(void);

/**
 * @brief Storage usage snapshot for the settings page.
 * @details Volumes come from statvfs on the recording volume; per-dir sizes
 *          and file counts are accumulated over regular files in each of the
 *          four dashcam subdirs.
 */
typedef struct {
    long total_mb;                          /**< Volume total capacity (MiB) */
    long used_mb;                           /**< Volume used (MiB) */
    long free_mb;                           /**< Volume free (MiB) */
    long dir_mb[DASHCAM_DIR_COUNT];         /**< Per-subdir bytes total (MiB) */
    int  dir_files[DASHCAM_DIR_COUNT];      /**< Per-subdir regular file count */
} dashcam_storage_usage_t;

/**
 * @brief Query volume usage plus per-subdir occupancy (settings page).
 * @param out Usage snapshot, filled on success.
 * @return 0 on success (usage fields valid), negative when the volume is
 *         absent or statvfs fails (out zeroed before returning).
 */
int dashcam_storage_get_usage(dashcam_storage_usage_t *out);

/**
 * @brief Ensure at least need_mb free by deleting oldest *.mp4 in LoopVideo.
 * @return 0 when enough space is available (or freed), negative otherwise.
 */
int dashcam_storage_ensure_free(long need_mb);

#endif /* APPLICATION_DASHCAM_STORAGE_H */
