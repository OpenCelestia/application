// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * Shared device-to-device video call core. UI stays on the form thread;
 * blocking work runs on one session worker. Hang-up posts TALK_OUT(0)
 * before media teardown so the peer sees Ve=0.
 */
#define LOG_TAG "VIDEO_CALL_CORE"

#include "video_call_core.h"
#include "video_call_platform.h"

#include "app_main.h"
#include "log.h"
#include "multimedia.h"
#include "notification.h"
#include "system_thread.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define VIDEO_CALL_NET2UI_QUEUE     "net2ui"
#define VIDEO_CALL_PEER_UNKNOWN     "Device"    /* lan() key: the caller name is not signalled */
#define VIDEO_CALL_STACK_WORKER     (128 * 1024)
/* Let the TALK_OUT(0) message reach the framework (CALL_TO_SERVER_E to the
 * peer) before the link is closed. */
#define VIDEO_CALL_EXIT_SIGNAL_MS   150

/* What the session worker is asked to do next (latest request wins). */
#define VIDEO_CALL_SESSION_NONE     0
#define VIDEO_CALL_SESSION_OPEN     1
#define VIDEO_CALL_SESSION_CLOSE    2

/* nebula symbols used by the core. */
typedef struct {
    int (*open)(nebula_protocol_t **nebula);
    int (*close)(nebula_protocol_t *nebula);
    int (*set_device_name)(const char *name);
    int (*talk_audio_session_ensure_started)(void);
    void (*talk_audio_session_release)(void);
    void (*talk_video_decode_set_enabled)(int enable);
    void (*talk_audio_set_mic_mute)(int enable);
    int (*set_dev_talk_stream_role)(const char *role);
    int (*get_peer_video_pref)(int *w, int *h);
    int (*set_ring)(const char *file);
} video_call_nebula_api_t;

typedef struct {
    video_call_ctx_t pub;                       /**< Snapshot read by the form */
    video_call_nebula_api_t api;                /**< Bound nebula API */
    void *nebula_dl;                            /**< dlopen handle */
    void *preload_dl;                           /**< dlopen handle of VIDEO_CALL_PRELOAD_SO */
    nebula_protocol_t *nebula;                  /**< Open nebula service */
    video_call_mode_t mode_before_ring;         /**< Mode to return to after a ring */
    char connect_dev_id[64];                    /**< Target of the connect */
    volatile unsigned connect_req_gen;          /**< Generation dev_connect() was started with */
    unsigned connect_gen;                       /**< Bumped whenever a connect is abandoned */
    volatile int connect_in_progress;           /**< Worker is inside dev_connect() */
    volatile int connect_sent;                  /**< Link request sent, waiting for the peer */
    volatile unsigned connect_sent_gen;         /**< connect_gen the request belongs to */
    unsigned connect_sent_t0_ms;                /**< When the link request was sent */
    volatile int connect_done;                  /**< dev_connect result is available */
    volatile int connect_ret;                   /**< dev_connect result once connect_done */
    volatile int late_link;                     /**< Link came up after it was abandoned */
    volatile int session_req;                   /**< Pending VIDEO_CALL_SESSION_* */
    volatile int session_worker_running;        /**< Session worker is alive */
    volatile int session_connect;               /**< OPEN is followed by dev_connect() */
    volatile int session_answer;                /**< OPEN is followed by TALK_OUT(1) */
    volatile int session_stop;                  /**< CLOSE is followed by stopping the service */
    volatile int stopping;                      /**< Service is being torn down */
    unsigned status_t0_ms;                      /**< When the current status was set */
    unsigned connect_t0_ms;                     /**< When the call was started */
    unsigned wait_t0_ms;                        /**< When the link came up (ring budget) */
    unsigned ring_t0_ms;                        /**< When the incoming ring started */
    unsigned call_t0_ms;                        /**< When the call connected (duration base) */
    unsigned dirty;                             /**< Pending VIDEO_CALL_EV_* bits */
    int service_started;                        /**< nebula service is up */
    int inited;                                 /**< Core is bound to a form */
} video_call_state_t;

static video_call_state_t s_video_call_ctx;

/* -------------------------------------------------------------------------- */
/* State helpers                                                              */
/* -------------------------------------------------------------------------- */

static void video_call_set_mode(video_call_state_t *ctx, video_call_mode_t mode)
{
    if (ctx->pub.mode == mode)
        return;
    ctx->pub.mode = mode;
    ctx->dirty |= VIDEO_CALL_EV_MODE;
    log_info("video call: mode -> %d", (int)mode);
}

static void video_call_set_status(video_call_state_t *ctx, video_call_status_t status)
{
    if (ctx->pub.status == status)
        return;
    ctx->pub.status = status;
    ctx->status_t0_ms = 0;                      /* Dated on the next tick */
    ctx->dirty |= VIDEO_CALL_EV_STATUS;
}

/** Steady status of the device list: what to show when no notice is pending. */
static video_call_status_t video_call_list_status(const video_call_state_t *ctx)
{
    return (ctx->pub.dev_count > 0) ? VIDEO_CALL_STATUS_FOUND : VIDEO_CALL_STATUS_SCANNING;
}

