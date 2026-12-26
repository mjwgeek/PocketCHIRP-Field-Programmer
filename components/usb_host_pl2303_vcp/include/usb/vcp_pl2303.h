#pragma once
#include "esp_err.h"
#include "usb/cdc_host_types.h"
#define PROLIFIC_VID       (0x067B)
#define PL2303_PID         (0x2303)
#define PL2303_TB_PID      (0x2304)
#define PL2303_GC_PID      (0x23A3)
#define PL2303_GB_PID      (0x23B3)
#define PL2303_GT_PID      (0x23C3)
#define PL2303_GL_PID      (0x23D3)
#define PL2303_GE_PID      (0x23E3)
#define PL2303_GS_PID      (0x23F3)
#define PL2303_PID_AUTO    (0)
#ifdef __cplusplus
extern "C" {
#endif
esp_err_t pl2303_vcp_open(uint16_t pid, uint8_t interface_idx,
                          const cdc_acm_host_device_config_t *dev_config,
                          cdc_acm_dev_hdl_t *cdc_hdl_ret);
#ifdef __cplusplus
}
#endif
