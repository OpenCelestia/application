// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/packages/tablet.
 *
 * HCI transport for the settings bleadv host. Ported from
 * packages/tablet/emu/atbm_ble/transport/ioctl/ble_hci_hif.c (project code):
 * the ATBM6162 combo exposes its controller over one channel whose wire
 * format is fixed by the kernel driver, so the body is kept byte-identical
 * to the emu copy — update both together if the ABI ever changes.
 *
 * Two halves:
 *   1. HCI plumbing: buffer pools, TX queue, dispatch into the NimBLE host
 *      callbacks (follows the NimBLE "ram" transport; the ble_hci_ram_init()
 *      API stays compatible for porting/nimble/src/nimble_port.c).
 *   2. The ioctl channel, the only route to the ATBM combo firmware on this
 *      product: /dev/atbm_ioctl, woken by SIGIO, read(2) drains the driver's
 *      status records, TX via the ATBM_BLE_HIF_TXDATA ioctl.
 *
 * Wire format fixed by the kernel driver, must match exactly:
 *   - one status record is 515 bytes (3 scalars + 512-byte buffer starting
 *     with struct wsm_hdr; id 1 = ack, id 2 = event);
 *   - one TX frame is a 2-byte little-endian length + [type octet][payload].
 */

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <asm/ioctl.h>

#include "syscfg/syscfg.h"
#include "sysinit/sysinit.h"
#include "os/os.h"
#include "mem/mem.h"
#include "nimble/ble.h"
#include "nimble/ble_hci_trans.h"
#include "nimble/hci_common.h"

#include "ble_hci_ioctl.h"

/* The driver copy_to_user()s exactly this many bytes; a mismatch means silent
 * driver corruption, so catch it at compile time. */
typedef char status_record_size_check[
    (sizeof(struct ioctl_status_async) == STATUS_RECORD_LEN) ? 1 : -1];

#define ACL_BLOCK_SIZE \
    OS_ALIGN(MYNEWT_VAL(BLE_ACL_BUF_SIZE) + BLE_MBUF_MEMBLOCK_OVERHEAD \
             + BLE_HCI_DATA_HDR_SZ, OS_ALIGNMENT)

#define HIF_EVT_BUF_COUNT \
    (MYNEWT_VAL(BLE_HCI_EVT_HI_BUF_COUNT) + MYNEWT_VAL(BLE_HCI_EVT_LO_BUF_COUNT))

/* Big enough for the length prefix (2) plus one ACL frame of
 * HCI_ACL_SHARE_SIZE, which is the largest single transfer the driver takes. */
#define HIF_TX_BUF_LEN      2048

/* Argument block for the coexist ioctls; the driver may read a few bytes. */
#define HIF_IOCTL_ARG_LEN   1024

/* ------------------------------------------------------------------------ *
 *  HCI plumbing
 * ------------------------------------------------------------------------ */

static struct os_mempool hif_cmd_pool;
static os_membuf_t hif_cmd_bufs[OS_MEMPOOL_SIZE(1, BLE_HCI_TRANS_CMD_SZ)];

static struct os_mempool hif_evt_hi_pool;
static os_membuf_t hif_evt_hi_bufs[
    OS_MEMPOOL_SIZE(MYNEWT_VAL(BLE_HCI_EVT_HI_BUF_COUNT),
                    MYNEWT_VAL(BLE_HCI_EVT_BUF_SIZE))];

static struct os_mempool hif_evt_lo_pool;
static os_membuf_t hif_evt_lo_bufs[
    OS_MEMPOOL_SIZE(MYNEWT_VAL(BLE_HCI_EVT_LO_BUF_COUNT),
                    MYNEWT_VAL(BLE_HCI_EVT_BUF_SIZE))];

static os_membuf_t hif_acl_bufs[
    OS_MEMPOOL_SIZE(MYNEWT_VAL(BLE_ACL_BUF_COUNT), ACL_BLOCK_SIZE)];