/** Map a failed dev_connect() result onto a user status. */
static video_call_status_t video_call_connect_failure(int result)
{
    if (result == NEBULA_PROTOCOL_ERROR_NOT_FOUND)
        return VIDEO_CALL_STATUS_PEER_OFFLINE;
    if (result == NEBULA_PROTOCOL_ERROR_BUSY)
        return VIDEO_CALL_STATUS_PEER_BUSY;
    return VIDEO_CALL_STATUS_CALL_FAILED;
}

/** Start a detached worker with an explicit stack size. */
static int video_call_spawn_worker(void *(*worker)(void *), void *arg, size_t stack_size)
{
    pthread_attr_t attr;
    pthread_t thread;
    int ret;

    (void)pthread_attr_init(&attr);
    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_attr_setstacksize(&attr, stack_size);
    ret = pthread_create(&thread, &attr, worker, arg);
    (void)pthread_attr_destroy(&attr);
    return ret;
}

/* -------------------------------------------------------------------------- */
/* Notification (signalling)                                                  */
/* -------------------------------------------------------------------------- */

static notification_t *video_call_notification(void)
{
    return (notification_t *)app_main_get_notification();
}

/** TALK_OUT(1) = answer, TALK_OUT(0) = hang up / reject. With a device link
 * up the framework turns it into directed CALL_TO_SERVER_E / ReqMediaTalk. */
static void video_call_post_talk_out(int enable)
{
    notification_t *notification = video_call_notification();
    int value = enable ? 1 : 0;

    if (notification == NULL || notification->message == NULL)
        return;
    (void)notification->message->post(MESSAGE_MANAGER_TYPE_TALK_OUT,
                                      (char *)&value, (int)sizeof(value));
}

static void video_call_disconnect(video_call_state_t *ctx)
{
    if (ctx->nebula != NULL && ctx->nebula->network != NULL &&
        ctx->nebula->network->dev_disconnect != NULL)
        (void)ctx->nebula->network->dev_disconnect();
}

/* -------------------------------------------------------------------------- */
/* nebula service                                                             */
/* -------------------------------------------------------------------------- */

static void *video_call_dlopen(const char *path)
{
    void *dl = dlopen(path, RTLD_NOW | RTLD_GLOBAL);

    if (dl == NULL) {
        const char *err = dlerror();

        /* uClibc gives no text for an unresolved symbol. */
        log_error("video call: dlopen %s failed: %s", path,
                  (err != NULL) ? err : "unresolved symbol?");
    }
    return dl;
}

static int video_call_nebula_api_bind(video_call_state_t *ctx)
{
    video_call_nebula_api_t *api = &ctx->api;
    const struct {
        void **fn;
        const char *name;
    } syms[] = {
        { (void **)&api->open, "nebula_protocol_open" },
        { (void **)&api->close, "nebula_protocol_close" },
        { (void **)&api->set_device_name, "nebula_protocol_set_device_name" },
        { (void **)&api->talk_audio_session_ensure_started,
          "nebula_talk_audio_session_ensure_started" },
        { (void **)&api->talk_audio_session_release, "nebula_talk_audio_session_release" },
        { (void **)&api->talk_video_decode_set_enabled, "nebula_talk_video_decode_set_enabled" },
        { (void **)&api->talk_audio_set_mic_mute, "nebula_talk_audio_set_mic_mute" },
        { (void **)&api->set_dev_talk_stream_role, "nebula_protocol_set_dev_talk_stream_role" },
        { (void **)&api->get_peer_video_pref, "nebula_protocol_get_peer_video_pref" },
        { (void **)&api->set_ring, "nebula_talk_set_ring" },
    };
    size_t i;

    if (ctx->preload_dl == NULL)
        ctx->preload_dl = video_call_dlopen(VIDEO_CALL_PRELOAD_SO);
    if (ctx->nebula_dl == NULL)
        ctx->nebula_dl = video_call_dlopen(VIDEO_CALL_NEBULA_SO_PATH);
    if (ctx->nebula_dl == NULL)
        return -1;
    for (i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        *syms[i].fn = dlsym(ctx->nebula_dl, syms[i].name);
        if (*syms[i].fn == NULL) {
            log_error("video call: %s not found", syms[i].name);
            return -1;
        }
    }
    return 0;
}

