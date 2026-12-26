#include "ble_bridge.h"
#include "bridge_protocol.h"
#include "usb_bridge.h"
#include "field_programmer.h"
#include "ota_update.h"

#include <cstring>
#include <algorithm>

#include "esp_log.h"
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "pc_ble";
static uint8_t own_addr_type;
static uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t data_rx_handle = 0;
static uint16_t control_handle = 0;
static uint16_t file_handle = 0;
static uint16_t ff01_handle = 0;
static uint16_t ffe1_handle = 0;
static uint16_t negotiated_mtu = 23;

// BLE_UUID128_INIT takes bytes in little-endian UUID order.
static const ble_uuid128_t svc_uuid = BLE_UUID128_INIT(
    0x00,0x10,0x7d,0x6b,0xce,0x50,0x31,0x9a,0x72,0x4b,0x47,0x3d,0x50,0x2c,0x6a,0x8f);
static const ble_uuid128_t tx_uuid = BLE_UUID128_INIT(
    0x00,0x10,0x7d,0x6b,0xce,0x50,0x31,0x9a,0x72,0x4b,0x47,0x3d,0x51,0x2c,0x6a,0x8f);
static const ble_uuid128_t rx_uuid = BLE_UUID128_INIT(
    0x00,0x10,0x7d,0x6b,0xce,0x50,0x31,0x9a,0x72,0x4b,0x47,0x3d,0x52,0x2c,0x6a,0x8f);
static const ble_uuid128_t ctl_uuid = BLE_UUID128_INIT(
    0x00,0x10,0x7d,0x6b,0xce,0x50,0x31,0x9a,0x72,0x4b,0x47,0x3d,0x53,0x2c,0x6a,0x8f);
static const ble_uuid128_t file_uuid = BLE_UUID128_INIT(
    0x00,0x10,0x7d,0x6b,0xce,0x50,0x31,0x9a,0x72,0x4b,0x47,0x3d,0x54,0x2c,0x6a,0x8f);

// Additive BLE-UART compatibility profiles. PocketCHIRP continues to use
// the unique native 128-bit service above.
static const ble_uuid16_t ff00_uuid = BLE_UUID16_INIT(0xFF00);
static const ble_uuid16_t ff01_uuid = BLE_UUID16_INIT(0xFF01);
static const ble_uuid16_t ff02_uuid = BLE_UUID16_INIT(0xFF02);
static const ble_uuid16_t ffe0_uuid = BLE_UUID16_INIT(0xFFE0);
static const ble_uuid16_t ffe1_uuid = BLE_UUID16_INIT(0xFFE1);

static void send_control_reply(uint8_t cmd, uint8_t status, const uint8_t *payload=nullptr, size_t payload_len=0)
{
    uint8_t buf[96];
    size_t n = 0;
    buf[n++] = cmd | 0x80;
    buf[n++] = status;
    if (payload && payload_len) {
        payload_len = std::min(payload_len, sizeof(buf)-n);
        memcpy(buf+n, payload, payload_len);
        n += payload_len;
    }
    ble_bridge_notify_control(buf, n);
}

static int flatten_write(struct os_mbuf *om, uint8_t *dst, size_t cap, size_t *out_len)
{
    uint16_t len = OS_MBUF_PKTLEN(om);
    if (len > cap) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    int rc = ble_hs_mbuf_to_flat(om, dst, len, nullptr);
    if (rc != 0) return BLE_ATT_ERR_UNLIKELY;
    *out_len = len;
    return 0;
}

static int tx_access(uint16_t, uint16_t, struct ble_gatt_access_ctxt *ctxt, void *)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    uint8_t buf[512]; size_t len = 0;
    int rc = flatten_write(ctxt->om, buf, sizeof(buf), &len);
    if (rc) return rc;
    if (!usb_bridge_session_active()) return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    if (!usb_bridge_enqueue_tx(buf, len)) return BLE_ATT_ERR_INSUFFICIENT_RES;
    return 0;
}

