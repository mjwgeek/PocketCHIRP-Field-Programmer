/*
 * SPDX-FileCopyrightText: 2022-2025 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 * Modified for PocketCHIRP Field Programmer: CH343 support and local compatibility changes.
 */

#pragma once
#include <array>
#include "usb/cdc_acm_host.h"
#include "usb/vcp_ch34x.h"
#include "sdkconfig.h"
#ifndef CONFIG_COMPILER_CXX_EXCEPTIONS
#error This component requires C++ exceptions
#endif
namespace esp_usb {
class CH34x : public CdcAcmDevice {
public:
    CH34x(uint16_t pid, const cdc_acm_host_device_config_t *dev_config, uint8_t interface_idx = 0)
    {
        const esp_err_t err = ch34x_vcp_open(pid, interface_idx, dev_config, &this->cdc_hdl);
        if (err != ESP_OK) throw (err);
    }
    static constexpr uint16_t vid = NANJING_QINHENG_MICROE_VID;
    static constexpr std::array<uint16_t, 4> pids = {CH340_PID, CH340_PID_1, CH341_PID, CH343_PID};
private:
    using CdcAcmDevice::open;
    using CdcAcmDevice::open_vendor_specific;
    using CdcAcmDevice::send_break;
    using CdcAcmDevice::line_coding_get;
};
} // namespace esp_usb
