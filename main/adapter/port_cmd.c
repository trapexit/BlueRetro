/*
 * Copyright (c) 2026, Antonio SJ Musumeci
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * In-band port commands: a BLE HID device can change the wired ports' device types and its own
 * mapping table while connected, without the config service and without a reboot.
 *
 * The device sends a command as an input report that the HID parser does not use (a vendor
 * collection), 20 bytes so that it fits a notification at ATT MTU 23:
 *   [0] 0xB3 [1] 0xD0 [2] sequence number [3] command [4..19] arguments
 * and BlueRetro answers on the output report with the same report ID, 20 bytes:
 *   [0] 0xB3 [1] 0xD1 [2] sequence number [3] command [4] status [5] map size of this device
 *   [6..13] device type of ports 0..7, the map entry for PORT_CMD_MAP_GET, or the first 8 bytes of a
 *   port's wired output for PORT_CMD_OUTPUT_GET
 *
 * A repeated sequence number is answered again without being applied again; each new link starts afresh
 * (port_cmd_dev_reset), so the device numbers its commands from 1 on every link.
 */

#include <string.h>
#include "zephyr/types.h"
#include "adapter/adapter.h"
#include "adapter/config.h"
#include "bluetooth/host.h"
#include "bluetooth/att_hid.h"
#include "bluetooth/mon.h"
#include "port_cmd.h"

#define PORT_CMD_MAGIC0 0xB3
#define PORT_CMD_MAGIC1 0xD0
#define PORT_CMD_ACK_MAGIC1 0xD1
#define PORT_CMD_LEN 20
#define PORT_CMD_ARGS 4
#define PORT_CMD_PORTS 8
#define PORT_CMD_MAP_SET_MAX 2
#define PORT_CMD_MAP_SET_SIZE 6
#define PORT_CMD_KEEP 0xFF
#define PORT_CMD_BY_SRC 0xFF

/* A map index of PORT_CMD_BY_SRC means the first entry whose source is the given src. */
enum {
    PORT_CMD_MODES = 0x01,  /* args[0..7]: device type of ports 0..7, PORT_CMD_KEEP leaves one */
    PORT_CMD_MAP_SET,       /* args[0]: count (1..2), then count x {index, src, dst, dst_id, perc_max, perc_deadzone} */
    PORT_CMD_SAVE,          /* store the current config in flash */
    PORT_CMD_QUERY,         /* answer only */
    PORT_CMD_MAP_GET,       /* args[0]: index, args[1]: src; the answer carries that map entry */
    PORT_CMD_OUTPUT_GET,    /* args[0]: port; the answer carries that port's wired output buffer */
};

enum {
    PORT_CMD_OK = 0,
    PORT_CMD_ERR_CMD,
    PORT_CMD_ERR_ARG,
    PORT_CMD_ERR_SYSTEM,
};

static uint8_t last_seq[BT_MAX_DEV];
static uint8_t last_status[BT_MAX_DEV];
static bool last_valid[BT_MAX_DEV];

static bool port_cmd_mode_supported(uint8_t mode) {
    switch (wired_adapter.system_id) {
        case REAL_3DO:
            return mode == DEV_PAD || mode == DEV_PAD_ALT || mode == DEV_MOUSE || mode == DEV_GUN
                || mode == DEV_PAD_SILLY;
        default:
            return false;
    }
}

static uint8_t port_cmd_modes(const uint8_t *args) {
    if (wired_adapter.system_id != REAL_3DO) {
        return PORT_CMD_ERR_SYSTEM;
    }
    for (uint32_t i = 0; i < PORT_CMD_PORTS; i++) {
        if (args[i] != PORT_CMD_KEEP && !port_cmd_mode_supported(args[i])) {
            return PORT_CMD_ERR_ARG;
        }
    }
    for (uint32_t i = 0; i < PORT_CMD_PORTS; i++) {
        if (args[i] != PORT_CMD_KEEP && config.out_cfg[i].dev_mode != args[i]) {
            /* The wired core reads the mode for every frame; the buffer must match it again. */
            config.out_cfg[i].dev_mode = args[i];
            adapter_init_buffer(i);
        }
    }
    return PORT_CMD_OK;
}

static int32_t port_cmd_map_index(const struct in_cfg *in_cfg, uint8_t index, uint8_t src) {
    if (index != PORT_CMD_BY_SRC) {
        return (index < in_cfg->map_size) ? index : -1;
    }
    for (uint32_t i = 0; i < in_cfg->map_size; i++) {
        if (in_cfg->map_cfg[i].src_btn == src) {
            return i;
        }
    }
    return -1;
}

