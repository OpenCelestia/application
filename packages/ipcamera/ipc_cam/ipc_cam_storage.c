// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * TF card storage helpers for ipcamera.
 */
#define LOG_TAG "IPCAMERA_STORAGE"

#include "ipc_cam_storage.h"

#include "storage.h"
#include "log.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static storage_t *s_storage;
static int s_inited;
#if defined(IPC_CAM_CARD_PURGE)
static int s_purged_foreign;
#endif
static int s_victim_n;
/* Keeps the recorder off the card until the format result is known. */
static volatile int s_formatting;

static int ipc_cam_path_usable(const char *mount, int need_write)
{
    struct statvfs st;

    if (!mount || mount[0] == '\0')
        return 0;
    if (statvfs(mount, &st) != 0 || st.f_blocks == 0)
        return 0;
    if (need_write && access(mount, W_OK) != 0)
        return 0;
    return 1;
}

int ipc_cam_storage_init(void)
{
    if (s_inited)
        return 0;

    if (storage_open(&s_storage) != 0 || s_storage == NULL || s_storage->tfcard == NULL) {
        log_error("storage_open failed");
        s_storage = NULL;
        return -1;
    }

    if (s_storage->tfcard->init(IPC_CAM_MOUNT_DEFAULT) != 0)
        log_warn("tfcard init returned error (card may be absent)");

    s_inited = 1;
    return 0;
}

static int ipc_cam_storage_do_format(void)
{
    int ret;

    /* Keep storage/tfcard inited: re-init hits REENTRY and drops the mount thread. */
    ret = s_storage->tfcard->format(1);
    s_victim_n = 0;
#if defined(IPC_CAM_CARD_PURGE)
    s_purged_foreign = 0;
#endif

    if (ret != 0)
        log_error("card format failed ret=%d", ret);
    return ret == 0 ? 0 : -1;
}

int ipc_cam_storage_format(void)
{
    int ret;

    if (ipc_cam_storage_init() != 0 || s_storage == NULL ||
        s_storage->tfcard == NULL || s_storage->tfcard->format == NULL)
        return -1;
    s_formatting = 1;
    ret = ipc_cam_storage_do_format();
    s_formatting = 0;
    return ret;
}

void ipc_cam_storage_deinit(void)
{
    /* storage singleton is shared with other apps; keep it open. Only drop ref. */
    s_storage = NULL;
    s_inited = 0;
}

/* NULL when the tfcard service is not running, so its status says nothing. */
static storage_tfcard_ops_t *ipc_cam_tfcard(storage_tfcard_status_e *status)
{
    if (ipc_cam_storage_init() != 0 || s_storage == NULL || s_storage->tfcard == NULL)
        return NULL;
    *status = s_storage->tfcard->get_status();
    return *status == STORAGE_TFCARD_STATUS_DISABLED ? NULL : s_storage->tfcard;
}

static const char *ipc_cam_storage_get_mount(void)
{
    storage_tfcard_status_e status;
    storage_tfcard_ops_t *card = ipc_cam_tfcard(&status);
    const char *dir;

    if (card != NULL) {
        /* FORMAT/EJECTED must not fall back to a still-mounted card. */
        if (status != STORAGE_TFCARD_STATUS_NORMAL)
            return NULL;
        dir = card->get_mounted_dir != NULL ? card->get_mounted_dir() : NULL;
        if (dir != NULL && dir[0] != '\0')
            return dir;
    }
    return ipc_cam_path_usable(IPC_CAM_MOUNT_DEFAULT, 0) ? IPC_CAM_MOUNT_DEFAULT : NULL;
}

int ipc_cam_storage_is_ready(void)
{
    storage_tfcard_status_e status;

    if (s_formatting)
        return 0;
    if (ipc_cam_tfcard(&status) != NULL) {
        if (status == STORAGE_TFCARD_STATUS_NORMAL)
            return 1;
        s_victim_n = 0;
        return 0;
    }
    return ipc_cam_path_usable(IPC_CAM_MOUNT_DEFAULT, 1);
}

