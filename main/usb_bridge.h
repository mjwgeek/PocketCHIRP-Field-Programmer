#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

void usb_bridge_init(void);
bool usb_bridge_connected(void);
bool usb_bridge_session_active(void);
esp_err_t usb_bridge_set_line(uint32_t baud, uint8_t data_bits, uint8_t stop_bits, uint8_t parity);
esp_err_t usb_bridge_set_lines(bool dtr, bool rts);
void usb_bridge_set_session(bool active);
bool usb_bridge_enqueue_tx(const uint8_t *data, size_t len);
esp_err_t usb_bridge_write_blocking(const uint8_t *data, size_t len, uint32_t timeout_ms);
void usb_bridge_request_reopen(void);
uint32_t usb_bridge_rx_bytes(void);
uint32_t usb_bridge_tx_bytes(void);
const char *usb_bridge_backend_name(void);
