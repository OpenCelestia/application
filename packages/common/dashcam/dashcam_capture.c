// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Dashcam still capture from the picture channel (per-form roles resolved via
 * fw_video_config.json; record-role fallback comes from dashcam_platform.h).
 */
#define LOG_TAG "DASHCAM_CAPTURE"

#include "dashcam_capture.h"
#include "dashcam_core.h"
#include "dashcam_storage.h"
#include "dashcam_platform.h"

#include "app_main.h"
#include "multimedia.h"
#include "system_memory.h"
#include "log.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DASHCAM_PIPELINE_READY_WAIT_MS  2000

/* Sub-image footer appended after the main JPEG — same layout/magic as the
 * Nova camera app (tablet_camera_capture.c), so either album can read it.
 * PC viewers stop at the main JPEG EOI and ignore the trailing bytes. */
#define DASHCAM_PHOTO_SUB_MAGIC "NOVAJPG2"

typedef struct {
    char magic[8];
    uint32_t sub_size;
    uint16_t sub_w;
    uint16_t sub_h;
} dashcam_photo_sub_footer_t;

static pthread_t s_worker;
static volatile int s_busy;
static int s_worker_joinable;
static unsigned s_snap_seq;

static int dashcam_capture_picture_stream(multimedia_t *mm)
{
    int idx = -1;

    if (!mm || !mm->camera || !mm->camera->stream_index_by_role)
        return -1;

    /* Picture = MJPEG on main VI (group 0); preferred for full-res stills. */
    if (mm->camera->stream_index_by_role("picture", &idx) == 0 && idx >= 0)
        return idx;
    if (mm->camera->stream_index_by_role("main", &idx) == 0 && idx >= 0)
        return idx;
    if (mm->camera->stream_index_by_role(DASHCAM_ROLE_RECORD, &idx) == 0 && idx >= 0)
        return idx;
    return -1;
}

static void dashcam_stamp_photo_path(char *buf, size_t len, const char *dir)
{
    time_t t = time(NULL);
    struct tm tmv;
    struct tm *tm = localtime_r(&t, &tmv);
    unsigned seq = ++s_snap_seq;

    if (!buf || len == 0)
        return;
    if (!tm) {
        snprintf(buf, len, "%s/SNAP_%u.jpg", dir ? dir : "", seq);
        return;
    }
    /* Include seq so same-second snaps (or wall-clock jump) never overwrite. */
    snprintf(buf, len, "%s/SNAP_%04d%02d%02d_%02d%02d%02d_%u.jpg",
             dir ? dir : "",
             tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
             tm->tm_hour, tm->tm_min, tm->tm_sec, seq);
}

/* Parse SOF0/SOF2 for the sub JPEG dimensions (MCU-aligned sanity check). */
static int dashcam_photo_jpeg_size(const uint8_t *p, size_t len,
                                   uint16_t *w, uint16_t *h)
{
    size_t i;

    if (!p || len < 10 || p[0] != 0xff || p[1] != 0xd8)
        return -1;
    i = 2;
    while (i + 9 < len) {
        unsigned seglen;

        if (p[i] != 0xff) {
            i++;
            continue;
        }
        while (i < len && p[i] == 0xff)
            i++;
        if (i >= len)
            break;
        if (p[i] == 0xc0 || p[i] == 0xc2) {
            *h = (uint16_t)((p[i + 4] << 8) | p[i + 5]);
            *w = (uint16_t)((p[i + 6] << 8) | p[i + 7]);
            return (*w >= 16 && *h >= 16 && (*w % 16) == 0 && (*h % 16) == 0) ? 0 : -1;
        }
        if (p[i] == 0xd8 || p[i] == 0xd9 || p[i] == 0x01 || (p[i] >= 0xd0 && p[i] <= 0xd7)) {
            i++;
            continue;
        }
        if (i + 2 >= len)
            return -1;
        seglen = ((unsigned)p[i + 1] << 8) | p[i + 2];
        if (seglen < 2)
            return -1;
        i += 1 + seglen;
    }
    return -1;
}

static int dashcam_photo_append_sub(const char *path, const void *jpg, size_t len)
{
    dashcam_photo_sub_footer_t footer;
    uint16_t w = 0;
    uint16_t h = 0;
    FILE *fp;

    if (dashcam_photo_jpeg_size((const uint8_t *)jpg, len, &w, &h) != 0)
        return -1;
    fp = fopen(path, "ab");
    if (!fp)
        return -1;
    if (fwrite(jpg, 1, len, fp) != len) {
        fclose(fp);
        return -1;
    }
    memset(&footer, 0, sizeof(footer));
    memcpy(footer.magic, DASHCAM_PHOTO_SUB_MAGIC, 8);
    footer.sub_size = (uint32_t)len;
    footer.sub_w = w;
    footer.sub_h = h;
    if (fwrite(&footer, 1, sizeof(footer), fp) != sizeof(footer)) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    log_info("snap: sub jpeg %ux%u %zu bytes appended", (unsigned)w, (unsigned)h, len);
    return 0;
}

