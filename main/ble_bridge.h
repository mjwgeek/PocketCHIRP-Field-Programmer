#pragma once
#include <stddef.h>
#include <stdint.h>

void ble_bridge_init(void);
void ble_bridge_notify_data(const uint8_t *data, size_t len);
void ble_bridge_notify_control(const uint8_t *data, size_t len);
