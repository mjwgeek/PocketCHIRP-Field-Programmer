/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 * Modified for PocketCHIRP Field Programmer: CH343 support and local compatibility changes.
 */

#pragma once
#include "esp_err.h"
#include "usb/cdc_host_types.h"

#define NANJING_QINHENG_MICROE_VID (0x1A86)
#define CH340_PID                   (0x7522)
#define CH340_PID_1                 (0x7523)
#define CH341_PID                   (0x5523)
// CH343 / CH343P family used by many newer WCH programming cables.
#define CH343_PID                   (0x55D3)
#define CH34X_PID_AUTO              (0)

#ifdef __cplusplus
extern "C" {
#endif
esp_err_t ch34x_vcp_open(uint16_t pid, uint8_t interface_idx,
                         const cdc_acm_host_device_config_t *dev_config,
                         cdc_acm_dev_hdl_t *cdc_hdl_ret);
#ifdef __cplusplus
}
#endif
