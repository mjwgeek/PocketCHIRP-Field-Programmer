#include "esp_log.h"
#include "nvs_flash.h"
#include "usb_bridge.h"
#include "bridge_protocol.h"
#include "ble_bridge.h"
#include "field_programmer.h"
#include "ota_update.h"

static const char *TAG = "PocketCHIRP";

extern "C" void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    ESP_LOGI(TAG, "PocketCHIRP Field Programmer firmware v%s", PC_FIELD_FIRMWARE_VERSION);
    ESP_LOGI(TAG, "BLE name: %s", PC_BRIDGE_NAME);
    ESP_LOGI(TAG, "Native USB host: GPIO19 D-, GPIO20 D+");

    usb_bridge_init();
    field_programmer_init();
    field_ota_mark_valid_later();
    ble_bridge_init();
}