static int video_call_start_service(video_call_state_t *ctx)
{
    nebula_protocol_t *nebula = NULL;

    if (ctx->service_started)
        return 0;
    if (ctx->stopping) {
        /* The previous form is still tearing the service down; try again later. */
        video_call_set_status(ctx, VIDEO_CALL_STATUS_SERVICE_NOT_READY);
        return -1;
    }
    if (video_call_nebula_api_bind(ctx) != 0) {
        video_call_set_status(ctx, VIDEO_CALL_STATUS_SERVICE_NOT_READY);
        return -1;
    }
    if (ctx->api.open(&nebula) != NEBULA_PROTOCOL_OK || nebula == NULL) {
        log_error("video call: nebula open failed");
        video_call_set_status(ctx, VIDEO_CALL_STATUS_SERVICE_NOT_READY);
        return -1;
    }
    /* Network only: the HTTP server is not needed for a call and costs memory.
     * The service starts on init(); start() only reports success. */
    if (nebula->network == NULL || nebula->network->init == NULL ||
        nebula->network->init() != NEBULA_PROTOCOL_OK) {
        log_error("video call: nebula network init failed");
        if (nebula->network != NULL && nebula->network->deinit != NULL)
            (void)nebula->network->deinit();
        (void)ctx->api.close(nebula);
        video_call_set_status(ctx, VIDEO_CALL_STATUS_SERVICE_NOT_READY);
        return -1;
    }
    if (nebula->network->start != NULL)
        (void)nebula->network->start();
    (void)ctx->api.set_device_name(VIDEO_CALL_DEVICE_NAME);
    (void)ctx->api.set_dev_talk_stream_role(VIDEO_CALL_UPLINK_ROLE);
    (void)ctx->api.set_ring(VIDEO_CALL_RING_FILE);
    ctx->nebula = nebula;
    ctx->service_started = 1;
    log_info("video call: nebula started (device name %s, uplink role %s)",
             VIDEO_CALL_DEVICE_NAME, VIDEO_CALL_UPLINK_ROLE);
    return 0;
}

static void video_call_stop_service(video_call_state_t *ctx)
{
    nebula_protocol_t *nebula = ctx->nebula;

    if (nebula == NULL)
        return;
    ctx->nebula = NULL;
    ctx->service_started = 0;
    (void)ctx->api.set_ring(NULL);
    if (nebula->network != NULL) {
        if (nebula->network->stop != NULL)
            (void)nebula->network->stop();
        if (nebula->network->deinit != NULL)
            (void)nebula->network->deinit();
    }
    (void)ctx->api.close(nebula);
    log_info("video call: nebula stopped");
}

/* -------------------------------------------------------------------------- */
/* Talk media session                                                         */
/* -------------------------------------------------------------------------- */

/** Worker thread: open the talk session (blocks on audio hardware init). */
static void video_call_session_open(video_call_state_t *ctx)
{
    /* Luna has no video decoder: the framework drops the peer's video. */
    ctx->api.talk_video_decode_set_enabled(0);
    if (ctx->api.talk_audio_session_ensure_started() != 0)
        log_warn("video call: talk audio session start failed");
}

/** Worker thread: release the talk session and the audio hardware. */
static void video_call_session_close(video_call_state_t *ctx)
{
    if (ctx->nebula == NULL)
        return;
    /* Always: deinit has already cleared mic_muted, the framework flag is still set. */
    ctx->api.talk_audio_set_mic_mute(0);
    if (ctx->pub.mic_muted) {
        ctx->pub.mic_muted = 0;
        ctx->dirty |= VIDEO_CALL_EV_MUTED;
    }
    ctx->api.talk_audio_session_release();
}

/** Framework callback (network pool thread): only publish the result. */
static void video_call_connect_cb(const char *dev_id, int result, void *user)
{
    video_call_state_t *ctx = (video_call_state_t *)user;

    (void)dev_id;
    ctx->connect_ret = result;
    ctx->connect_done = 1;
}

/**
 * Session worker: the only place that blocks. Drains the pending request until
 * none is left, so an OPEN that is superseded by a CLOSE is undone right away.
 */
static void *video_call_session_worker(void *arg)
{
    video_call_state_t *ctx = (video_call_state_t *)arg;

    (void)thread_set_current_name("vcall_media");
    for (;;) {
        /* Take the pending request atomically: one posted right after is kept. */
        int request = __sync_lock_test_and_set(&ctx->session_req, VIDEO_CALL_SESSION_NONE);

        if (request == VIDEO_CALL_SESSION_NONE)
            break;
        if (request == VIDEO_CALL_SESSION_OPEN) {
            video_call_session_open(ctx);
            if (ctx->session_connect) {
                nebula_network_ops_t *network =
                    (ctx->nebula != NULL) ? ctx->nebula->network : NULL;
                int ret = -1;

                ctx->session_connect = 0;
                /* Blocks for up to the connect timeout. */
                ctx->connect_in_progress = 1;
                if (network != NULL && network->dev_connect != NULL)
                    ret = network->dev_connect(ctx->connect_dev_id,
                                               VIDEO_CALL_CONNECT_TIMEOUT_MS,
                                               video_call_connect_cb, ctx);
                ctx->connect_in_progress = 0;
                if (ret != NEBULA_PROTOCOL_OK) {
                    /* Immediate failure: the framework never invokes the callback. */
                    ctx->connect_ret = ret;
                    ctx->connect_done = 1;
                }
                if (ret == NEBULA_PROTOCOL_OK) {
                    /* The answer (CMD_DevLinkAsw) arrives on the framework callback. */
                    ctx->connect_sent_gen = ctx->connect_req_gen;
                    ctx->connect_sent = 1;
                    /* dev_connect() cannot be interrupted. A link that came up
                     * after the call was abandoned is torn down (and the peer
                     * told) by the next tick. */
                    if (ctx->connect_req_gen != ctx->connect_gen)
                        ctx->late_link = 1;
                }
            }
            if (ctx->session_answer) {
                ctx->session_answer = 0;
                /* The framework brings the uplink up and asks the peer to
                 * start its side with CMD_ReqMediaTalk. */
                video_call_post_talk_out(1);
            }
        } else {
            video_call_session_close(ctx);
            usleep(VIDEO_CALL_EXIT_SIGNAL_MS * 1000);
            /* A newer OPEN owns the link by now: do not cut it. */
            if (ctx->session_req != VIDEO_CALL_SESSION_OPEN)
                video_call_disconnect(ctx);
            if (ctx->session_stop) {
                ctx->session_stop = 0;
                video_call_stop_service(ctx);
                ctx->stopping = 0;
            }
        }
    }
    ctx->session_worker_running = 0;
    return NULL;
}

