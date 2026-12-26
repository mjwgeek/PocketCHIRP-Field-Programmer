#include "ota_update.h"

#include <atomic>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "pc_ota";

namespace {
std::atomic_bool active{false};
esp_ota_handle_t ota_handle = 0;
const esp_partition_t *ota_partition = nullptr;
uint32_t expected_size = 0;
uint32_t expected_crc = 0;
uint32_t written = 0;
uint32_t running_crc = 0;

uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

void restart_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(750));
    esp_restart();
}

void validate_task(void *)
{
    // Give the USB host, storage and BLE stack time to initialize. If the new
    // image crashes before this point, ESP-IDF rollback can return to the prior slot.
    vTaskDelay(pdMS_TO_TICKS(5000));
    const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) ESP_LOGI(TAG, "OTA image marked valid");
    else if (err != ESP_ERR_NOT_FOUND) ESP_LOGW(TAG, "mark-valid: %s", esp_err_to_name(err));
    vTaskDelete(nullptr);
}
}

bool field_ota_active(void) { return active.load(); }

esp_err_t field_ota_begin(uint32_t image_size, uint32_t expected_crc32)
{
    if (!image_size || active.exchange(true)) return ESP_ERR_INVALID_STATE;
    ota_partition = esp_ota_get_next_update_partition(nullptr);
    if (!ota_partition || image_size > ota_partition->size) {
        active = false;
        return ESP_ERR_INVALID_SIZE;
    }
    expected_size = image_size;
    expected_crc = expected_crc32;
    written = 0;
    running_crc = 0;
    const esp_err_t err = esp_ota_begin(ota_partition, image_size, &ota_handle);
    if (err != ESP_OK) {
        active = false;
        ota_partition = nullptr;
        return err;
    }
    ESP_LOGI(TAG, "OTA begin: %u bytes -> %s", (unsigned)image_size, ota_partition->label);
    return ESP_OK;
}

esp_err_t field_ota_write(uint32_t offset, const uint8_t *data, size_t len)
{
    if (!active.load() || !data || !len || offset != written || written + len > expected_size)
        return ESP_ERR_INVALID_ARG;
    const esp_err_t err = esp_ota_write(ota_handle, data, len);
    if (err != ESP_OK) return err;
    running_crc = crc32_update(running_crc, data, len);
    written += static_cast<uint32_t>(len);
    return ESP_OK;
}

esp_err_t field_ota_commit(void)
{
    if (!active.load()) return ESP_ERR_INVALID_STATE;
    if (written != expected_size || running_crc != expected_crc) {
        ESP_LOGE(TAG, "OTA validation failed: size %u/%u crc %08lx/%08lx",
                 (unsigned)written, (unsigned)expected_size,
                 (unsigned long)running_crc, (unsigned long)expected_crc);
        field_ota_abort();
        return ESP_ERR_INVALID_CRC;
    }
    esp_err_t err = esp_ota_end(ota_handle);
    if (err == ESP_OK) err = esp_ota_set_boot_partition(ota_partition);
    if (err != ESP_OK) {
        active = false;
        return err;
    }
    active = false;
    ESP_LOGW(TAG, "OTA verified; rebooting into %s", ota_partition->label);
    xTaskCreate(restart_task, "ota_restart", 2048, nullptr, 15, nullptr);
    return ESP_OK;
}

void field_ota_abort(void)
{
    if (active.exchange(false) && ota_handle) esp_ota_abort(ota_handle);
    ota_handle = 0;
    ota_partition = nullptr;
    expected_size = expected_crc = written = running_crc = 0;
}

void field_ota_mark_valid_later(void)
{
    xTaskCreate(validate_task, "ota_validate", 2048, nullptr, 3, nullptr);
}
