#include "usb_bridge.h"
#include "ble_bridge.h"
#include "field_programmer.h"

#include <memory>
#include <cstring>
#include <atomic>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "usb/usb_host.h"
#include "usb/cdc_acm_host.h"
#include "usb/vcp.hpp"
#include "usb/vcp_ch34x.hpp"
#include "usb/vcp_cp210x.hpp"
#include "usb/vcp_ftdi.hpp"
#include "usb/vcp_pl2303.hpp"

using namespace esp_usb;
static const char *TAG = "pc_usb";

namespace {
constexpr size_t TX_CHUNK_MAX = 512;
struct TxPacket { size_t len; uint8_t data[TX_CHUNK_MAX]; };

QueueHandle_t tx_queue = nullptr;
SemaphoreHandle_t dev_lock = nullptr;
std::unique_ptr<CdcAcmDevice> device;
std::atomic_bool connected{false};
std::atomic_bool session_active{false};
std::atomic_bool reopen_requested{false};
std::atomic_uint_fast32_t rx_count{0};
std::atomic_uint_fast32_t tx_count{0};
char backend_name[24] = "none";

uint32_t current_baud = 9600;
uint8_t current_data_bits = 8;
uint8_t current_stop_bits = 0;
uint8_t current_parity = 0;
bool current_dtr = false;
bool current_rts = false;

bool handle_rx(const uint8_t *data, size_t data_len, void *)
{
    rx_count += data_len;
    if (data_len) {
        field_programmer_note_radio_rx(data, data_len);
        if (session_active.load()) ble_bridge_notify_data(data, data_len);
    }
    return true;
}

void handle_event(const cdc_acm_host_dev_event_data_t *event, void *)
{
    if (!event) return;
    if (event->type == CDC_ACM_HOST_ERROR) {
        ESP_LOGW(TAG, "CDC/VCP error event");
    } else if (event->type == CDC_ACM_HOST_DEVICE_DISCONNECTED) {
        ESP_LOGW(TAG, "USB serial cable disconnected");
        connected = false;
        session_active = false;
    }
}

void usb_lib_task(void *)
{
    while (true) {
        uint32_t event_flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
    }
}

esp_err_t apply_line_locked()
{
    if (!device) return ESP_ERR_INVALID_STATE;
    cdc_acm_line_coding_t coding = {};
    coding.dwDTERate = current_baud;
    coding.bCharFormat = current_stop_bits;
    coding.bParityType = current_parity;
    coding.bDataBits = current_data_bits;
    esp_err_t err = device->line_coding_set(&coding);
    if (err != ESP_OK) return err;
    return device->set_control_line_state(current_dtr, current_rts);
}

void vcp_open_task(void *)
{
    VCP::register_driver<FT23x>();
    VCP::register_driver<CP210x>();
    VCP::register_driver<CH34x>();
    VCP::register_driver<PL2303>();

    const cdc_acm_host_device_config_t dev_config = {
        .connection_timeout_ms = 1000,
        .out_buffer_size = 4096,
        .in_buffer_size = 4096,
        .event_cb = handle_event,
        .data_cb = handle_rx,
        .user_arg = nullptr,
    };

    for (;;) {
        if (!connected.load()) {
            ESP_LOGI(TAG, "Waiting for USB serial cable (CDC/CH340/CH341/CH343/CP210x/FTDI/PL2303)...");
            CdcAcmDevice *opened = nullptr;
            try {
                opened = VCP::open(&dev_config);
            } catch (esp_err_t err) {
                ESP_LOGD(TAG, "VCP open exception: %s", esp_err_to_name(err));
            } catch (...) {
                ESP_LOGW(TAG, "VCP open threw unknown exception");
            }
            if (opened) {
                xSemaphoreTake(dev_lock, portMAX_DELAY);
                device.reset(opened);
                strlcpy(backend_name, "auto-vcp", sizeof(backend_name));
                esp_err_t err = apply_line_locked();
                if (err != ESP_OK) ESP_LOGW(TAG, "Initial serial setup: %s", esp_err_to_name(err));
                connected = true;
                reopen_requested = false;
                xSemaphoreGive(dev_lock);
                ESP_LOGI(TAG, "USB serial cable connected; backend auto-selected");
            }
        }

        if (reopen_requested.load() && connected.load()) {
            xSemaphoreTake(dev_lock, portMAX_DELAY);
            device.reset();
            connected = false;
            session_active = false;
            strlcpy(backend_name, "none", sizeof(backend_name));
            reopen_requested = false;
            xSemaphoreGive(dev_lock);
            ESP_LOGI(TAG, "USB backend reopened by request");
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void tx_task(void *)
{
    TxPacket pkt;
    while (true) {
        if (xQueueReceive(tx_queue, &pkt, portMAX_DELAY) != pdTRUE) continue;
        if (!connected.load() || !session_active.load()) continue;
        xSemaphoreTake(dev_lock, portMAX_DELAY);
        if (device) {
            esp_err_t err = device->tx_blocking(pkt.data, pkt.len, 1500);
            if (err == ESP_OK) tx_count += pkt.len;
            else ESP_LOGW(TAG, "USB TX failed: %s", esp_err_to_name(err));
        }
        xSemaphoreGive(dev_lock);
    }
}
}

void usb_bridge_init(void)
{
    dev_lock = xSemaphoreCreateMutex();
    tx_queue = xQueueCreate(48, sizeof(TxPacket));
    if (!dev_lock || !tx_queue) abort();

    usb_host_config_t host_config = {};
    host_config.skip_phy_setup = false;
    host_config.intr_flags = ESP_INTR_FLAG_LEVEL1;
    ESP_ERROR_CHECK(usb_host_install(&host_config));
    xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, nullptr, 15, nullptr, 0);
    ESP_ERROR_CHECK(cdc_acm_host_install(nullptr));
    xTaskCreatePinnedToCore(vcp_open_task, "vcp_open", 6144, nullptr, 9, nullptr, 1);
    xTaskCreatePinnedToCore(tx_task, "usb_tx", 4096, nullptr, 10, nullptr, 1);
}

bool usb_bridge_connected(void) { return connected.load(); }
bool usb_bridge_session_active(void) { return session_active.load(); }
void usb_bridge_set_session(bool active) { session_active = active && connected.load(); }
uint32_t usb_bridge_rx_bytes(void) { return rx_count.load(); }
uint32_t usb_bridge_tx_bytes(void) { return tx_count.load(); }
const char *usb_bridge_backend_name(void) { return backend_name; }
void usb_bridge_request_reopen(void) { reopen_requested = true; }

esp_err_t usb_bridge_set_line(uint32_t baud, uint8_t data_bits, uint8_t stop_bits, uint8_t parity)
{
    current_baud = baud;
    current_data_bits = data_bits;
    current_stop_bits = stop_bits;
    current_parity = parity;
    if (!connected.load()) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(dev_lock, portMAX_DELAY);
    esp_err_t err = apply_line_locked();
    xSemaphoreGive(dev_lock);
    return err;
}

esp_err_t usb_bridge_set_lines(bool dtr, bool rts)
{
    current_dtr = dtr;
    current_rts = rts;
    if (!connected.load()) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(dev_lock, portMAX_DELAY);
    esp_err_t err = device ? device->set_control_line_state(dtr, rts) : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(dev_lock);
    return err;
}

bool usb_bridge_enqueue_tx(const uint8_t *data, size_t len)
{
    if (!data || !len || len > TX_CHUNK_MAX || !tx_queue) return false;
    TxPacket pkt{};
    pkt.len = len;
    memcpy(pkt.data, data, len);
    const bool queued = xQueueSend(tx_queue, &pkt, 0) == pdTRUE;
    if (queued) field_programmer_note_host_tx(data, len);
    return queued;
}

esp_err_t usb_bridge_write_blocking(const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (!data || !len || !connected.load()) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(dev_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    size_t off = 0;
    while (device && off < len) {
        uint8_t tmp[TX_CHUNK_MAX];
        const size_t n = std::min(len - off, sizeof(tmp));
        memcpy(tmp, data + off, n);
        err = device->tx_blocking(tmp, n, timeout_ms);
        if (err != ESP_OK) break;
        tx_count += n;
        off += n;
    }
    if (!device) err = ESP_ERR_INVALID_STATE;
    xSemaphoreGive(dev_lock);
    return err;
}