/** UI thread: make sure a worker exists to honour the pending request. */
static void video_call_session_pump(video_call_state_t *ctx)
{
    if (ctx->session_req == VIDEO_CALL_SESSION_NONE || ctx->session_worker_running)
        return;
    ctx->session_worker_running = 1;
    if (video_call_spawn_worker(video_call_session_worker, ctx, VIDEO_CALL_STACK_WORKER) != 0) {
        ctx->session_worker_running = 0;
        /* No thread for the audio hardware: refuse until one is available. */
        video_call_set_status(ctx, VIDEO_CALL_STATUS_SERVICE_NOT_READY);
        log_error("video call: session worker spawn failed");
    }
}

/* -------------------------------------------------------------------------- */
/* Uplink size during a call (peer-negotiated)                                */
/* -------------------------------------------------------------------------- */

/*
 * During a call the uplink is scaled down to the size the peer asked for, then restored.
 * It runs on a short-lived worker because a resize blocks while the channel is re-created.
 */
#define VIDEO_CALL_LINK_RETRIES       5
#define VIDEO_CALL_LINK_RETRY_MS      300

static struct {
    pthread_mutex_t lock;
    unsigned req_gen;                   /* Bumped on every request */
    int want;                           /* 1 = negotiated size, 0 = configured size */
    int worker;                         /* A worker is running */
} s_link = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* AV100 VENC needs a width divisible by 32. */
#define VIDEO_CALL_LINK_W_ALIGN 32

/** Fit (src_w, src_h) inside (max_w, max_h), keeping the aspect. Returns 0 for no change. */
static int video_call_link_fit(int src_w, int src_h, int max_w, int max_h,
                               int *out_w, int *out_h)
{
    int scale_x;
    int scale_y;
    int scale;

    if (src_w <= 0 || src_h <= 0 || max_w <= 0 || max_h <= 0)
        return 0;
    if (src_w <= max_w && src_h <= max_h)
        return 0;
    scale_x = max_w * 1000 / src_w;
    scale_y = max_h * 1000 / src_h;
    scale = (scale_x < scale_y) ? scale_x : scale_y;
    *out_w = (src_w * scale / 1000) / VIDEO_CALL_LINK_W_ALIGN * VIDEO_CALL_LINK_W_ALIGN;
    if (*out_w < VIDEO_CALL_LINK_W_ALIGN)
        return 0;
    *out_h = (int)(((long long)src_h * *out_w / src_w) & ~1LL);
    if (*out_h < 2)
        return 0;
    return 1;
}

/** Blocking, worker only: apply (1) the negotiated size or (0) the configured one. */
static void video_call_link_apply(video_call_state_t *ctx, int call_size)
{
    multimedia_t *mm = (multimedia_t *)app_main_get_multimedia();
    media_video_enc_param_t param;
    int stream = -1;
    int pref_w = 0;
    int pref_h = 0;
    int want_w;
    int want_h;
    int attempt;

    if (mm == NULL || mm->camera == NULL || mm->camera->stream_set_enc_param == NULL)
        return;
    if (mm->camera->stream_index_by_role == NULL ||
        mm->camera->stream_index_by_role(VIDEO_CALL_UPLINK_ROLE, &stream) != 0 ||
        stream < 0) {
        log_warn("video call: uplink role '%s' not found", VIDEO_CALL_UPLINK_ROLE);
        return;
    }

    if (!call_size) {
        /* 0x0 = configured size. Refused while the uplink client is still attached. */
        for (attempt = 0; attempt < VIDEO_CALL_LINK_RETRIES; attempt++) {
            memset(&param, 0, sizeof(param));
            if (mm->camera->stream_set_enc_param(stream, &param) == 0) {
                log_info("video call: uplink restored (stream=%d)", stream);
                return;
            }
            usleep(VIDEO_CALL_LINK_RETRY_MS * 1000);
        }
        log_warn("video call: uplink restore kept failing (stream=%d)", stream);
        return;
    }

    if (ctx->api.get_peer_video_pref(&pref_w, &pref_h) != 0 || pref_w <= 0 || pref_h <= 0)
        return; /* the peer sent no preference: keep the configured size */
    if (mm->camera->stream_get_enc_param == NULL ||
        mm->camera->stream_get_enc_param(stream, &param) != 0) {
        log_warn("video call: uplink params unavailable (stream=%d)", stream);
        return;
    }
    if (!video_call_link_fit(param.width, param.height, pref_w, pref_h, &want_w, &want_h))
        return; /* already inside the peer's budget */
    log_info("video call: uplink %dx%d -> %dx%d (peer pref %dx%d, stream=%d)",
             param.width, param.height, want_w, want_h, pref_w, pref_h, stream);
    param.width = want_w;
    param.height = want_h;
    if (mm->camera->stream_set_enc_param(stream, &param) != 0)
        log_warn("video call: uplink keeps its configured size (stream=%d)", stream);
}

