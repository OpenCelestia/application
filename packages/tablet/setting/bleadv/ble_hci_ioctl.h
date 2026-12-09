// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/packages/tablet.
 *
 * Interface between the HCI plumbing and the ATBM ioctl channel used by the
 * settings bleadv host. Ported from packages/tablet/emu/atbm_ble/transport/
 * ioctl/ble_hci_ioctl.h — the wire format is fixed by the kernel driver
 * (ATBM6162 combo), so both hosts speak the identical channel.
 */

#ifndef APPLICATION_BLE_HCI_IOCTL_H
#define APPLICATION_BLE_HCI_IOCTL_H

/* The ATBM fork of NimBLE declares the host-side transport contract itself
 * (struct ble_hci_hif_pkt, tx_pkt_get, hs_rx, free_hif_pkt) in ble_hci_ram.h —
 * the emu copy of this channel redefines it, which breaks a TU that includes
 * both. Include that header here instead of duplicating it. */
#include "ble_hci_ram.h"

#include "os/os.h"

#ifdef __cplusplus
extern "C" {
#endif

/* HCI packet type octets (Bluetooth spec Vol 4, Part A): these are the first
 * byte of every packet on the wire towards the controller. */
#define BLE_HCI_HIF_NONE        0x00
#define BLE_HCI_HIF_CMD         0x01
#define BLE_HCI_HIF_ACL         0x02
#define BLE_HCI_HIF_SCO         0x03
#define BLE_HCI_HIF_EVT         0x04
#define BLE_HCI_HIF_ISO         0x05

/* The driver expects ACL payloads to be aggregated into one transfer of at
 * most this size. */
#define HCI_ACL_SHARE_SIZE      1538

/* ioctl channel constants, fixed by the kernel driver (ATBM6162 combo):
 *   - magic 121
 *   - commands 0..5
 *   - one status record is 3 scalars followed by a 512-byte event buffer
 *   - the status record describes a single HCI packet, prefixed by a 4-byte
 *     wsm header inside that event buffer */
#define ATBM_IOCTL_MAGIC            121
#define ATBM_BLE_COEXIST_START      _IOW(ATBM_IOCTL_MAGIC, 0, unsigned int)
#define ATBM_BLE_COEXIST_STOP       _IOW(ATBM_IOCTL_MAGIC, 1, unsigned int)
#define ATBM_BLE_SET_ADV_DATA       _IOW(ATBM_IOCTL_MAGIC, 2, unsigned int)
#define ATBM_BLE_ADV_RESP_MODE_START _IOW(ATBM_IOCTL_MAGIC, 3, unsigned int)
#define ATBM_BLE_SET_RESP_DATA      _IOW(ATBM_IOCTL_MAGIC, 4, unsigned int)
#define ATBM_BLE_HIF_TXDATA         _IOW(ATBM_IOCTL_MAGIC, 5, unsigned int)

#define STATUS_EVENT_MAX_LEN        512
#define STATUS_RECORD_LEN           (3 + STATUS_EVENT_MAX_LEN)   /* 515 */

/* Message classes carried in wsm_hdr.id when the driver hands us a packet. */
#define BLE_HIF_MSG_ACK             1
#define BLE_HIF_MSG_EVT             2

struct ioctl_status_async {
    uint8_t type;           /* driver event class */
    uint8_t driver_mode;    /* per-class payload, unused for HCI data */
    uint8_t list_empty;     /* no more records buffered for this signal */
    uint8_t event_buffer[STATUS_EVENT_MAX_LEN];
};

struct wsm_hdr {
    uint16_t len;
    uint16_t id;
};

/* ---- ioctl channel ---- */
void hif_ioctl_init(void);
int hif_ioctl_loop(void);
int atbm_ble_exit(void);

#ifdef __cplusplus
}
#endif

#endif /* APPLICATION_BLE_HCI_IOCTL_H */