int dashcam_capture_photo_load_sub(const char *path, void **data, size_t *size,
                                   unsigned *width, unsigned *height)
{
    dashcam_photo_sub_footer_t footer;
    FILE *fp;
    long file_size;
    void *buf;

    if (!path || !data || !size)
        return -1;
    *data = NULL;
    *size = 0;
    fp = fopen(path, "rb");
    if (!fp)
        return -1;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return -1;
    }
    file_size = ftell(fp);
    if (file_size < (long)sizeof(footer) ||
        fseek(fp, file_size - (long)sizeof(footer), SEEK_SET) != 0 ||
        fread(&footer, 1, sizeof(footer), fp) != sizeof(footer) ||
        memcmp(footer.magic, DASHCAM_PHOTO_SUB_MAGIC, 8) != 0 ||
        footer.sub_size < 10 ||
        (long)footer.sub_size + (long)sizeof(footer) > file_size ||
        fseek(fp, file_size - (long)sizeof(footer) - (long)footer.sub_size,
              SEEK_SET) != 0) {
        fclose(fp);
        return -1;
    }
    buf = system_malloc(footer.sub_size);
    if (!buf) {
        fclose(fp);
        return -1;
    }
    if (fread(buf, 1, footer.sub_size, fp) != footer.sub_size) {
        system_free(buf);
        fclose(fp);
        return -1;
    }
    fclose(fp);
    *data = buf;
    *size = footer.sub_size;
    if (width)
        *width = footer.sub_w;
    if (height)
        *height = footer.sub_h;
    return 0;
}

/* Append the small sub JPEG (NOVAJPG2) after the saved main photo. Retries
 * like the camera app: the snapshot encoder may still be closing. */
static void dashcam_capture_append_sub(multimedia_t *mm, const char *path)
{
    const char *role = DASHCAM_ROLE_PICTURE_SUB;
    int sub_idx = -1;
    int attempt;

    if (role == NULL || mm == NULL || mm->camera == NULL ||
        mm->camera->stream_index_by_role == NULL ||
        mm->camera->stream_index_by_role(role, &sub_idx) != 0 || sub_idx < 0)
        return;

    for (attempt = 0; attempt < 3; attempt++) {
        media_capture_picture_param_t sub_param;
        void *sub_data = NULL;
        size_t sub_len = 0;

        usleep(attempt == 0 ? 100 * 1000 : 200 * 1000);
        memset(&sub_param, 0, sizeof(sub_param));
        sub_param.format = 1; /* JPEG into buffer (no save_path) */
        if (mm->camera->capture_picture(sub_idx, &sub_param, &sub_data, &sub_len) == 0 &&
            sub_data && sub_len > 0 &&
            dashcam_photo_append_sub(path, sub_data, sub_len) == 0) {
            system_free(sub_data);
            return;
        }
        log_warn("snap: sub jpeg capture failed attempt=%d", attempt + 1);
        if (sub_data)
            system_free(sub_data);
    }
}

static void dashcam_capture_wait_pipeline_ready(void)
{
    multimedia_t *mm = (multimedia_t *)app_main_get_multimedia();
    int ret = MULTIMEDIA_ERROR_INVALID_STATE;

    if (mm && mm->camera && mm->camera->wait_video_pipeline_ready)
        ret = mm->camera->wait_video_pipeline_ready(DASHCAM_PIPELINE_READY_WAIT_MS);

    if (ret != MULTIMEDIA_OK)
        log_warn("snap: pipeline settle timeout (%dms)", DASHCAM_PIPELINE_READY_WAIT_MS);
}