static uint8_t port_cmd_map_set(struct in_cfg *in_cfg, const uint8_t *args) {
    uint32_t cnt = args[0];
    int32_t index[PORT_CMD_MAP_SET_MAX];

    if (cnt < 1 || cnt > PORT_CMD_MAP_SET_MAX) {
        return PORT_CMD_ERR_ARG;
    }
    for (uint32_t i = 0; i < cnt; i++) {
        const uint8_t *entry = &args[1 + i * PORT_CMD_MAP_SET_SIZE];

        index[i] = port_cmd_map_index(in_cfg, entry[0], entry[1]);
        if (index[i] < 0 || entry[1] >= KBM_MAX || entry[2] >= BR_COMBO_MAX || entry[3] >= WIRED_MAX_DEV) {
            return PORT_CMD_ERR_ARG;
        }
    }
    for (uint32_t i = 0; i < cnt; i++) {
        const uint8_t *entry = &args[1 + i * PORT_CMD_MAP_SET_SIZE];
        struct map_cfg *map = &in_cfg->map_cfg[index[i]];

        map->src_btn = entry[1];
        map->dst_btn = entry[2];
        map->dst_id = entry[3];
        map->perc_max = entry[4];
        map->perc_threshold = 50;
        map->perc_deadzone = entry[5];
        map->turbo = 0;
        map->algo = LINEAR;
    }
    return PORT_CMD_OK;
}

static void port_cmd_ack(struct bt_dev *device, uint8_t report_id, const uint8_t *data, uint8_t status,
                         const uint8_t *payload) {
    struct in_cfg *in_cfg = &config.in_cfg[device->ids.out_idx];
    uint8_t ack[PORT_CMD_LEN] = {PORT_CMD_MAGIC0, PORT_CMD_ACK_MAGIC1, data[2], data[3], status,
        in_cfg->map_size};

    if (payload) {
        memcpy(&ack[6], payload, PORT_CMD_PORTS);
    }
    else {
        for (uint32_t i = 0; i < PORT_CMD_PORTS; i++) {
            ack[6 + i] = config.out_cfg[i].dev_mode;
        }
    }
    bt_att_write_hid_report(device, report_id, ack, sizeof(ack));
}

void port_cmd_dev_reset(uint32_t id) {
    if (id < BT_MAX_DEV) {
        last_valid[id] = false;
    }
}

bool port_cmd_hdlr(struct bt_dev *device, uint8_t report_id, const uint8_t *data, uint32_t len) {
    struct in_cfg *in_cfg;
    const uint8_t *entry = NULL;   /* 8 answer bytes in place of the port types */
    const uint8_t *args = &data[PORT_CMD_ARGS];
    uint32_t id = device->ids.id;
    int32_t index;
    uint8_t status;

    if (len < PORT_CMD_LEN || data[0] != PORT_CMD_MAGIC0 || data[1] != PORT_CMD_MAGIC1
            || !atomic_test_bit(&device->flags, BT_DEV_IS_BLE) || device->ids.out_idx < 0
            || device->ids.out_idx >= WIRED_MAX_DEV || id >= BT_MAX_DEV) {
        return false;
    }
    in_cfg = &config.in_cfg[device->ids.out_idx];

    if (last_valid[id] && last_seq[id] == data[2]) {
        port_cmd_ack(device, report_id, data, last_status[id], NULL);
        return true;
    }

    switch (data[3]) {
        case PORT_CMD_MODES:
            status = port_cmd_modes(args);
            break;
        case PORT_CMD_MAP_SET:
            status = port_cmd_map_set(in_cfg, args);
            break;
        case PORT_CMD_SAVE:
            config_update(config_get_src());
            status = PORT_CMD_OK;
            break;
        case PORT_CMD_QUERY:
            status = PORT_CMD_OK;
            break;
        case PORT_CMD_MAP_GET:
            index = port_cmd_map_index(in_cfg, args[0], args[1]);
            if (index < 0) {
                status = PORT_CMD_ERR_ARG;
            }
            else {
                entry = (const uint8_t *)&in_cfg->map_cfg[index];
                status = PORT_CMD_OK;
            }
            break;
        case PORT_CMD_OUTPUT_GET:
            if (args[0] < PORT_CMD_PORTS) {
                entry = wired_adapter.data[args[0]].output;
                status = PORT_CMD_OK;
            }
            else {
                status = PORT_CMD_ERR_ARG;
            }
            break;
        default:
            status = PORT_CMD_ERR_CMD;
            break;
    }

    last_seq[id] = data[2];
    last_status[id] = status;
    last_valid[id] = true;
    BT_MON_LOG("port_cmd dev %ld seq %d cmd %02X status %d", id, data[2], data[3], status);
    port_cmd_ack(device, report_id, data, status, entry);
    return true;
}
