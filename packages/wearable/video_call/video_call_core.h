// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Luna device-to-device video call core: nebula service, discovery,
 * connect worker, call state machine and talk media session.
 */
#ifndef APPLICATION_VIDEO_CALL_CORE_H
#define APPLICATION_VIDEO_CALL_CORE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "video_call_platform.h"

#include "nebula_protocol.h"

/** Call state of the local device. */
typedef enum {
    VIDEO_CALL_MODE_IDLE = 0,       /**< No call in progress (device list) */
    VIDEO_CALL_MODE_CONNECTING,     /**< Connect worker is running dev_connect() */
    VIDEO_CALL_MODE_CALLING,        /**< Link is up, the peer is ringing */
    VIDEO_CALL_MODE_RINGING,        /**< Incoming call waiting for an answer */
    VIDEO_CALL_MODE_IN_CALL,        /**< Both sides accepted */
} video_call_mode_t;

/** What the form should tell the user. */
typedef enum {
    VIDEO_CALL_STATUS_IDLE = 0,         /**< Idle hint (discover devices) */
    VIDEO_CALL_STATUS_SCANNING,         /**< No device discovered yet */
    VIDEO_CALL_STATUS_FOUND,            /**< One or more devices discovered */
    VIDEO_CALL_STATUS_CONNECTING,       /**< Reaching the peer */
    VIDEO_CALL_STATUS_CALLING,          /**< Peer is ringing */
    VIDEO_CALL_STATUS_INCOMING,         /**< Incoming call */
    VIDEO_CALL_STATUS_IN_CALL,          /**< Connected */
    VIDEO_CALL_STATUS_NO_ANSWER,        /**< Peer did not pick up */
    VIDEO_CALL_STATUS_PEER_BUSY,        /**< Peer is already linked elsewhere */
    VIDEO_CALL_STATUS_PEER_OFFLINE,     /**< Peer vanished from the discovery table */
    VIDEO_CALL_STATUS_CALL_FAILED,      /**< Link attempt failed */
    VIDEO_CALL_STATUS_REJECTED,         /**< Peer rejected the call */
    VIDEO_CALL_STATUS_PEER_HUNG_UP,     /**< Peer ended the call */
    VIDEO_CALL_STATUS_MISSED_CALL,      /**< Incoming call was not answered in time */
    VIDEO_CALL_STATUS_CANCELLED,        /**< Outgoing call was cancelled locally */
    VIDEO_CALL_STATUS_SERVICE_NOT_READY /**< Nebula service could not be started */
} video_call_status_t;

/** Event bits returned by video_call_core_tick(): what changed since last tick. */
#define VIDEO_CALL_EV_MODE      (1u << 0)  /**< ctx->mode changed */
#define VIDEO_CALL_EV_STATUS    (1u << 1)  /**< ctx->status changed */
#define VIDEO_CALL_EV_DEVICES   (1u << 2)  /**< ctx->devs / ctx->dev_count changed */
#define VIDEO_CALL_EV_ELAPSED   (1u << 3)  /**< ctx->elapsed_s changed */
#define VIDEO_CALL_EV_MUTED     (1u << 4)  /**< ctx->mic_muted changed */

/** Public snapshot of the call state (read by the form on the UI thread). */
typedef struct {
    nebula_dev_info_t devs[VIDEO_CALL_MAX_DEVICES]; /**< Discovery snapshot */
    int dev_count;                                  /**< Valid entries in devs */
    video_call_mode_t mode;                         /**< Current call state */
    video_call_status_t status;                     /**< Current user status */
    char peer_id[64];                               /**< Peer DevId of the current call */
    char peer_name[32];                             /**< Peer display name */
    int elapsed_s;                                  /**< Call duration in seconds (IN_CALL) */
    int mic_muted;                                  /**< 1 while the microphone is muted */
} video_call_ctx_t;

/** @brief Reset the call state. Must be called before any other core function. */
void video_call_core_init(void);

/** @brief End any call in progress and stop the service. Safe to call repeatedly. */
void video_call_core_deinit(void);

/**
 * @brief Make sure the nebula service is running.
 * @details Idempotent. On failure the status becomes SERVICE_NOT_READY.
 * @return 0 when the service is running, negative when it could not be started.
 */
int video_call_core_start_service(void);

/**
 * @brief Snapshot the discovered devices.
 * @details Frozen while a call is in progress: discovery entries expire during
 *          a call and the list must not change under the user.
 * @return 0 on success, negative when the service is not running.
 */
int video_call_core_refresh_devices(void);

/**
 * @brief Start an outgoing call to a discovered device.
 * @details Runs dev_connect() on a worker thread (it blocks for up to the
 *          connect timeout). The link result arrives through the tick.
 * @param dev_id  Peer device id.
 * @param dev_name Peer display name (may be NULL or empty).
 * @return 0 when the call was initiated, negative when it was not.
 */
int video_call_core_call(const char *dev_id, const char *dev_name);

/** @brief Cancel an outgoing call (CONNECTING or CALLING). No-op otherwise. */
void video_call_core_cancel(void);

/** @brief Answer the incoming call (RINGING). No-op otherwise. */
void video_call_core_answer(void);

/** @brief Reject the incoming call (RINGING). No-op otherwise. */
void video_call_core_reject(void);

/** @brief Hang up (IN_CALL). No-op otherwise. */
void video_call_core_hang_up(void);

/**
 * @brief Mute or unmute the microphone uplink.
 * @return 0 on success, negative when the service is not running.
 */
int video_call_core_set_mute(int mute);

/**
 * @brief Advance the state machine. Call from a periodic UI timer.
 * @param now_ms Monotonic now in ms (the form's tick source).
 * @return Event bits (VIDEO_CALL_EV_*), possibly OR'ed.
 */
unsigned video_call_core_tick(unsigned now_ms);

/** @return Read-only snapshot for the form. Valid until the next tick. */
const video_call_ctx_t *video_call_core_ctx(void);

/**
 * @brief English UI text for a status (pass it through the form's lan()).
 * @param status Status to name.
 * @return NUL-terminated string, never NULL.
 */
const char *video_call_status_text(video_call_status_t status);

#ifdef __cplusplus
}
#endif

#endif /* APPLICATION_VIDEO_CALL_CORE_H */