static int dashcam_capture_sync(void)
{
    multimedia_t *mm;
    char dir[360];
    char path[420];
    media_capture_picture_param_t param;
    void *jpeg = NULL;
    size_t jpeg_len = 0;
    int stream_idx;
    int ret;

    if (!dashcam_storage_is_ready()) {
        log_warn("snap: storage volume not ready");
        return -1;
    }
    if (dashcam_storage_get_subdir(DASHCAM_DIR_PHOTO, dir, sizeof(dir)) != 0) {
        log_warn("snap: Photo dir unavailable");
        return -1;
    }

    mm = (multimedia_t *)app_main_get_multimedia();
    if (!mm || !mm->camera || !mm->camera->capture_picture) {
        log_warn("snap: camera capture API unavailable");
        return -1;
    }

    stream_idx = dashcam_capture_picture_stream(mm);
    if (stream_idx < 0) {
        log_warn("snap: no picture/main/%s stream", DASHCAM_ROLE_RECORD);
        return -1;
    }

    dashcam_stamp_photo_path(path, sizeof(path), dir);
    memset(&param, 0, sizeof(param));
    param.save_path = path;
    param.format = 1; /* JPEG */

    log_info("snap: capture stream=%d -> %s", stream_idx, path);
    ret = mm->camera->capture_picture(stream_idx, &param, &jpeg, &jpeg_len);
    if (ret != 0) {
        log_warn("snap: capture_picture failed ret=%d", ret);
        return -1;
    }

    /* With save_path set, multimedia frees the buffer and returns *data=NULL.
     * Free defensively if a future API change returns memory. */
    if (jpeg != NULL) {
        system_free(jpeg);
        jpeg = NULL;
        jpeg_len = 0;
    }

    log_info("snap: saved %s", path);

    /* Nova: embed a small sub JPEG for the on-device album (no-op on Luna). */
    dashcam_capture_append_sub(mm, path);
    return 0;
}

static void dashcam_capture_finish_worker(void)
{
    /* capture_picture returns after restore request; wait for HAL/VENC settle. */
    dashcam_capture_wait_pipeline_ready();
    s_busy = 0;
}

static int dashcam_capture_wait_pre_snap_ready(void)
{
    int guard;

    for (guard = 0; guard < 100; guard++) {
        multimedia_t *mm = (multimedia_t *)app_main_get_multimedia();
        int ready = 1;

        if (!dashcam_core_is_running())
            return -1;
        if (mm && mm->camera && mm->camera->is_video_pipeline_ready)
            ready = mm->camera->is_video_pipeline_ready();
        if (ready)
            return 0;
        usleep(20 * 1000);
    }
    return -1;
}

static void *dashcam_capture_worker(void *arg)
{
    (void)arg;

    if (dashcam_capture_wait_pre_snap_ready() != 0) {
        log_warn("snap: video pipeline not settled, abort");
        s_busy = 0;
        return NULL;
    }

    (void)dashcam_capture_sync();
    dashcam_capture_finish_worker();
    return NULL;
}

int dashcam_capture_ready(void)
{
    multimedia_t *mm;

    if (s_busy)
        return 0;
    if (!dashcam_core_is_running())
        return 0;

    mm = (multimedia_t *)app_main_get_multimedia();
    if (!mm || !mm->camera)
        return 0;

    /* Older libmultimedia without settle API: treat as ready. */
    if (!mm->camera->is_video_pipeline_ready)
        return 1;

    return mm->camera->is_video_pipeline_ready();
}

int dashcam_capture_trigger(void)
{
    int guard;

    /* Pipeline starts on a worker; wait briefly so early snap taps still work. */
    for (guard = 0; !dashcam_core_is_running() && dashcam_core_is_starting() &&
         guard < 150; guard++)
        usleep(20 * 1000);

    if (!dashcam_core_is_running()) {
        log_warn("snap: pipeline not ready");
        return -1;
    }
    if (s_busy)
        return -1;

    s_busy = 1;
    if (pthread_create(&s_worker, NULL, dashcam_capture_worker, NULL) != 0) {
        int ret;

        log_warn("snap: worker create failed, running inline");
        if (dashcam_capture_wait_pre_snap_ready() != 0) {
            log_warn("snap: video pipeline not settled");
            s_busy = 0;
            return -1;
        }
        ret = dashcam_capture_sync();
        dashcam_capture_finish_worker();
        return (ret == 0) ? 0 : -1;
    }
    /* Joinable so destroy can wait instead of racing a detached snap worker. */
    s_worker_joinable = 1;
    return 0;
}

int dashcam_capture_busy(void)
{
    return s_busy;
}

/** Block until in-flight snap finishes (call from UI destroy / core stop). */
void dashcam_capture_wait_idle(void)
{
    if (s_worker_joinable) {
        pthread_join(s_worker, NULL);
        s_worker_joinable = 0;
        return;
    }

    /* Inline snap path (pthread_create failed): poll until busy clears. */
    {
        int guard;

        for (guard = 0; guard < 250 && s_busy; guard++)
            usleep(20 * 1000);
        if (s_busy)
            log_warn("snap: still busy after destroy wait");
    }
}