/** Worker: applies the latest request until none is newer. */
static void *video_call_link_worker(void *arg)
{
    video_call_state_t *ctx = (video_call_state_t *)arg;
    unsigned gen;
    int want;

    (void)thread_set_current_name("vcall_link");
    pthread_mutex_lock(&s_link.lock);
    do {
        gen = s_link.req_gen;
        want = s_link.want;
        pthread_mutex_unlock(&s_link.lock);
        video_call_link_apply(ctx, want);
        pthread_mutex_lock(&s_link.lock);
    } while (s_link.req_gen != gen);
    s_link.worker = 0;
    pthread_mutex_unlock(&s_link.lock);
    return NULL;
}

/** UI thread: request the negotiated (1) or configured (0) uplink size. Never blocks. */
static void video_call_link_request(video_call_state_t *ctx, int call_size)
{
    pthread_mutex_lock(&s_link.lock);
    if (s_link.want != call_size) {
        s_link.want = call_size;
        s_link.req_gen++;
        if (!s_link.worker) {
            s_link.worker = 1;
            if (video_call_spawn_worker(video_call_link_worker, ctx,
                                        VIDEO_CALL_STACK_WORKER) != 0) {
                s_link.worker = 0;
                log_warn("video call: link worker not started");
            }
        }
    }
    pthread_mutex_unlock(&s_link.lock);
}

/* -------------------------------------------------------------------------- */
/* Call flow                                                                  */
/* -------------------------------------------------------------------------- */

/** Close the session, then the link, on the worker. Also undoes an OPEN still in flight. */
static void video_call_request_close(video_call_state_t *ctx)
{
    ctx->session_connect = 0;
    ctx->session_answer = 0;
    ctx->session_req = VIDEO_CALL_SESSION_CLOSE;
    video_call_session_pump(ctx);
}

/** Tell the peer, then close. TALK_OUT is handled asynchronously and needs the link, so
 *  the link must not be closed here. */
static void video_call_signal_and_close(video_call_state_t *ctx)
{
    video_call_post_talk_out(0);
    video_call_request_close(ctx);
}

/** Back to IDLE. */
static void video_call_end_call(video_call_state_t *ctx)
{
    video_call_signal_and_close(ctx);
    video_call_link_request(ctx, 0);
    ctx->connect_gen++;                        /* Abandons a pending connect */
    ctx->connect_done = 0;
    ctx->pub.peer_id[0] = '\0';
    ctx->pub.peer_name[0] = '\0';
    ctx->pub.elapsed_s = 0;
    video_call_set_mode(ctx, VIDEO_CALL_MODE_IDLE);
}

/** One "net2ui" event from the framework: 1 = ring / accepted, 0 = ended. */
static void video_call_on_net2ui(video_call_state_t *ctx, int ve, unsigned now)
{
    log_info("video call: net2ui Ve=%d (mode=%d)", ve, (int)ctx->pub.mode);

    if (ve) {
        if (ctx->pub.mode == VIDEO_CALL_MODE_CALLING) {
            /* Peer accepted: its CMD_ReqMediaTalk already started our stream. */
            ctx->call_t0_ms = now;
            ctx->pub.elapsed_s = 0;
            video_call_set_mode(ctx, VIDEO_CALL_MODE_IN_CALL);
            video_call_set_status(ctx, VIDEO_CALL_STATUS_IN_CALL);
            video_call_link_request(ctx, 1);
        } else if (ctx->pub.mode == VIDEO_CALL_MODE_IDLE) {
            ctx->mode_before_ring = VIDEO_CALL_MODE_IDLE;
            ctx->pub.peer_id[0] = '\0';
            snprintf(ctx->pub.peer_name, sizeof(ctx->pub.peer_name), "%s",
                     VIDEO_CALL_PEER_UNKNOWN);
            ctx->ring_t0_ms = now;
            video_call_set_mode(ctx, VIDEO_CALL_MODE_RINGING);
            video_call_set_status(ctx, VIDEO_CALL_STATUS_INCOMING);
        }
        /* RINGING / IN_CALL / CONNECTING: duplicate or foreign event, ignore. */
        return;
    }

    switch (ctx->pub.mode) {
    case VIDEO_CALL_MODE_RINGING:
        /* Caller gave up before we answered: back to the list, no notice. */
        ctx->pub.peer_name[0] = '\0';
        video_call_set_mode(ctx, ctx->mode_before_ring);
        video_call_set_status(ctx, video_call_list_status(ctx));
        break;
    case VIDEO_CALL_MODE_CALLING:
        video_call_set_status(ctx, VIDEO_CALL_STATUS_REJECTED);
        video_call_end_call(ctx);
        break;
    case VIDEO_CALL_MODE_IN_CALL:
        video_call_set_status(ctx, VIDEO_CALL_STATUS_PEER_HUNG_UP);
        video_call_end_call(ctx);
        break;
    default:
        break;
    }
}