static uint32_t le32(const uint8_t *p);

static int ensure_compat_session()
{
    if (usb_bridge_session_active()) return 0;
    if (!usb_bridge_connected()) return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    if (usb_bridge_set_line(9600, 8, 0, 0) != ESP_OK) return BLE_ATT_ERR_UNLIKELY;
    if (usb_bridge_set_lines(false, false) != ESP_OK) return BLE_ATT_ERR_UNLIKELY;
    usb_bridge_set_session(true);
    ESP_LOGI(TAG, "Compatibility BLE UART session auto-started at 9600 8N1");
    return 0;
}

static int compatibility_uart_access(uint16_t, uint16_t,
                                     struct ble_gatt_access_ctxt *ctxt, void *)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    uint8_t buf[512]; size_t len = 0;
    int rc = flatten_write(ctxt->om, buf, sizeof(buf), &len);
    if (rc) return rc;
    rc = ensure_compat_session();
    if (rc) return rc;
    if (!usb_bridge_enqueue_tx(buf, len)) return BLE_ATT_ERR_INSUFFICIENT_RES;
    return 0;
}

static int file_access(uint16_t, uint16_t,
                       struct ble_gatt_access_ctxt *ctxt, void *)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    uint8_t buf[512]; size_t len = 0;
    int rc = flatten_write(ctxt->om, buf, sizeof(buf), &len);
    if (rc) return rc;
    if (len < 5) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    const esp_err_t err = field_ota_active()
        ? field_ota_write(le32(buf), &buf[4], len - 4)
        : field_programmer_image_write(le32(buf), &buf[4], len - 4);
    return err == ESP_OK ? 0 : BLE_ATT_ERR_UNLIKELY;
}

// NimBLE requires every registered characteristic to provide an access
// callback, even notify-only characteristics. DATA_RX is never read or
// written by the client, so this callback simply rejects unexpected access.
static int rx_access(uint16_t, uint16_t, struct ble_gatt_access_ctxt *, void *)
{
    return BLE_ATT_ERR_READ_NOT_PERMITTED;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}

