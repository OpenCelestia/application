// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Storage helpers for the shared dashcam core. Luna uses the framework
 * storage service (tfcard hotplug status); Nova checks the mount_install.sh
 * mount directly (DASHCAM_USE_STORAGE_SERVICE=0) because its SD is
 * non-removable and already mounted — the tfcard service must not remount it.
 */
#define LOG_TAG "DASHCAM_STORAGE"

#include "dashcam_storage.h"
#include "dashcam_platform.h"

#if DASHCAM_USE_STORAGE_SERVICE
#include "storage.h"
#endif
#include "log.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#if DASHCAM_USE_STORAGE_SERVICE
static storage_t *s_storage;
#endif
static int s_inited;

/* Must match dashcam_storage_dir_e order.
 * LoopVideo=loop video, Photo=photo, AlarmEvent=alarm event, ParkingEvent=parking event */
static const char *const s_dashcam_subdirs[DASHCAM_DIR_COUNT] = {
    "LoopVideo",
    "Photo",
    "AlarmEvent",
    "ParkingEvent",
};

static int dashcam_path_usable(const char *mount, int need_write)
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

static int dashcam_mkdir_p(const char *path)
{
    if (!path || path[0] == '\0')
        return -1;
    if (mkdir(path, 0755) == 0 || errno == EEXIST)
        return 0;
    log_warn("dashcam mkdir failed: %s (%d)", path, errno);
    return -1;
}

#if DASHCAM_USE_STORAGE_SERVICE
static int dashcam_storage_service_normal(void)
{
    return s_inited && s_storage != NULL && s_storage->tfcard != NULL &&
           s_storage->tfcard->get_status() == STORAGE_TFCARD_STATUS_NORMAL;
}
#endif

static const char *dashcam_storage_get_mount(void)
{
    const char *dir;

#if DASHCAM_USE_STORAGE_SERVICE
    if (dashcam_storage_service_normal() &&
        s_storage->tfcard->get_mounted_dir != NULL) {
        dir = s_storage->tfcard->get_mounted_dir();
        if (dir != NULL && dir[0] != '\0')
            return dir;
    }
#endif

    if (dashcam_path_usable(DASHCAM_STORAGE_MOUNT, 0))
        return DASHCAM_STORAGE_MOUNT;

    return NULL;
}

int dashcam_storage_ensure_dirs(void)
{
    const char *mount;
    char root[300];
    char path[360];
    int i;
    int failed = 0;

    mount = dashcam_storage_get_mount();
    if (mount == NULL)
        return -1;

    if (snprintf(root, sizeof(root), "%s/%s", mount, DASHCAM_STORAGE_ROOT_NAME) >= (int)sizeof(root))
        return -1;
    if (dashcam_mkdir_p(root) != 0)
        return -1;

    for (i = 0; i < (int)DASHCAM_DIR_COUNT; i++) {
        if (snprintf(path, sizeof(path), "%s/%s", root, s_dashcam_subdirs[i]) >=
            (int)sizeof(path)) {
            failed = 1;
            continue;
        }
        if (dashcam_mkdir_p(path) != 0)
            failed = 1;
    }

    if (failed) {
        log_warn("dashcam: some subdirs under %s could not be created", root);
        return -1;
    }

    /* Called from the record loop every retry: log the success once, not
     * every pass (the warn above covers failures). */
    {
        static int s_dirs_ready_logged;

        if (!s_dirs_ready_logged) {
            log_info("dashcam dirs ready under %s", root);
            s_dirs_ready_logged = 1;
        }
    }
    return 0;
}

int dashcam_storage_init(void)
{
    if (s_inited)
        return 0;

#if DASHCAM_USE_STORAGE_SERVICE
    if (storage_open(&s_storage) != 0 || s_storage == NULL || s_storage->tfcard == NULL) {
        log_error("storage_open failed");
        s_storage = NULL;
        return -1;
    }

    if (s_storage->tfcard->init(DASHCAM_STORAGE_MOUNT) != 0)
        log_warn("tfcard init returned error (card may be absent)");
#endif

    s_inited = 1;

    /* Create the dashcam root + subdirs when the volume is already mounted. */
    if (dashcam_storage_is_ready()) {
        if (dashcam_storage_ensure_dirs() != 0)
            log_warn("dashcam: ensure_dirs failed at init (will retry on record)");
    }

    return 0;
}

void dashcam_storage_deinit(void)
{
#if DASHCAM_USE_STORAGE_SERVICE
    /* storage singleton is shared with other apps; keep it open. Only drop ref. */
    s_storage = NULL;
#endif
    s_inited = 0;
}

int dashcam_storage_is_ready(void)
{
#if DASHCAM_USE_STORAGE_SERVICE
    if (dashcam_storage_service_normal())
        return 1;

    /* Avoid recursing through init when called from init itself. */
    if (!s_inited) {
        if (dashcam_storage_init() == 0 && dashcam_storage_service_normal())
            return 1;
    }
#endif

    return dashcam_path_usable(DASHCAM_STORAGE_MOUNT, 1);
}

