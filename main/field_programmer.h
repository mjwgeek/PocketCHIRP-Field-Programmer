#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FP_STORE_GPIO 4
#define FP_WRITE_GPIO 5

typedef struct {
    bool image_valid;
    uint32_t image_size;
    uint32_t image_crc32;
    bool write_recipe_valid;
    uint32_t write_recipe_size;
    bool read_recipe_valid;
    uint32_t read_recipe_size;
    bool write_replay_active;
    bool read_replay_active;
} field_programmer_info_t;

void field_programmer_init(void);
void field_programmer_get_info(field_programmer_info_t *out);

esp_err_t field_programmer_image_begin(uint32_t expected_size, uint32_t expected_crc32, uint32_t raw_size);
esp_err_t field_programmer_image_write(uint32_t offset, const uint8_t *data, size_t len);
esp_err_t field_programmer_image_commit(void);
esp_err_t field_programmer_erase_image(void);

esp_err_t field_programmer_record_write_begin(void);
esp_err_t field_programmer_record_write_commit(void);
void field_programmer_record_write_abort(void);

esp_err_t field_programmer_record_read_begin(void);
esp_err_t field_programmer_record_read_commit(void);
void field_programmer_record_read_abort(void);

void field_programmer_note_host_tx(const uint8_t *data, size_t len);
void field_programmer_note_radio_rx(const uint8_t *data, size_t len);
void field_programmer_note_line_config(uint32_t baud, uint8_t data_bits, uint8_t stop_bits, uint8_t parity);
void field_programmer_note_modem_lines(bool dtr, bool rts);

esp_err_t field_programmer_write_stored_async(void);
esp_err_t field_programmer_read_stored_async(void);

#ifdef __cplusplus
}
#endif