static int ctl_access(uint16_t, uint16_t, struct ble_gatt_access_ctxt *ctxt, void *)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    uint8_t buf[96]; size_t len = 0;
    int rc = flatten_write(ctxt->om, buf, sizeof(buf), &len);
    if (rc) return rc;
    if (!len) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    const uint8_t cmd = buf[0];

    switch (cmd) {
    case PC_CMD_HELLO: {
        uint8_t out[6] = {PC_BRIDGE_PROTOCOL_VERSION,
                          (uint8_t)usb_bridge_connected(),
                          (uint8_t)usb_bridge_session_active(), 0,0,0};
        send_control_reply(cmd, PC_ST_OK, out, sizeof(out));
        break;
    }
    case PC_CMD_START_SESSION:
        if (len < 10) { send_control_reply(cmd, PC_ST_BAD_LENGTH); break; }
        if (!usb_bridge_connected()) { send_control_reply(cmd, PC_ST_NO_USB); break; }
        if (usb_bridge_set_line(le32(&buf[1]), buf[5], buf[6], buf[7]) != ESP_OK ||
            usb_bridge_set_lines(buf[8] != 0, buf[9] != 0) != ESP_OK) {
            send_control_reply(cmd, PC_ST_USB_ERROR); break;
        }
        field_programmer_note_line_config(le32(&buf[1]), buf[5], buf[6], buf[7]);
        field_programmer_note_modem_lines(buf[8] != 0, buf[9] != 0);
        usb_bridge_set_session(true);
        send_control_reply(cmd, PC_ST_OK);
        break;
    case PC_CMD_SET_LINE:
        if (len < 8) { send_control_reply(cmd, PC_ST_BAD_LENGTH); break; }
        if (usb_bridge_set_line(le32(&buf[1]), buf[5], buf[6], buf[7]) == ESP_OK) {
            field_programmer_note_line_config(le32(&buf[1]), buf[5], buf[6], buf[7]);
            send_control_reply(cmd, PC_ST_OK);
        } else {
            send_control_reply(cmd, PC_ST_USB_ERROR);
        }
        break;
    case PC_CMD_SET_DTR:
    case PC_CMD_SET_RTS: {
        if (len < 2) { send_control_reply(cmd, PC_ST_BAD_LENGTH); break; }
        static bool dtr=false, rts=false;
        if (cmd == PC_CMD_SET_DTR) dtr = buf[1] != 0; else rts = buf[1] != 0;
        if (usb_bridge_set_lines(dtr, rts) == ESP_OK) {
            field_programmer_note_modem_lines(dtr, rts);
            send_control_reply(cmd, PC_ST_OK);
        } else {
            send_control_reply(cmd, PC_ST_USB_ERROR);
        }
        break;
    }
    case PC_CMD_END_SESSION:
        usb_bridge_set_session(false);
        send_control_reply(cmd, PC_ST_OK);
        break;
    case PC_CMD_GET_STATUS: {
        uint8_t out[12] = {};
        out[0] = usb_bridge_connected(); out[1] = usb_bridge_session_active();
        uint32_t rx = usb_bridge_rx_bytes(), tx = usb_bridge_tx_bytes();
        memcpy(&out[2], &rx, 4); memcpy(&out[6], &tx, 4);
        send_control_reply(cmd, PC_ST_OK, out, 10);
        break;
    }
    case PC_CMD_USB_REOPEN:
        usb_bridge_request_reopen();
        send_control_reply(cmd, PC_ST_OK);
        break;
    case PC_CMD_FIELD_INFO: {
        field_programmer_info_t info{};
        field_programmer_get_info(&info);
        uint8_t out[24] = {};
        out[0] = info.image_valid ? 1 : 0;
        out[1] = info.write_recipe_valid ? 1 : 0;
        out[2] = info.write_replay_active ? 1 : 0;
        out[3] = info.read_recipe_valid ? 1 : 0;
        memcpy(&out[4], &info.image_size, 4);
        memcpy(&out[8], &info.image_crc32, 4);
        memcpy(&out[12], &info.write_recipe_size, 4);
        memcpy(&out[16], &info.read_recipe_size, 4);
        out[20] = info.read_replay_active ? 1 : 0;
        send_control_reply(cmd, PC_ST_OK, out, sizeof(out));
        break;
    }
    case PC_CMD_IMAGE_BEGIN: {
        if (len < 9) { send_control_reply(cmd, PC_ST_BAD_LENGTH); break; }
        // Protocol v4 optionally adds raw CHIRP mmap length after size+CRC.
        // Older Android builds remain compatible and pass 0 here.
        const uint32_t raw_size = len >= 13 ? le32(&buf[9]) : 0;
        send_control_reply(cmd,
            field_programmer_image_begin(le32(&buf[1]), le32(&buf[5]), raw_size) == ESP_OK
                ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    }
    case PC_CMD_IMAGE_COMMIT:
        send_control_reply(cmd, field_programmer_image_commit() == ESP_OK ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    case PC_CMD_IMAGE_ERASE:
        send_control_reply(cmd, field_programmer_erase_image() == ESP_OK ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    case PC_CMD_RECORD_WRITE_BEGIN:
        send_control_reply(cmd, field_programmer_record_write_begin() == ESP_OK ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    case PC_CMD_RECORD_WRITE_COMMIT:
        send_control_reply(cmd, field_programmer_record_write_commit() == ESP_OK ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    case PC_CMD_RECORD_WRITE_ABORT:
        field_programmer_record_write_abort();
        send_control_reply(cmd, PC_ST_OK);
        break;
    case PC_CMD_WRITE_STORED:
        send_control_reply(cmd, field_programmer_write_stored_async() == ESP_OK ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    case PC_CMD_RECORD_READ_BEGIN:
        send_control_reply(cmd, field_programmer_record_read_begin() == ESP_OK ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    case PC_CMD_RECORD_READ_COMMIT:
        send_control_reply(cmd, field_programmer_record_read_commit() == ESP_OK ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    case PC_CMD_RECORD_READ_ABORT:
        field_programmer_record_read_abort();
        send_control_reply(cmd, PC_ST_OK);
        break;
    case PC_CMD_READ_STORED:
        send_control_reply(cmd, field_programmer_read_stored_async() == ESP_OK ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    case PC_CMD_OTA_BEGIN:
        if (len < 9) { send_control_reply(cmd, PC_ST_BAD_LENGTH); break; }
        usb_bridge_set_session(false);
        send_control_reply(cmd, field_ota_begin(le32(&buf[1]), le32(&buf[5])) == ESP_OK ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    case PC_CMD_OTA_COMMIT:
        send_control_reply(cmd, field_ota_commit() == ESP_OK ? PC_ST_OK : PC_ST_USB_ERROR);
        break;
    case PC_CMD_OTA_ABORT:
        field_ota_abort();
        send_control_reply(cmd, PC_ST_OK);
        break;
    default:
        send_control_reply(cmd, PC_ST_BAD_CMD);
        break;
    }
    return 0;
}

// ESP-IDF 6.1/NimBLE added fields to these public structs.  Build the
// definitions from zero-initialized storage instead of using partial aggregate
// initializers, so -Werror=missing-field-initializers does not break whenever
// optional NimBLE fields are added.
static struct ble_gatt_chr_def bridge_chrs[5] = {};
static struct ble_gatt_chr_def ff00_chrs[3] = {};
static struct ble_gatt_chr_def ffe0_chrs[2] = {};
static struct ble_gatt_svc_def svcs[4] = {};

static void init_gatt_defs()
{
    // DATA_TX: phone -> bridge
    bridge_chrs[0].uuid = &tx_uuid.u;
    bridge_chrs[0].access_cb = tx_access;
    bridge_chrs[0].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP;

    // DATA_RX: bridge -> phone
    bridge_chrs[1].uuid = &rx_uuid.u;
    bridge_chrs[1].access_cb = rx_access;
    bridge_chrs[1].flags = BLE_GATT_CHR_F_NOTIFY;
    bridge_chrs[1].val_handle = &data_rx_handle;

    // CONTROL: reliable configuration/status path
    bridge_chrs[2].uuid = &ctl_uuid.u;
    bridge_chrs[2].access_cb = ctl_access;
    bridge_chrs[2].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_INDICATE | BLE_GATT_CHR_F_NOTIFY;
    bridge_chrs[2].val_handle = &control_handle;

    // FILE/OTA data channel: [offset LE32][payload...]
    bridge_chrs[3].uuid = &file_uuid.u;
    bridge_chrs[3].access_cb = file_access;
    bridge_chrs[3].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP;
    bridge_chrs[3].val_handle = &file_handle;

    // FF00 programmer-style compatibility profile
    ff00_chrs[0].uuid = &ff01_uuid.u;
    ff00_chrs[0].access_cb = rx_access;
    ff00_chrs[0].flags = BLE_GATT_CHR_F_NOTIFY;
    ff00_chrs[0].val_handle = &ff01_handle;
    ff00_chrs[1].uuid = &ff02_uuid.u;
    ff00_chrs[1].access_cb = compatibility_uart_access;
    ff00_chrs[1].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP;

    // FFE0/FFE1 UART compatibility profile
    ffe0_chrs[0].uuid = &ffe1_uuid.u;
    ffe0_chrs[0].access_cb = compatibility_uart_access;
    ffe0_chrs[0].flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY;
    ffe0_chrs[0].val_handle = &ffe1_handle;

    svcs[0].type = BLE_GATT_SVC_TYPE_PRIMARY;
    svcs[0].uuid = &svc_uuid.u;
    svcs[0].characteristics = bridge_chrs;

    svcs[1].type = BLE_GATT_SVC_TYPE_PRIMARY;
    svcs[1].uuid = &ff00_uuid.u;
    svcs[1].characteristics = ff00_chrs;

    svcs[2].type = BLE_GATT_SVC_TYPE_PRIMARY;
    svcs[2].uuid = &ffe0_uuid.u;
    svcs[2].characteristics = ffe0_chrs;
    // svcs[3] remains the all-zero terminator.
}

static void advertise();

static int gap_event(struct ble_gap_event *event, void *)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "BLE connected");
        } else {
            advertise();
        }
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE disconnected");
        conn_handle = BLE_HS_CONN_HANDLE_NONE;
        negotiated_mtu = 23;
        usb_bridge_set_session(false);
        advertise();
        return 0;
    case BLE_GAP_EVENT_MTU:
        negotiated_mtu = event->mtu.value;
        ESP_LOGI(TAG, "BLE MTU %u", negotiated_mtu);
        return 0;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        return 0;
    default:
        return 0;
    }
}

static void advertise()
{
    // Legacy BLE advertising payloads are limited to 31 bytes. The complete
    // PocketCHIRP name plus a 128-bit service UUID does not fit in one packet,
    // so advertise the service UUID and put the complete name in the scan
    // response. rc=4 from ble_gap_adv_set_fields() is BLE_HS_EMSGSIZE.
    struct ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = (ble_uuid128_t *)&svc_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    static ble_uuid16_t compat_svcs[] = {
        BLE_UUID16_INIT(0xFF00), BLE_UUID16_INIT(0xFFE0)
    };
    fields.uuids16 = compat_svcs;
    fields.num_uuids16 = 2;
    fields.uuids16_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv fields rc=%d", rc);
        return;
    }

    struct ble_hs_adv_fields rsp = {};
    const char *name = ble_svc_gap_device_name();
    rsp.name = (uint8_t *)name;
    rsp.name_len = strlen(name);
    rsp.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGE(TAG, "scan response fields rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params p = {};
    p.conn_mode = BLE_GAP_CONN_MODE_UND;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(own_addr_type, nullptr, BLE_HS_FOREVER, &p, gap_event, nullptr);
    if (rc != 0) {
        ESP_LOGW(TAG, "adv start rc=%d", rc);
    } else {
        ESP_LOGI(TAG, "BLE advertising as %s", name);
    }
}

static void on_sync()
{
    ble_hs_id_infer_auto(0, &own_addr_type);
    advertise();
}

static void host_task(void *)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ble_bridge_init(void)
{
    ESP_ERROR_CHECK(nimble_port_init());
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set(PC_BRIDGE_NAME);
    ble_hs_cfg.sync_cb = on_sync;
    init_gatt_defs();
    int rc = ble_gatts_count_cfg(svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gatts_count_cfg failed rc=%d", rc);
        abort();
    }
    rc = ble_gatts_add_svcs(svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gatts_add_svcs failed rc=%d", rc);
        abort();
    }
    nimble_port_freertos_init(host_task);
}

static void notify_handle(uint16_t attr_handle, const uint8_t *data, size_t len)
{
    if (conn_handle == BLE_HS_CONN_HANDLE_NONE || !attr_handle || !data || !len) return;
    size_t max_payload = negotiated_mtu > 3 ? negotiated_mtu - 3 : 20;
    while (len) {
        size_t n = std::min(len, max_payload);
        struct os_mbuf *om = ble_hs_mbuf_from_flat(data, n);
        if (!om) return;
        int rc = ble_gatts_notify_custom(conn_handle, attr_handle, om);
        if (rc != 0) return;
        data += n; len -= n;
    }
}

void ble_bridge_notify_data(const uint8_t *data, size_t len)
{
    notify_handle(data_rx_handle, data, len);
    notify_handle(ff01_handle, data, len);
    notify_handle(ffe1_handle, data, len);
}

void ble_bridge_notify_control(const uint8_t *data, size_t len)
{
    notify_handle(control_handle, data, len);
}
