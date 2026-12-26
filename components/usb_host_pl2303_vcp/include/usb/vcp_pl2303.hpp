#pragma once
#include <array>
#include "usb/cdc_acm_host.h"
#include "usb/vcp_pl2303.h"
#include "sdkconfig.h"
#ifndef CONFIG_COMPILER_CXX_EXCEPTIONS
#error This component requires C++ exceptions
#endif
namespace esp_usb {
class PL2303 : public CdcAcmDevice {
public:
    PL2303(uint16_t pid, const cdc_acm_host_device_config_t *dev_config, uint8_t interface_idx = 0)
    {
        const esp_err_t err = pl2303_vcp_open(pid, interface_idx, dev_config, &this->cdc_hdl);
        if (err != ESP_OK) throw (err);
    }
    static constexpr uint16_t vid = PROLIFIC_VID;
    static constexpr std::array<uint16_t, 8> pids = {PL2303_PID, PL2303_TB_PID, PL2303_GC_PID, PL2303_GB_PID, PL2303_GT_PID, PL2303_GL_PID, PL2303_GE_PID, PL2303_GS_PID};
private:
    using CdcAcmDevice::open;
    using CdcAcmDevice::open_vendor_specific;
};
} // namespace esp_usb
