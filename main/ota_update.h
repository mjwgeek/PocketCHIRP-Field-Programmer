#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

bool field_ota_active(void);
esp_err_t field_ota_begin(uint32_t image_size, uint32_t expected_crc32);
esp_err_t field_ota_write(uint32_t offset, const uint8_t *data, size_t len);
esp_err_t field_ota_commit(void);
void field_ota_abort(void);
void field_ota_mark_valid_later(void);

#ifdef __cplusplus
}
#endif