int dashcam_storage_get_subdir(dashcam_storage_dir_e which,
                               char *out_path, size_t out_len)
{
    const char *mount;
    char root[300];

    if (!out_path || out_len < 2)
        return -1;
    if (which < 0 || which >= DASHCAM_DIR_COUNT)
        return -1;

    mount = dashcam_storage_get_mount();
    if (mount == NULL)
        return -1;

    if (snprintf(root, sizeof(root), "%s/%s", mount, DASHCAM_STORAGE_ROOT_NAME) >= (int)sizeof(root))
        return -1;
    if (dashcam_mkdir_p(root) != 0)
        return -1;

    if (snprintf(out_path, out_len, "%s/%s", root, s_dashcam_subdirs[which]) >= (int)out_len)
        return -1;
    if (dashcam_mkdir_p(out_path) != 0)
        return -1;

    return 0;
}

int dashcam_storage_get_dir(char *out_path, size_t out_len)
{
    /* Ensure full dashcam tree exists; recorder uses LoopVideo. */
    (void)dashcam_storage_ensure_dirs();
    return dashcam_storage_get_subdir(DASHCAM_DIR_LOOP_VIDEO, out_path, out_len);
}

long dashcam_storage_get_free_mb(void)
{
    const char *mount = dashcam_storage_get_mount();
    struct statvfs st;
    unsigned long long free_bytes;

    if (mount == NULL || statvfs(mount, &st) != 0)
        return -1;

    free_bytes = (unsigned long long)st.f_bavail * (unsigned long long)st.f_frsize;
    return (long)(free_bytes / (1024ULL * 1024ULL));
}

/** Sum regular-file bytes/count under one directory (non-recursive). */
static void dashcam_storage_sum_dir(const char *dir, long *out_mb, int *out_files)
{
    DIR *dp;
    struct dirent *ent;
    unsigned long long total = 0;
    int files = 0;

    *out_mb = 0;
    *out_files = 0;

    dp = opendir(dir);
    if (!dp)
        return;

    while ((ent = readdir(dp)) != NULL) {
        char path[512];
        struct stat st;

        if (ent->d_name[0] == '.')
            continue;
        if (snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >= (int)sizeof(path))
            continue;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        total += (unsigned long long)st.st_size;
        files++;
    }
    closedir(dp);

    *out_mb = (long)(total / (1024ULL * 1024ULL));
    *out_files = files;
}

int dashcam_storage_get_usage(dashcam_storage_usage_t *out)
{
    const char *mount;
    struct statvfs st;
    unsigned long long block_bytes;
    int i;

    if (out == NULL)
        return -1;
    memset(out, 0, sizeof(*out));

    mount = dashcam_storage_get_mount();
    if (mount == NULL || statvfs(mount, &st) != 0 || st.f_blocks == 0)
        return -1;

    block_bytes = (unsigned long long)st.f_frsize;
    out->total_mb = (long)((unsigned long long)st.f_blocks * block_bytes /
                           (1024ULL * 1024ULL));
    out->free_mb = (long)((unsigned long long)st.f_bavail * block_bytes /
                          (1024ULL * 1024ULL));
    out->used_mb = out->total_mb > out->free_mb ? out->total_mb - out->free_mb : 0;

    for (i = 0; i < (int)DASHCAM_DIR_COUNT; i++) {
        char dir[360];

        if (dashcam_storage_get_subdir((dashcam_storage_dir_e)i, dir, sizeof(dir)) != 0)
            continue;
        dashcam_storage_sum_dir(dir, &out->dir_mb[i], &out->dir_files[i]);
    }

    return 0;
}

static int dashcam_find_oldest(const char *dir, char *out_path, size_t out_len)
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

/** Total size (MiB) of reclaimable *.mp4 segments in the loop dir. */
static long dashcam_sum_segments_mb(const char *dir)
{
    DIR *dp;
    struct dirent *ent;
    unsigned long long total = 0;

    dp = opendir(dir);
    if (!dp)
        return 0;
    while ((ent = readdir(dp)) != NULL) {
        char path[512];
        struct stat st;
        size_t len = strlen(ent->d_name);

        if (ent->d_name[0] == '.')
            continue;
        if (len < 4 || strcmp(ent->d_name + len - 4, ".mp4") != 0)
            continue;
        if (snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >= (int)sizeof(path))
            continue;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
            total += (unsigned long long)st.st_size;
    }
    closedir(dp);
    return (long)(total / (1024ULL * 1024ULL));
}