static struct os_mempool_ext hif_acl_pool;
static struct os_mbuf_pool hif_acl_mbuf_pool;

static struct os_mempool hif_pkt_pool;
static os_membuf_t hif_pkt_bufs[
    OS_MEMPOOL_SIZE(HIF_EVT_BUF_COUNT + 1 + MYNEWT_VAL(BLE_ACL_BUF_COUNT),
                    sizeof(struct ble_hci_hif_pkt))];

static struct {
    STAILQ_HEAD(, ble_hci_hif_pkt) tx_queue;
} hif_state;

static ble_hci_trans_rx_cmd_fn *rx_cmd_hs_cb;
static void *rx_cmd_hs_arg;
static ble_hci_trans_rx_acl_fn *rx_acl_hs_cb;
static void *rx_acl_hs_arg;
static ble_hci_trans_rx_cmd_fn *rx_cmd_ll_cb;
static void *rx_cmd_ll_arg;
static ble_hci_trans_rx_acl_fn *rx_acl_ll_cb;
static void *rx_acl_ll_arg;

void ble_hci_trans_cfg_hs(ble_hci_trans_rx_cmd_fn *cmd_cb, void *cmd_arg,
                          ble_hci_trans_rx_acl_fn *acl_cb, void *acl_arg)
{
    rx_cmd_hs_cb = cmd_cb;
    rx_cmd_hs_arg = cmd_arg;
    rx_acl_hs_cb = acl_cb;
    rx_acl_hs_arg = acl_arg;
}

void ble_hci_trans_cfg_ll(ble_hci_trans_rx_cmd_fn *cmd_cb, void *cmd_arg,
                          ble_hci_trans_rx_acl_fn *acl_cb, void *acl_arg)
{
    rx_cmd_ll_cb = cmd_cb;
    rx_cmd_ll_arg = cmd_arg;
    rx_acl_ll_cb = acl_cb;
    rx_acl_ll_arg = acl_arg;
}

int ble_hci_trans_hs_cmd_tx(uint8_t *cmd)
{
    struct ble_hci_hif_pkt *pkt;
    os_sr_t sr;

    pkt = os_memblock_get(&hif_pkt_pool);
    if (pkt == NULL) {
        ble_hci_trans_buf_free(cmd);
        return BLE_ERR_MEM_CAPACITY;
    }

    pkt->type = BLE_HCI_HIF_CMD;
    pkt->data = cmd;

    OS_ENTER_CRITICAL(sr);
    STAILQ_INSERT_TAIL(&hif_state.tx_queue, pkt, next);
    OS_EXIT_CRITICAL(sr);

    ble_hci_hif_kick_tx();

    return BLE_ERR_SUCCESS;
}

int ble_hci_trans_hs_acl_tx(struct os_mbuf *om)
{
    struct ble_hci_hif_pkt *pkt;
    os_sr_t sr;

    /* A zero length packet carries nothing; free it right away. */
    if (OS_MBUF_PKTLEN(om) == 0) {
        os_mbuf_free_chain(om);
        return 0;
    }

    pkt = os_memblock_get(&hif_pkt_pool);
    if (pkt == NULL) {
        os_mbuf_free_chain(om);
        return BLE_ERR_MEM_CAPACITY;
    }

    pkt->type = BLE_HCI_HIF_ACL;
    pkt->data = om;

    OS_ENTER_CRITICAL(sr);
    STAILQ_INSERT_TAIL(&hif_state.tx_queue, pkt, next);
    OS_EXIT_CRITICAL(sr);

    ble_hci_hif_kick_tx();

    return BLE_ERR_SUCCESS;
}

/* The controller half lives in the wifi driver, so these are no-ops. */
int ble_hci_trans_ll_evt_tx(uint8_t *hci_ev)
{
    (void)hci_ev;
    return 0;
}

