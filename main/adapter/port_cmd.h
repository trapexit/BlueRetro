/*
 * Copyright (c) 2026, Antonio SJ Musumeci
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _PORT_CMD_H_
#define _PORT_CMD_H_

#include <stdbool.h>
#include "bluetooth/host.h"

bool port_cmd_hdlr(struct bt_dev *device, uint8_t report_id, const uint8_t *data, uint32_t len);
void port_cmd_dev_reset(uint32_t id);

#endif /* _PORT_CMD_H_ */
