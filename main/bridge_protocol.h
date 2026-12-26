#pragma once
#include <stdint.h>

#define PC_BRIDGE_PROTOCOL_VERSION 4
#define PC_BRIDGE_NAME "PocketCHIRP Field Programmer"
#define PC_FIELD_FIRMWARE_VERSION "0.2.10"

// 128-bit UUIDs. Service is the frozen PocketCHIRP bridge UUID.
// Characteristics live in the same UUID family.
#define PC_UUID_SERVICE_STR "8f6a2c50-3d47-4b72-9a31-50ce6b7d1000"
#define PC_UUID_DATA_TX_STR "8f6a2c51-3d47-4b72-9a31-50ce6b7d1000"
#define PC_UUID_DATA_RX_STR "8f6a2c52-3d47-4b72-9a31-50ce6b7d1000"
#define PC_UUID_CONTROL_STR "8f6a2c53-3d47-4b72-9a31-50ce6b7d1000"
#define PC_UUID_FILE_STR "8f6a2c54-3d47-4b72-9a31-50ce6b7d1000"

// CONTROL request: [command][payload...]
// CONTROL response: [command|0x80][status][payload...]
enum pc_cmd : uint8_t {
    PC_CMD_HELLO         = 0x01,
    PC_CMD_START_SESSION = 0x02,
    PC_CMD_SET_LINE      = 0x03,
    PC_CMD_SET_DTR       = 0x04,
    PC_CMD_SET_RTS       = 0x05,
    PC_CMD_END_SESSION   = 0x06,
    PC_CMD_GET_STATUS    = 0x07,
    PC_CMD_USB_REOPEN    = 0x08,
    PC_CMD_FIELD_INFO    = 0x20,
    PC_CMD_IMAGE_BEGIN   = 0x21,
    PC_CMD_IMAGE_COMMIT  = 0x22,
    PC_CMD_IMAGE_ERASE   = 0x23,
    PC_CMD_RECORD_WRITE_BEGIN  = 0x24,
    PC_CMD_RECORD_WRITE_COMMIT = 0x25,
    PC_CMD_RECORD_WRITE_ABORT  = 0x26,
    PC_CMD_WRITE_STORED  = 0x27,
    PC_CMD_RECORD_READ_BEGIN   = 0x28,
    PC_CMD_RECORD_READ_COMMIT  = 0x29,
    PC_CMD_RECORD_READ_ABORT   = 0x2A,
    PC_CMD_READ_STORED         = 0x2B,
    PC_CMD_OTA_BEGIN     = 0x30,
    PC_CMD_OTA_COMMIT    = 0x31,
    PC_CMD_OTA_ABORT     = 0x32,
};

enum pc_status : uint8_t {
    PC_ST_OK             = 0x00,
    PC_ST_BAD_CMD        = 0x01,
    PC_ST_BAD_LENGTH     = 0x02,
    PC_ST_NO_USB         = 0x03,
    PC_ST_USB_ERROR      = 0x04,
    PC_ST_QUEUE_FULL     = 0x05,
};

// START_SESSION / SET_LINE payload
// baud LE32, data_bits U8, stop_bits U8 (0=1,1=1.5,2=2), parity U8
// START_SESSION has two extra bytes: dtr U8, rts U8
struct __attribute__((packed)) pc_line_request {
    uint32_t baud;
    uint8_t data_bits;
    uint8_t stop_bits;
    uint8_t parity;
};