static void video_call_drain_net2ui(video_call_state_t *ctx, unsigned now)
{
    notification_t *notification = video_call_notification();
    long long msg_time = 0;
    int handle;
    int size;
    int ve;

    if (notification == NULL || notification->queue == NULL)
        return;
    handle = notification->queue->create(VIDEO_CALL_NET2UI_QUEUE);
    if (handle <= 0)
        return;
    for (;;) {
        size = (int)sizeof(ve);
        if (notification->queue->read(handle, (char *)&ve, &size, &msg_time) != 0)
            break;
        if (size == (int)sizeof(ve))
            video_call_on_net2ui(ctx, ve, now);
    }
}

/* -------------------------------------------------------------------------- */
/* Public API                                                                 */
/* -------------------------------------------------------------------------- */

void video_call_core_init(void)
{
    video_call_state_t *ctx = &s_video_call_ctx;

    ctx->pub.mode = VIDEO_CALL_MODE_IDLE;
    ctx->pub.status = VIDEO_CALL_STATUS_IDLE;
    ctx->pub.dev_count = 0;
    ctx->pub.elapsed_s = 0;
    ctx->pub.mic_muted = 0;
    ctx->pub.peer_id[0] = '\0';
    ctx->pub.peer_name[0] = '\0';
    ctx->mode_before_ring = VIDEO_CALL_MODE_IDLE;
    ctx->connect_done = 0;
    ctx->connect_t0_ms = 0;
    ctx->wait_t0_ms = 0;
    ctx->call_t0_ms = 0;
    ctx->status_t0_ms = 0;
    ctx->dirty = 0;
    ctx->inited = 1;
}

void video_call_core_deinit(void)
{
    video_call_state_t *ctx = &s_video_call_ctx;

    if (!ctx->inited)
        return;

    video_call_link_request(ctx, 0);
    /* Signalling first, as in any hang-up: the peer gets CALL_TO_SERVER_E. */
    if (ctx->pub.mode != VIDEO_CALL_MODE_IDLE)
        video_call_post_talk_out(0);

    /* Public state resets at once so a re-entering form starts clean. */
    memset(&ctx->pub, 0, sizeof(ctx->pub));
    ctx->dirty = 0;
    ctx->connect_gen++;
    ctx->connect_done = 0;
    ctx->late_link = 0;
    ctx->inited = 0;

    /* The worker closes the session, then stops the service. */
    if (ctx->service_started) {
        ctx->session_stop = 1;
        ctx->stopping = 1;
    }
    video_call_request_close(ctx);
}

int video_call_core_start_service(void)
{
    video_call_state_t *ctx = &s_video_call_ctx;

    if (!ctx->inited)
        return -1;
    return video_call_start_service(ctx);
}

int video_call_core_refresh_devices(void)
{
    video_call_state_t *ctx = &s_video_call_ctx;
    nebula_dev_info_t list[VIDEO_CALL_MAX_DEVICES];
    int count = 0;

    if (!ctx->inited)
        return -1;
    if (video_call_start_service(ctx) != 0)
        return -1;
    /* Discovery entries expire during a call: keep the list the user sees. */
    if (ctx->pub.mode != VIDEO_CALL_MODE_IDLE)
        return 0;
    if (ctx->nebula->network == NULL || ctx->nebula->network->discovery_get_list == NULL)
        return -1;

    memset(list, 0, sizeof(list));
    if (ctx->nebula->network->discovery_get_list(list, VIDEO_CALL_MAX_DEVICES, &count)
        != NEBULA_PROTOCOL_OK)
        count = 0;
    if (count < 0)
        count = 0;
    if (count > VIDEO_CALL_MAX_DEVICES)
        count = VIDEO_CALL_MAX_DEVICES;

    if (count != ctx->pub.dev_count ||
        memcmp(list, ctx->pub.devs, (size_t)count * sizeof(list[0])) != 0) {
        memcpy(ctx->pub.devs, list, sizeof(list));
        ctx->pub.dev_count = count;
        ctx->dirty |= VIDEO_CALL_EV_DEVICES;
    }
    /* Only the steady list statuses follow the list; an ended-call notice
     * keeps the screen until it times out. */
    if (ctx->pub.status == VIDEO_CALL_STATUS_IDLE ||
        ctx->pub.status == VIDEO_CALL_STATUS_SCANNING ||
        ctx->pub.status == VIDEO_CALL_STATUS_FOUND ||
        ctx->pub.status == VIDEO_CALL_STATUS_SERVICE_NOT_READY)
        video_call_set_status(ctx, video_call_list_status(ctx));
    return 0;
}

