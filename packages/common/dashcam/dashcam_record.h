// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Loop recording for the shared dashcam core: configurable MP4 segments on the
 * record H.264 stream (per-form role in dashcam_platform.h) with automatic
 * deletion of the oldest segment when space runs low. A dedicated worker
 * thread drives recorder start/stop so the LVGL thread never blocks.
 */
#ifndef APPLICATION_DASHCAM_RECORD_H
#define APPLICATION_DASHCAM_RECORD_H

#include <stddef.h>

typedef struct {
    int recording;          /**< 1 while a segment is being written */
    int card_missing;       /**< 1 when the storage volume is absent/not writable */
    int storage_full;       /**< 1 when the volume is full and no segment could be freed */
    int paused;             /**< 1 when recording is manually stopped (app still open) */
    int segment_elapsed_s;  /**< elapsed seconds of the current segment */
    int session_elapsed_s;  /**< total recorded seconds this dashcam session */
    int segment_count;      /**< number of segments recorded this session */
    long free_mb;           /**< last known free space (MiB), or -1 */
} dashcam_record_status_t;

/** Supported loop segment lengths (minutes). Default: 3. */
#define DASHCAM_SEGMENT_MIN_1   1
#define DASHCAM_SEGMENT_MIN_3   3
#define DASHCAM_SEGMENT_MIN_5   5
#define DASHCAM_SEGMENT_MIN_10  10

int dashcam_record_start(void);
void dashcam_record_stop(void);
int dashcam_record_is_active(void);
/** Manually pause/resume loop recording while the app stays open (0=record, 1=stop). */
void dashcam_record_set_paused(int paused);
int dashcam_record_is_paused(void);
void dashcam_record_get_status(dashcam_record_status_t *out);

/**
 * @brief Set loop segment length in minutes (1 / 3 / 5 / 10).
 * @details While the worker runs, the new length applies from the next segment
 *          cut (the recorder set_max_duration / MP4 index hint keeps the value
 *          captured at session start).
 */
void dashcam_record_set_segment_minutes(int minutes);
int dashcam_record_get_segment_minutes(void);

/**
 * @brief Copy the path of the currently open (not yet finalized) segment.
 * @details The MP4 index (moov) is written only when the segment closes, so
 *          this file cannot be played back yet. Returns empty when no segment
 *          is mid-write (paused-and-finalized or stopped). The playback
 *          browser uses this to filter/tap-guard the active file.
 * @param out Buffer receiving the NUL-terminated path.
 * @param out_len Size of out.
 * @return 1 when an unfinalized segment exists (out filled), 0 otherwise.
 */
int dashcam_record_get_active_path(char *out, size_t out_len);

/** Force audio stream 0 to G711A @ 8 kHz (RTSP PCMA + MP4 alaw). Safe to call early. */
void dashcam_audio_ensure_g711a(void);

#endif /* APPLICATION_DASHCAM_RECORD_H */