/** Remove a segment's sidecar index/config files along with its .mp4. */
static void dashcam_unlink_segment_sidecars(const char *mp4_path)
{
    char sidecar[512];

    if (snprintf(sidecar, sizeof(sidecar), "%s.idxbin", mp4_path) < (int)sizeof(sidecar))
        (void)unlink(sidecar);
    if (snprintf(sidecar, sizeof(sidecar), "%s.subcfg", mp4_path) < (int)sizeof(sidecar))
        (void)unlink(sidecar);
}

/** Drop orphan .idxbin/.subcfg whose .mp4 is gone (legacy cleanups only
 *  unlinked the mp4). Keeps the listing clean for playback/phone browsing. */
static void dashcam_sweep_orphan_sidecars(const char *dir)
{
    DIR *dp;
    struct dirent *ent;

    dp = opendir(dir);
    if (!dp)
        return;
    while ((ent = readdir(dp)) != NULL) {
        char path[512];
        char base[512];
        char mp4[512];
        size_t len = strlen(ent->d_name);
        size_t suffix;

        if (ent->d_name[0] == '.')
            continue;
        if (len > 7 && strcmp(ent->d_name + len - 7, ".idxbin") == 0)
            suffix = 7;
        else if (len > 7 && strcmp(ent->d_name + len - 7, ".subcfg") == 0)
            suffix = 7;
        else
            continue;
        if (snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >= (int)sizeof(path))
            continue;
        snprintf(base, sizeof(base), "%s", path);
        base[strlen(path) - suffix] = '\0';
        if (snprintf(mp4, sizeof(mp4), "%s.mp4", base) >= (int)sizeof(mp4))
            continue;
        if (access(mp4, F_OK) == 0)
            continue; /* sidecar of a live segment */
        if (unlink(path) == 0)
            log_info("loop-record: removed orphan sidecar %s", ent->d_name);
    }
    closedir(dp);
}

int dashcam_storage_ensure_free(long need_mb)
{
    char dir[360];
    int guard;

    if (need_mb <= 0)
        return 0;

    /* Only reclaim space from loop-video segments. */
    if (dashcam_storage_get_subdir(DASHCAM_DIR_LOOP_VIDEO, dir, sizeof(dir)) != 0)
        return -1;

    dashcam_sweep_orphan_sidecars(dir);

    /*
     * Reachability clamp (small-card guard): when even deleting EVERY loop
     * segment cannot reach the configured floor (DASHCAM_MIN_FREE_MB is sized
     * for big cards), the old loop kept deleting the just-finished segment at
     * every cut, leaving only the unfinalized active file — nothing playable
     * ever survived. Clamp the effective floor to half the current free space
     * instead: the just-finished segment is kept, and the delete-oldest loop
     * below maintains that clamped floor once space runs low again.
     */
    {
        long free_mb = dashcam_storage_get_free_mb();
        long reclaimable_mb = dashcam_sum_segments_mb(dir);

        if (free_mb >= 0 && free_mb + reclaimable_mb < need_mb) {
            long clamped = free_mb / 2;
            static int s_clamp_logged;

            if (clamped > 0 && clamped < need_mb) {
                if (!s_clamp_logged) {
                    log_warn("loop-record: floor %ldMB unreachable on this volume "
                             "(free=%ldMB + segments=%ldMB); clamping to ~half free",
                             need_mb, free_mb, reclaimable_mb);
                    s_clamp_logged = 1;
                }
                need_mb = clamped;
            }
        }
    }

    for (guard = 0; guard < 4096; guard++) {
        long free_mb = dashcam_storage_get_free_mb();
        char oldest[512];

        if (free_mb < 0)
            return -1;
        if (free_mb >= need_mb)
            return 0;

        if (dashcam_find_oldest(dir, oldest, sizeof(oldest)) != 0) {
            /* Volume smaller than the floor (small card vs DASHCAM_MIN_FREE_MB
             * sized for high-bitrate dual-track recording): clamp the need to
             * half the free space so recording still works. Once loop segments
             * exist, the delete-oldest path above maintains the configured
             * floor as usual. */
            long clamped = free_mb / 2;
            static int s_clamp_logged;

            if (clamped > 0 && clamped < need_mb) {
                if (!s_clamp_logged) {
                    log_warn("loop-record: free=%ldMB below floor=%ldMB with nothing to delete; "
                             "clamping need to %ldMB (small card)",
                             free_mb, need_mb, clamped);
                    s_clamp_logged = 1;
                }
                return 0;
            }
            log_warn("loop-record: no segment to delete but free=%ldMB < need=%ldMB",
                     free_mb, need_mb);
            return -1;
        }

        if (unlink(oldest) != 0) {
            log_warn("loop-record: unlink failed: %s", oldest);
            return -1;
        }
        dashcam_unlink_segment_sidecars(oldest);
        log_info("loop-record: deleted oldest segment %s (free was %ldMB)", oldest, free_mb);
    }

    log_warn("loop-record: still short of %ldMB free after 4096 deletions", need_mb);
    return -1;
}