int ble_hci_trans_ll_acl_tx(struct os_mbuf *om)
{
    (void)om;
    return BLE_ERR_SUCCESS;
}

uint8_t *ble_hci_trans_buf_alloc(int type)
{
    uint8_t *buf;

    switch (type) {
    case BLE_HCI_TRANS_BUF_CMD:
        buf = os_memblock_get(&hif_cmd_pool);
        break;

    case BLE_HCI_TRANS_BUF_EVT_HI:
        buf = os_memblock_get(&hif_evt_hi_pool);
        if (buf == NULL) {
            /* Fall back to a low priority event buffer. */
            buf = ble_hci_trans_buf_alloc(BLE_HCI_TRANS_BUF_EVT_LO);
        }
        break;

    case BLE_HCI_TRANS_BUF_EVT_LO:
        buf = os_memblock_get(&hif_evt_lo_pool);
        break;

    default:
        buf = NULL;
    }

    return buf;
}

struct os_mbuf *ble_hci_trans_acl_buf_alloc(void)
{
    /* Reserve room for the per-packet header so os_mbuf payload starts at
     * the ACL header. */
    return os_mbuf_get_pkthdr(&hif_acl_mbuf_pool, sizeof(struct ble_mbuf_hdr));
}

void ble_hci_trans_buf_free(uint8_t *buf)
{
    /* The controller answers a command with a command-complete event inside
     * the caller's command buffer, so a buffer may belong to any pool; find
     * out which one it came from before returning it. */
    if (os_memblock_from(&hif_evt_hi_pool, buf)) {
        os_memblock_put(&hif_evt_hi_pool, buf);
    } else if (os_memblock_from(&hif_evt_lo_pool, buf)) {
        os_memblock_put(&hif_evt_lo_pool, buf);
    } else {
        assert(os_memblock_from(&hif_cmd_pool, buf));
        os_memblock_put(&hif_cmd_pool, buf);
    }
}

int ble_hci_trans_reset(void)
{
    return 0;
}

void ble_hci_ram_init(void)
{
    int rc;

    rc = os_mempool_ext_init(&hif_acl_pool,
                             MYNEWT_VAL(BLE_ACL_BUF_COUNT),
                             ACL_BLOCK_SIZE, hif_acl_bufs,
                             "ble_hci_acl_pool");
    if (rc != 0) {
        iot_printf("acl pool init failed: %d\n", rc);
        return;
    }

    rc = os_mbuf_pool_init(&hif_acl_mbuf_pool, &hif_acl_pool.mpe_mp,
                           ACL_BLOCK_SIZE, MYNEWT_VAL(BLE_ACL_BUF_COUNT));
    if (rc != 0) {
        iot_printf("acl mbuf pool init failed: %d\n", rc);
        return;
    }

    /* Only one command may be outstanding at a time. */
    rc = os_mempool_init(&hif_cmd_pool, 1, BLE_HCI_TRANS_CMD_SZ,
                         hif_cmd_bufs, "ble_hci_cmd_pool");
    if (rc != 0) {
        iot_printf("cmd pool init failed: %d\n", rc);
        return;
    }

    rc = os_mempool_init(&hif_evt_hi_pool,
                         MYNEWT_VAL(BLE_HCI_EVT_HI_BUF_COUNT),
                         MYNEWT_VAL(BLE_HCI_EVT_BUF_SIZE),
                         hif_evt_hi_bufs, "ble_hci_evt_hi_pool");
    if (rc != 0) {
        iot_printf("evt hi pool init failed: %d\n", rc);
        return;
    }

    rc = os_mempool_init(&hif_evt_lo_pool,
                         MYNEWT_VAL(BLE_HCI_EVT_LO_BUF_COUNT),
                         MYNEWT_VAL(BLE_HCI_EVT_BUF_SIZE),
                         hif_evt_lo_bufs, "ble_hci_evt_lo_pool");
    if (rc != 0) {
        iot_printf("evt lo pool init failed: %d\n", rc);
        return;
    }

    /* Queue nodes: one per event buffer, one for the command buffer and one
     * per ACL buffer the controller could hand back to us. */
    rc = os_mempool_init(&hif_pkt_pool,
                         HIF_EVT_BUF_COUNT + 1 + MYNEWT_VAL(BLE_ACL_BUF_COUNT),
                         sizeof(struct ble_hci_hif_pkt),
                         hif_pkt_bufs, "ble_hci_hif_pkt_pool");
    if (rc != 0) {
        iot_printf("hif pkt pool init failed: %d\n", rc);
        return;
    }

    memset(&hif_state, 0, sizeof(hif_state));
    STAILQ_INIT(&hif_state.tx_queue);
}

