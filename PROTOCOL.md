# PocketCHIRP Field Programmer BLE Bridge Protocol (v4)

All CONTROL integers are little-endian.

The firmware reports protocol version 4 in HELLO. Commands 0x01–0x08 are inherited from the original bridge protocol.

## CONTROL packet framing

Request: `[command][payload...]`

Response notification: `[command | 0x80][status][payload...]`

Statuses: 0 OK, 1 bad command, 2 bad length, 3 no USB cable, 4 USB error, 5 queue full.

## Commands

### 0x01 HELLO
No payload.

Response payload: protocol version, USB-connected flag, session-active flag, reserved bytes.

### 0x02 START_SESSION
Payload (9 bytes):

- baud: uint32 LE
- data bits: uint8 (normally 8)
- stop bits: uint8 (`0=1`, `1=1.5`, `2=2`)
- parity: uint8 (`0=None`, `1=Odd`, `2=Even`, `3=Mark`, `4=Space`)
- DTR: uint8 boolean
- RTS: uint8 boolean

After a successful START_SESSION, DATA_TX and DATA_RX are live byte streams.

### 0x03 SET_LINE
Payload (7 bytes): baud LE32, data bits, stop bits, parity.

### 0x04 SET_DTR
Payload: one boolean byte.

### 0x05 SET_RTS
Payload: one boolean byte.

### 0x06 END_SESSION
No payload. DATA_TX is ignored until the next START_SESSION.

### 0x07 GET_STATUS
Response payload:

- USB connected U8
- session active U8
- RX byte count U32 LE
- TX byte count U32 LE

### 0x08 USB_REOPEN
Drops the current VCP object and returns to cable auto-detection.

## Data plane

DATA_TX is write/write-without-response. PocketCHIRP may send any binary radio traffic; the firmware does not inspect or modify it.

DATA_RX is notify. Incoming USB serial data is segmented only at the BLE ATT payload boundary; byte ordering is preserved.


## Field Programmer v0.2.3 additions

The original PocketCHIRP service UUID and DATA_TX/DATA_RX/CONTROL characteristics are preserved.

Additional native FILE characteristic:

- `8f6a2c54-3d47-4b72-9a31-50ce6b7d1000` — sequential image/OTA chunks encoded as `[offset LE32][payload...]`.

Additional CONTROL commands:

- `0x20` FIELD_INFO
- `0x21` IMAGE_BEGIN (`size LE32`, `crc32 LE32`)
- `0x22` IMAGE_COMMIT
- `0x23` IMAGE_ERASE
- `0x24` RECORD_WRITE_BEGIN
- `0x25` RECORD_WRITE_COMMIT
- `0x26` RECORD_WRITE_ABORT
- `0x27` WRITE_STORED
- `0x30` OTA_BEGIN (`size LE32`, `crc32 LE32`)
- `0x31` OTA_COMMIT
- `0x32` OTA_ABORT

Compatibility services are additive: FF00 with FF01 notify / FF02 write, and FFE0 with FFE1 write+notify. They auto-open a conventional 9600 8N1 session when a compatibility client writes and no native session is active.


### v0.2.4 recipe commands

- `0x28 RECORD_READ_BEGIN`
- `0x29 RECORD_READ_COMMIT`
- `0x2A RECORD_READ_ABORT`
- `0x2B READ_STORED`

PocketCHIRP stages the completed CHIRP image over FILE after a successful read,
then commits the read recipe. A successful write stages the exact image first,
records the write transaction, and commits the write recipe only after the owning
driver returns normally.


### v0.2.5 / protocol 4 IMAGE_BEGIN extension

`IMAGE_BEGIN` accepts the original 8-byte payload for backward compatibility:

`[image_size LE32][image_crc32 LE32]`

Protocol 4 callers may append:

`[raw_mmap_size LE32]`

The Field Programmer stores the raw/full-image boundary and metadata CRC so a
verified READ recipe can remain format-bound while the raw radio contents change.