int video_call_core_call(const char *dev_id, const char *dev_name)
{
    video_call_state_t *ctx = &s_video_call_ctx;

    if (!ctx->inited || dev_id == NULL || dev_id[0] == '\0')
        return -1;
    if (ctx->pub.mode != VIDEO_CALL_MODE_IDLE || ctx->connect_in_progress) {
        log_warn("video call: call ignored (mode=%d connecting=%d)", (int)ctx->pub.mode,
                 ctx->connect_in_progress);
        return -1;
    }
    if (video_call_start_service(ctx) != 0)
        return -1;
    if (ctx->nebula->network == NULL || ctx->nebula->network->dev_connect == NULL) {
        video_call_set_status(ctx, VIDEO_CALL_STATUS_SERVICE_NOT_READY);
        return -1;
    }

    snprintf(ctx->pub.peer_id, sizeof(ctx->pub.peer_id), "%s", dev_id);
    snprintf(ctx->pub.peer_name, sizeof(ctx->pub.peer_name), "%s",
             (dev_name != NULL) ? dev_name : "");
    snprintf(ctx->connect_dev_id, sizeof(ctx->connect_dev_id), "%s", dev_id);
    ctx->connect_done = 0;
    ctx->connect_ret = -1;
    ctx->connect_sent = 0;
    ctx->connect_sent_t0_ms = 0;
    ctx->connect_t0_ms = 0;
    ctx->wait_t0_ms = 0;
    video_call_set_mode(ctx, VIDEO_CALL_MODE_CONNECTING);
    video_call_set_status(ctx, VIDEO_CALL_STATUS_CONNECTING);
    ctx->connect_req_gen = ctx->connect_gen;
    ctx->session_answer = 0;
    ctx->session_connect = 1;
    ctx->session_req = VIDEO_CALL_SESSION_OPEN;
    video_call_session_pump(ctx);
    log_info("video call: calling '%s' (%s)", dev_id, ctx->pub.peer_name);
    return 0;
}

void video_call_core_cancel(void)
{
    video_call_state_t *ctx = &s_video_call_ctx;

    if (!ctx->inited)
        return;
    if (ctx->pub.mode != VIDEO_CALL_MODE_CONNECTING && ctx->pub.mode != VIDEO_CALL_MODE_CALLING)
        return;
    video_call_set_status(ctx, VIDEO_CALL_STATUS_CANCELLED);
    video_call_end_call(ctx);
}

void video_call_core_answer(void)
{
    video_call_state_t *ctx = &s_video_call_ctx;

    if (!ctx->inited || ctx->pub.mode != VIDEO_CALL_MODE_RINGING)
        return;
    if (video_call_start_service(ctx) != 0) {
        video_call_end_call(ctx);
        return;
    }
    ctx->call_t0_ms = 0;
    ctx->pub.elapsed_s = 0;
    video_call_set_mode(ctx, VIDEO_CALL_MODE_IN_CALL);
    video_call_set_status(ctx, VIDEO_CALL_STATUS_IN_CALL);
    video_call_link_request(ctx, 1);
    /* The worker opens the talk session, then answers (TALK_OUT(1)). */
    ctx->session_connect = 0;
    ctx->session_answer = 1;
    ctx->session_req = VIDEO_CALL_SESSION_OPEN;
    video_call_session_pump(ctx);
}

void video_call_core_reject(void)
{
    video_call_state_t *ctx = &s_video_call_ctx;

    if (!ctx->inited || ctx->pub.mode != VIDEO_CALL_MODE_RINGING)
        return;
    video_call_signal_and_close(ctx);
    ctx->pub.peer_id[0] = '\0';
    ctx->pub.peer_name[0] = '\0';
    video_call_set_mode(ctx, ctx->mode_before_ring);
    video_call_set_status(ctx, video_call_list_status(ctx));
}

void video_call_core_hang_up(void)
{
    video_call_state_t *ctx = &s_video_call_ctx;

    if (!ctx->inited || ctx->pub.mode != VIDEO_CALL_MODE_IN_CALL)
        return;
    video_call_end_call(ctx);
}

int video_call_core_set_mute(int mute)
{
    video_call_state_t *ctx = &s_video_call_ctx;

    if (!ctx->inited || ctx->pub.mode != VIDEO_CALL_MODE_IN_CALL)
        return -1;
    mute = mute ? 1 : 0;
    if (mute == ctx->pub.mic_muted)
        return 0;
    ctx->api.talk_audio_set_mic_mute(mute);
    ctx->pub.mic_muted = mute;
    ctx->dirty |= VIDEO_CALL_EV_MUTED;
    return 0;
}