struct ble_hci_hif_pkt *ble_hci_trans_tx_pkt_get(void)
{
    struct ble_hci_hif_pkt *pkt;
    os_sr_t sr;

    OS_ENTER_CRITICAL(sr);
    pkt = STAILQ_FIRST(&hif_state.tx_queue);
    if (pkt != NULL) {
        STAILQ_REMOVE(&hif_state.tx_queue, pkt, ble_hci_hif_pkt, next);
    }
    OS_EXIT_CRITICAL(sr);

    return pkt;
}

void ble_hci_trans_free_hif_pkt(struct ble_hci_hif_pkt *pkt)
{
    if (pkt == NULL) {
        return;
    }

    switch (pkt->type) {
    case BLE_HCI_HIF_CMD:
        ble_hci_trans_buf_free(pkt->data);
        break;
    case BLE_HCI_HIF_ACL:
        os_mbuf_free_chain((struct os_mbuf *)pkt->data);
        break;
    default:
        break;
    }

    os_memblock_put(&hif_pkt_pool, pkt);
}

/*
 * Hand one received HCI packet to the host.
 *
 * @param ack   1 for a command-complete style event (high priority buffer).
 * @param data  packet body: type octet followed by the HCI payload.
 * @param data_len  bytes available behind "data".
 */
int ble_hci_trans_hs_rx(uint8_t ack, uint8_t *data, uint16_t data_len)
{
    uint8_t *evtbuf;
    struct os_mbuf *om;
    uint16_t len;

    if (data == NULL || data_len < 1) {
        return -1;
    }

    switch (data[0]) {
    case BLE_HCI_HIF_EVT:
        if (data_len < BLE_HCI_EVENT_HDR_LEN) {
            iot_printf("evt too short (%u)\n", data_len);
            return -1;
        }
        len = data[2] + BLE_HCI_EVENT_HDR_LEN;
        if (len > MYNEWT_VAL(BLE_HCI_EVT_BUF_SIZE) || len > data_len) {
            iot_printf("evt too long (%u > %u)\n", len, data_len);
            return -1;
        }

        evtbuf = ble_hci_trans_buf_alloc(ack ? BLE_HCI_TRANS_BUF_EVT_HI
                                            : BLE_HCI_TRANS_BUF_EVT_LO);
        if (evtbuf == NULL) {
            iot_printf("no evt buffer\n");
            return -1;
        }
        memcpy(evtbuf, &data[1], len);
        if (rx_cmd_hs_cb != NULL) {
            rx_cmd_hs_cb(evtbuf, rx_cmd_hs_arg);
        } else {
            ble_hci_trans_buf_free(evtbuf);
        }
        return 0;

    case BLE_HCI_HIF_ACL:
        if (data_len < BLE_HCI_DATA_HDR_SZ) {
            iot_printf("acl too short (%u)\n", data_len);
            return -1;
        }
        len = get_le16(&data[3]) + BLE_HCI_DATA_HDR_SZ;
        if (len > MYNEWT_VAL(BLE_ACL_BUF_SIZE) + BLE_HCI_DATA_HDR_SZ ||
            len > data_len) {
            iot_printf("acl too long (%u > %u)\n", len, data_len);
            return -1;
        }

        om = ble_hci_trans_acl_buf_alloc();
        if (om == NULL) {
            iot_printf("no acl buffer\n");
            return -1;
        }
        memcpy(om->om_data, &data[1], len);
        om->om_len = len;
        OS_MBUF_PKTLEN(om) = len;
        if (rx_acl_hs_cb != NULL) {
            rx_acl_hs_cb(om, rx_acl_hs_arg);
        } else {
            os_mbuf_free_chain(om);
        }
        return 0;

    default:
        return -1;
    }
}