#if defined(IPC_CAM_CARD_PURGE)
static int ipc_cam_rm_rf(const char *path)
{
    struct stat st;
    DIR *dp;
    struct dirent *ent;

    if (stat(path, &st) != 0)
        return (errno == ENOENT) ? 0 : -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(path);

    dp = opendir(path);
    if (dp == NULL)
        return -1;
    while ((ent = readdir(dp)) != NULL) {
        char child[512];

        if (ent->d_name[0] == '.' &&
            (ent->d_name[1] == '\0' ||
             (ent->d_name[1] == '.' && ent->d_name[2] == '\0')))
            continue;
        if (snprintf(child, sizeof(child), "%s/%s", path, ent->d_name) >= (int)sizeof(child))
            continue;
        if (ipc_cam_rm_rf(child) != 0)
            log_warn("tf purge: remove failed %s errno=%d", child, errno);
    }
    closedir(dp);
    return rmdir(path);
}

/* Loop recording owns the whole card: drop everything but the record folder. */
static void ipc_cam_storage_purge_except_record(const char *mount)
{
    DIR *dp;
    struct dirent *ent;
    int failed = 0;

    if (s_purged_foreign || mount == NULL || mount[0] == '\0')
        return;

    dp = opendir(mount);
    if (dp == NULL)
        return;

    while ((ent = readdir(dp)) != NULL) {
        char path[512];

        if (ent->d_name[0] == '.' &&
            (ent->d_name[1] == '\0' ||
             (ent->d_name[1] == '.' && ent->d_name[2] == '\0')))
            continue;
        if (strcmp(ent->d_name, IPC_CAM_RECORD_SUBDIR) == 0)
            continue;
        if (snprintf(path, sizeof(path), "%s/%s", mount, ent->d_name) >= (int)sizeof(path)) {
            failed = 1;
            continue;
        }
        if (ipc_cam_rm_rf(path) != 0) {
            log_warn("tf purge: keep failed %s errno=%d", path, errno);
            failed = 1;
            continue;
        }
        log_info("tf purge: removed %s", path);
    }
    closedir(dp);
    if (!failed)
        s_purged_foreign = 1;
}
#endif /* IPC_CAM_CARD_PURGE */

int ipc_cam_storage_get_dir(char *out_path, size_t out_len)
{
    const char *mount;

    if (!out_path || out_len < 2 || s_formatting)
        return -1;

    mount = ipc_cam_storage_get_mount();
    if (mount == NULL)
        return -1;

    if (snprintf(out_path, out_len, "%s/%s", mount, IPC_CAM_RECORD_SUBDIR) >= (int)out_len)
        return -1;

    if (mkdir(out_path, 0755) != 0 && errno != EEXIST)
        return -1;

#if defined(IPC_CAM_CARD_PURGE)
    ipc_cam_storage_purge_except_record(mount);
#endif
    return 0;
}

long ipc_cam_storage_get_free_mb(void)
{
    const char *mount = ipc_cam_storage_get_mount();
    struct statvfs st;
    unsigned long long free_bytes;

    if (mount == NULL || statvfs(mount, &st) != 0)
        return -1;

    free_bytes = (unsigned long long)st.f_bavail * (unsigned long long)st.f_frsize;
    return (long)(free_bytes / (1024ULL * 1024ULL));
}

static int ipc_cam_find_oldest(const char *dir, char *out_path, size_t out_len)
{
    DIR *dp;
    struct dirent *ent;
    time_t oldest = 0;
    int found = 0;

    dp = opendir(dir);
    if (!dp)
        return -1;

    out_path[0] = '\0';
    while ((ent = readdir(dp)) != NULL) {
        char path[512];
        struct stat st;
        size_t len;

        if (ent->d_name[0] == '.')
            continue;
        len = strlen(ent->d_name);
        if (len < 4 || strcmp(ent->d_name + len - 4, ".mp4") != 0)
            continue;
        if (snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >= (int)sizeof(path))
            continue;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        if (!found || st.st_mtime < oldest) {
            oldest = st.st_mtime;
            snprintf(out_path, out_len, "%s", path);
            found = 1;
        }
    }

    closedir(dp);
    return found ? 0 : -1;
}