unsigned video_call_core_tick(unsigned now)
{
    video_call_state_t *ctx = &s_video_call_ctx;
    unsigned ev;

    if (!ctx->inited)
        return 0;
    ev = ctx->dirty;
    ctx->dirty = 0;

    /* A request that raced with a worker exit is picked up here. */
    video_call_session_pump(ctx);

    /* A link that came up after its call was abandoned. */
    if (ctx->late_link) {
        ctx->late_link = 0;
        if (ctx->pub.mode == VIDEO_CALL_MODE_IDLE)
            video_call_signal_and_close(ctx);
    }

    video_call_drain_net2ui(ctx, now);

    /* Timestamps taken outside a tick are dated on the first tick of the phase. */
    if (ctx->status_t0_ms == 0)
        ctx->status_t0_ms = now;
    if (ctx->connect_t0_ms == 0)
        ctx->connect_t0_ms = now;
    if (ctx->wait_t0_ms == 0)
        ctx->wait_t0_ms = now;
    if (ctx->call_t0_ms == 0)
        ctx->call_t0_ms = now;

    switch (ctx->pub.mode) {
    case VIDEO_CALL_MODE_CONNECTING:
        if (ctx->connect_done) {
            if (ctx->connect_ret == NEBULA_PROTOCOL_OK) {
                /* Link up, the framework already rang the peer. */
                ctx->wait_t0_ms = now;
                video_call_set_mode(ctx, VIDEO_CALL_MODE_CALLING);
                video_call_set_status(ctx, VIDEO_CALL_STATUS_CALLING);
            } else {
                video_call_set_status(ctx, video_call_connect_failure(ctx->connect_ret));
                video_call_end_call(ctx);
            }
        } else if (ctx->connect_sent && ctx->connect_sent_gen == ctx->connect_gen) {
            /* Link request sent: the peer has LINK_TIMEOUT to answer it. */
            if (ctx->connect_sent_t0_ms == 0)
                ctx->connect_sent_t0_ms = now;
            else if (now - ctx->connect_sent_t0_ms >= VIDEO_CALL_LINK_TIMEOUT_MS) {
                video_call_set_status(ctx, VIDEO_CALL_STATUS_CALL_FAILED);
                video_call_end_call(ctx);
            }
        } else if (now - ctx->connect_t0_ms >= VIDEO_CALL_CONNECT_WATCHDOG_MS) {
            /* Audio session or peer never came up: the framework has no
             * timeout of its own. */
            video_call_set_status(ctx, VIDEO_CALL_STATUS_CALL_FAILED);
            video_call_end_call(ctx);
        }
        break;
    case VIDEO_CALL_MODE_CALLING:
        if (now - ctx->wait_t0_ms >= VIDEO_CALL_RING_TIMEOUT_MS) {
            video_call_set_status(ctx, VIDEO_CALL_STATUS_NO_ANSWER);
            video_call_end_call(ctx);
        }
        break;
    case VIDEO_CALL_MODE_RINGING:
        if (now - ctx->ring_t0_ms >= VIDEO_CALL_RING_TIMEOUT_MS) {
            video_call_set_status(ctx, VIDEO_CALL_STATUS_MISSED_CALL);
            video_call_core_reject();
        }
        break;
    case VIDEO_CALL_MODE_IN_CALL: {
        unsigned secs = (now - ctx->call_t0_ms) / 1000u;

        if ((int)secs != ctx->pub.elapsed_s) {
            ctx->pub.elapsed_s = (int)secs;
            ev |= VIDEO_CALL_EV_ELAPSED;
        }
        break;
    }
    default:
        break;
    }

    /* An ended-call notice gives way to the device list after a moment. */
    if (ctx->pub.mode == VIDEO_CALL_MODE_IDLE && ctx->status_t0_ms != 0 &&
        now - ctx->status_t0_ms >= VIDEO_CALL_NOTICE_MS)
        video_call_set_status(ctx, video_call_list_status(ctx));

    ev |= ctx->dirty;
    ctx->dirty = 0;
    return ev;
}

const video_call_ctx_t *video_call_core_ctx(void)
{
    return &s_video_call_ctx.pub;
}

const char *video_call_status_text(video_call_status_t status)
{
    switch (status) {
    case VIDEO_CALL_STATUS_SCANNING:
        return "Scanning ...";
    case VIDEO_CALL_STATUS_FOUND:
        return "Devices found";
    case VIDEO_CALL_STATUS_CONNECTING:
        return "Connecting ...";
    case VIDEO_CALL_STATUS_CALLING:
        return "Calling";
    case VIDEO_CALL_STATUS_INCOMING:
        return "Incoming call";
    case VIDEO_CALL_STATUS_IN_CALL:
        return "Connected";
    case VIDEO_CALL_STATUS_NO_ANSWER:
        return "No answer";
    case VIDEO_CALL_STATUS_PEER_BUSY:
        return "Peer busy";
    case VIDEO_CALL_STATUS_PEER_OFFLINE:
        return "Peer offline";
    case VIDEO_CALL_STATUS_CALL_FAILED:
        return "Call failed";
    case VIDEO_CALL_STATUS_REJECTED:
        return "Rejected";
    case VIDEO_CALL_STATUS_PEER_HUNG_UP:
        return "Peer hung up";
    case VIDEO_CALL_STATUS_MISSED_CALL:
        return "Missed call";
    case VIDEO_CALL_STATUS_CANCELLED:
        return "Cancelled";
    case VIDEO_CALL_STATUS_SERVICE_NOT_READY:
        return "Service not ready";
    case VIDEO_CALL_STATUS_IDLE:
    default:
        return "Discover devices to start a call";
    }
}