/* ------------------------------------------------------------------------ *
 *  ioctl channel
 * ------------------------------------------------------------------------ */

static int channel_fd = -1;
static sem_t rx_signal;
static pthread_t rx_thread;
static int rx_thread_started;
static pthread_mutex_t tx_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t tx_buf[HIF_TX_BUF_LEN];
static uint8_t ioctl_arg[HIF_IOCTL_ARG_LEN];

bool g_is_quit;
bool atbm_ble_is_quit;

/* Copy one queued packet into the TX frame layout; returns payload length
 * (excluding the 2-byte length prefix). */
static uint32_t hif_serialize(struct ble_hci_hif_pkt *pkt, uint8_t *out)
{
    uint32_t n = 0;
    uint32_t acl_total = 0;
    struct os_mbuf *om;
    uint8_t *cmd;
    uint32_t cmd_len;

    out[n++] = pkt->type;

    if (pkt->type == BLE_HCI_HIF_CMD) {
        cmd = pkt->data;
        cmd_len = (uint32_t)cmd[2] + BLE_HCI_CMD_HDR_LEN;
        if (n + cmd_len > HIF_TX_BUF_LEN - 2) {
            iot_printf("cmd does not fit (%u)\n", cmd_len);
            return n;
        }
        memcpy(&out[n], cmd, cmd_len);
        n += cmd_len;
    } else if (pkt->type == BLE_HCI_HIF_ACL) {
        om = os_mbuf_trim_front((struct os_mbuf *)pkt->data);
        while (om != NULL) {
            acl_total += om->om_len;
            if (acl_total > HCI_ACL_SHARE_SIZE) {
                /* Too big for one transfer; nothing sensible to do but drop
                 * the remainder - the controller would reject it anyway. */
                iot_printf("acl exceeds share size, dropped tail\n");
                break;
            }
            memcpy(&out[n], om->om_data, om->om_len);
            n += om->om_len;
            om = SLIST_NEXT(om, om_next);
        }
    }

    return n;
}

/*
 * Drain the transmit queue into the driver.
 *
 * Called from the host thread that just queued a packet, exactly like the
 * controller side would be kicked. Serialised so that two host threads cannot
 * interleave frames on the channel.
 */
void ble_hci_hif_kick_tx(void)
{
    struct ble_hci_hif_pkt *pkt;
    uint16_t frame_len;
    uint32_t payload_len;
    int fd;

    pthread_mutex_lock(&tx_lock);

    fd = channel_fd;
    if (fd < 0) {
        pthread_mutex_unlock(&tx_lock);
        return;
    }

    while ((pkt = ble_hci_trans_tx_pkt_get()) != NULL) {
        memset(tx_buf, 0, sizeof(tx_buf));

        payload_len = hif_serialize(pkt, &tx_buf[2]);
        frame_len = (uint16_t)(payload_len + 2);
        memcpy(tx_buf, &frame_len, sizeof(frame_len));

        if (ioctl(fd, ATBM_BLE_HIF_TXDATA, (unsigned long)tx_buf) < 0) {
            iot_printf("hif tx failed: %s\n", strerror(errno));
        }

        ble_hci_trans_free_hif_pkt(pkt);
    }

    pthread_mutex_unlock(&tx_lock);
}