/* Recordings sort by name, so one readdir pass without stat yields the next
 * few victims. Only %Y is shorter in the format than in the name. */
#define IPC_CAM_DVR_NAME_LEN ((int)sizeof(IPC_CAM_RECORD_NAME) - 1 + 2)
#define IPC_CAM_VICTIM_BATCH 8

static char s_victim[IPC_CAM_VICTIM_BATCH][IPC_CAM_DVR_NAME_LEN + 1];
static int s_victim_i;

static int ipc_cam_is_dvr_name(const char *name)
{
    const char *fmt;

    for (fmt = IPC_CAM_RECORD_NAME; *fmt != '\0'; fmt++) {
        int n;

        if (*fmt != '%') {
            if (*name++ != *fmt)
                return 0;
            continue;
        }
        for (n = *++fmt == 'Y' ? 4 : 2; n > 0; n--, name++) {
            if (*name < '0' || *name > '9')
                return 0;
        }
    }
    return *name == '\0';
}

static int ipc_cam_fill_victims(const char *dir)
{
    DIR *dp = opendir(dir);
    struct dirent *ent;

    s_victim_n = 0;
    s_victim_i = 0;
    if (!dp)
        return -1;
    while ((ent = readdir(dp)) != NULL) {
        const char *name = ent->d_name;
        size_t len = strlen(name);
        int pos;

        if (name[0] == '.' || len < 4 || strcmp(name + len - 4, ".mp4") != 0)
            continue;
        if (!ipc_cam_is_dvr_name(name)) {
            closedir(dp);
            s_victim_n = 0;
            return -1;
        }
        if (s_victim_n == IPC_CAM_VICTIM_BATCH &&
            strcmp(name, s_victim[s_victim_n - 1]) >= 0)
            continue;
        pos = s_victim_n < IPC_CAM_VICTIM_BATCH ? s_victim_n++ : s_victim_n - 1;
        while (pos > 0 && strcmp(s_victim[pos - 1], name) > 0) {
            memcpy(s_victim[pos], s_victim[pos - 1], sizeof(s_victim[0]));
            pos--;
        }
        memcpy(s_victim[pos], name, sizeof(s_victim[0]));
    }
    closedir(dp);
    return s_victim_n > 0 ? 0 : -1;
}

static int ipc_cam_next_victim(const char *dir, char *out_path, size_t out_len)
{
    struct stat st;
    int refill;

    for (refill = 0; refill < 2; refill++) {
        while (s_victim_i < s_victim_n) {
            const char *name = s_victim[s_victim_i++];

            if (snprintf(out_path, out_len, "%s/%s", dir, name) < (int)out_len &&
                stat(out_path, &st) == 0)
                return 0;
        }
        if (ipc_cam_fill_victims(dir) != 0)
            break;
    }
    return ipc_cam_find_oldest(dir, out_path, out_len);
}

int ipc_cam_storage_ensure_free(long need_mb)
{
    char dir[300];
    int guard;

    if (need_mb <= 0)
        return 0;

    if (ipc_cam_storage_get_dir(dir, sizeof(dir)) != 0)
        return -1;

    /* Bounded loop: never delete more than a sane number of files per call. */
    for (guard = 0; guard < 4096; guard++) {
        long free_mb = ipc_cam_storage_get_free_mb();
        char oldest[512];

        if (free_mb < 0)
            return -1;
        if (free_mb >= need_mb)
            return 0;

        if (ipc_cam_next_victim(dir, oldest, sizeof(oldest)) != 0) {
            /* Caller rate-limits; keep this quiet to avoid flood. */
            return -1;
        }

        if (unlink(oldest) != 0) {
            log_warn("loop-record: unlink failed: %s", oldest);
            return -1;
        }
        log_info("loop-record: deleted oldest segment %s (free was %ldMB)", oldest, free_mb);
    }

    /* Guard loop exhausted without reaching need_mb: space is NOT guaranteed. */
    log_warn("loop-record: still short of %ldMB free after 4096 deletions", need_mb);
    return -1;
}
