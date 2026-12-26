#include "esp_check.h"
#include "usb/usb_types_ch9.h"
#include "usb/cdc_acm_host.h"
#include "usb/vcp_pl2303.h"

#define PL2303_VENDOR_OUT (USB_BM_REQUEST_TYPE_TYPE_VENDOR | USB_BM_REQUEST_TYPE_RECIP_DEVICE | USB_BM_REQUEST_TYPE_DIR_OUT)
#define PL2303_VENDOR_IN  (USB_BM_REQUEST_TYPE_TYPE_VENDOR | USB_BM_REQUEST_TYPE_RECIP_DEVICE | USB_BM_REQUEST_TYPE_DIR_IN)
#define PL2303_VENDOR_REQ 0x01
static const char *TAG = "PL2303";

static esp_err_t vendor_read(cdc_acm_dev_hdl_t h, uint16_t value, uint16_t index)
{
    uint8_t byte = 0;
    return cdc_acm_host_send_custom_request(h, PL2303_VENDOR_IN, PL2303_VENDOR_REQ,
                                            value, index, sizeof(byte), &byte);
}
static esp_err_t vendor_write(cdc_acm_dev_hdl_t h, uint16_t value, uint16_t index)
{
    return cdc_acm_host_send_custom_request(h, PL2303_VENDOR_OUT, PL2303_VENDOR_REQ,
                                            value, index, 0, NULL);
}

static esp_err_t pl2303_legacy_init(cdc_acm_dev_hdl_t h)
{
    // Classic PL2303 HX/HXD initialization sequence used by host drivers before
    // the standard CDC SET_LINE_CODING / SET_CONTROL_LINE_STATE requests.
    ESP_RETURN_ON_ERROR(vendor_read(h, 0x8484, 0x0000), TAG, "init read 8484 failed");
    ESP_RETURN_ON_ERROR(vendor_write(h, 0x0404, 0x0000), TAG, "init write 0404/0 failed");
    ESP_RETURN_ON_ERROR(vendor_read(h, 0x8484, 0x0000), TAG, "init read 8484 #2 failed");
    ESP_RETURN_ON_ERROR(vendor_read(h, 0x8383, 0x0000), TAG, "init read 8383 failed");
    ESP_RETURN_ON_ERROR(vendor_read(h, 0x8484, 0x0000), TAG, "init read 8484 #3 failed");
    ESP_RETURN_ON_ERROR(vendor_write(h, 0x0404, 0x0001), TAG, "init write 0404/1 failed");
    ESP_RETURN_ON_ERROR(vendor_read(h, 0x8484, 0x0000), TAG, "init read 8484 #4 failed");
    ESP_RETURN_ON_ERROR(vendor_read(h, 0x8383, 0x0000), TAG, "init read 8383 #2 failed");
    ESP_RETURN_ON_ERROR(vendor_write(h, 0x0000, 0x0001), TAG, "init write 0/1 failed");
    ESP_RETURN_ON_ERROR(vendor_write(h, 0x0001, 0x0000), TAG, "init write 1/0 failed");
    ESP_RETURN_ON_ERROR(vendor_write(h, 0x0002, 0x0044), TAG, "init write 2/44 failed");
    ESP_RETURN_ON_ERROR(vendor_write(h, 0x0008, 0x0000), TAG, "init write 8/0 failed");
    ESP_RETURN_ON_ERROR(vendor_write(h, 0x0009, 0x0000), TAG, "init write 9/0 failed");
    return ESP_OK;
}

esp_err_t pl2303_vcp_open(uint16_t pid, uint8_t interface_idx,
                          const cdc_acm_host_device_config_t *dev_config,
                          cdc_acm_dev_hdl_t *cdc_hdl_ret)
{
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    uint16_t opened_pid = pid;
    if (pid == PL2303_PID_AUTO) {
        static const uint16_t supported[] = {PL2303_PID, PL2303_TB_PID, PL2303_GC_PID, PL2303_GB_PID, PL2303_GT_PID, PL2303_GL_PID, PL2303_GE_PID, PL2303_GS_PID};
        for (size_t i = 0; i < sizeof(supported) / sizeof(supported[0]); ++i) {
            ret = cdc_acm_host_open(PROLIFIC_VID, supported[i], interface_idx, dev_config, cdc_hdl_ret);
            if (ret == ESP_OK) { opened_pid = supported[i]; break; }
        }
    } else {
        ret = cdc_acm_host_open(PROLIFIC_VID, pid, interface_idx, dev_config, cdc_hdl_ret);
    }
    if (ret != ESP_OK) return ret;
    if (opened_pid == PL2303_PID) {
        ret = pl2303_legacy_init(*cdc_hdl_ret);
        if (ret != ESP_OK) return ret;
    }
    // PL2303 accepts the normal CDC line-coding and control-line requests already
    // supplied by usb_host_cdc_acm, so no function-table override is needed.
    return ESP_OK;
}