static void hif_sigio_handler(int sig)
{
    (void)sig;
    sem_post(&rx_signal);
}

static void *hif_rx_thread(void *arg)
{
    struct ioctl_status_async rec;
    struct wsm_hdr *wsm;
    uint8_t *data;
    uint16_t avail;
    ssize_t len;

    (void)arg;

    while (!g_is_quit) {
        sem_wait(&rx_signal);

        if (channel_fd < 0) {
            continue;
        }

        /* One SIGIO may cover several buffered records: read until the
         * driver says the list is empty. */
        do {
            memset(&rec, 0, sizeof(rec));
            len = read(channel_fd, &rec, sizeof(rec));
            if (len < (ssize_t)sizeof(rec)) {
                iot_printf("status read short (%d)\n", (int)len);
                break;
            }

            wsm = (struct wsm_hdr *)rec.event_buffer;
            data = (uint8_t *)(wsm + 1);
            avail = STATUS_EVENT_MAX_LEN - sizeof(struct wsm_hdr);

            if (wsm->id == BLE_HIF_MSG_ACK) {
                ble_hci_trans_hs_rx(1, data, avail);
            } else if (wsm->id == BLE_HIF_MSG_EVT) {
                ble_hci_trans_hs_rx(0, data, avail);
            } else {
                iot_printf("unknown rx class %u\n", wsm->id);
            }
        } while (!rec.list_empty && !g_is_quit);
    }

    return NULL;
}

static int hif_open_device(void)
{
    unsigned long flags;
    int fd;

    fd = open("/dev/atbm_ioctl", O_RDWR);
    if (fd < 0) {
        iot_printf("open /dev/atbm_ioctl failed: %s\n", strerror(errno));
        return -1;
    }

    /* SIGIO goes to this process; FASYNC turns on the driver's async notify. */
    fcntl(fd, F_SETOWN, getpid());
    flags = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, flags | FASYNC);

    flags = fcntl(fd, F_GETFD);
    fcntl(fd, F_SETFD, flags | FD_CLOEXEC);

    channel_fd = fd;
    return 0;
}

static int hif_coexist(int cmd)
{
    if (channel_fd < 0) {
        return -1;
    }
    return ioctl(channel_fd, cmd, (unsigned long)ioctl_arg);
}

void hif_ioctl_init(void)
{
    g_is_quit = 0;
    atbm_ble_is_quit = 0;

    sem_init(&rx_signal, 0, 0);

    /* The rx thread waits on the semaphore first, so it may start before the
     * device is open. */
    if (pthread_create(&rx_thread, NULL, hif_rx_thread, NULL) == 0) {
        rx_thread_started = 1;
    } else {
        iot_printf("cannot start hif rx thread\n");
    }

    signal(SIGIO, hif_sigio_handler);

    if (hif_open_device() == 0) {
        hif_coexist(ATBM_BLE_COEXIST_START);
        iot_printf("ble coexist started\n");
    }
}

/*
 * Blocks the calling thread for the lifetime of the host. There is no
 * out-of-band command channel any more: shutdown is requested by setting
 * g_is_quit (or atbm_ble_is_quit) from wherever the quit decision is made.
 */
int hif_ioctl_loop(void)
{
    while (!g_is_quit && !atbm_ble_is_quit) {
        sleep(1);
    }

    return atbm_ble_exit();
}

int atbm_ble_exit(void)
{
    int fd;

    g_is_quit = 1;

    if (rx_thread_started) {
        sem_post(&rx_signal);
        pthread_join(rx_thread, NULL);
        rx_thread_started = 0;
    }

    fd = channel_fd;
    if (fd >= 0) {
        hif_coexist(ATBM_BLE_COEXIST_STOP);
        channel_fd = -1;
        close(fd);
    }

    sem_destroy(&rx_signal);

    iot_printf("ble host transport stopped\n");

    return 0;
}
