# PocketCHIRP Field Programmer — development history through v0.2.10

First bring-up firmware for the Freenove ESP32-S3-WROOM 16 MB / 8 MB PSRAM board.

> **Rebase note:** v0.2.3 is patched directly from the known-good v0.1.6 CH343/CDC-ACM/PL2303-family source. The working USB VCP discovery/open/serial code is retained; Field Programmer features are additive.

## v0.2.10 control-input / USB hot-plug safety fix

- GPIO4 READ/STORE and GPIO5 WRITE now start safety-locked.
- Each maintained slide switch must be observed released HIGH continuously for 500 ms before it can arm.
- READ or WRITE fires only once on a fresh debounced HIGH-to-LOW transition.
- A held LOW at boot can never start an operation.
- Every USB attach/detach disarms both controls and requires a fresh released state before re-arming.
- If GPIO4 and GPIO5 are LOW simultaneously, both controls fail closed until released.
- USB enumeration remains independent of the control inputs; attaching a programming cable does not itself request READ or WRITE.


## Field Programmer additions

- Product/BLE name: `PocketCHIRP Field Programmer`.
- Native PocketCHIRP BLE service remains unchanged for backward transport compatibility.
- Adds FF00/FF01/FF02 and FFE0/FFE1 BLE-UART compatibility services in parallel.
- Adds SPIFFS storage for a PocketCHIRP-staged radio image plus a verified write recipe.
- GPIO4 is a STORE/STATUS test input; GPIO5 is a guarded standalone WRITE input. Both are active-low with internal pull-ups.
- Adds A/B BLE OTA commands using the existing `ota_0` / `ota_1` partition layout with rollback support.
- A stored image from a READ is not enough to synthesize a WRITE protocol. PocketCHIRP must capture one successful write recipe for that exact image before GPIO5 replay is allowed.

## Goal

Phone running PocketCHIRP -> BLE -> PocketCHIRP Field Programmer -> USB host -> ordinary radio programming cable -> radio.

The ESP32-S3 does **not** run CHIRP drivers. PocketCHIRP still runs the radio driver. The S3 only supplies a byte-accurate remote serial transport and automatically handles the USB-to-UART chipset in the cable.

## Included USB cable backends

- CH340 / CH341 plus CH343 VID:PID 1A86:55D3
- CP210x
- FTDI FT232 / FT23x
- standards-compliant CDC ACM through the common CDC host layer
- Prolific PL2303 classic 067B:2303 and newer 067B:23A3 family

PocketCHIRP v0.1.6 vendors a small CH34x compatibility component because Espressif 2.2.1 still lists CH340/CH341 only; the local copy adds CH343 PID 55D3 without changing the already-proven CH340/CH341 behavior. It also adds a PocketCHIRP-local PL2303 backend on top of the same CDC host layer.

## Freenove connection

Use both USB ports at the same time:

1. **UART / download port** -> PC. Use this to flash and watch logs.
2. **native USB / OTG port** -> USB-C OTG-to-USB-A-female adapter -> your existing radio programming cable -> radio.

The native ESP32-S3 USB PHY uses GPIO19 D- and GPIO20 D+.

## Build

Install ESP-IDF 5.4 or newer. ESP-IDF 5.5/6.x is preferred.

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

On the Freenove 16 MB board, select the UART/download COM port for flashing. Keep the native USB port free for host mode.

## BLE

Advertised name:

`PocketCHIRP Field Programmer`

Service:

`8f6a2c50-3d47-4b72-9a31-50ce6b7d1000`

Characteristics:

- DATA_TX: `8f6a2c51-3d47-4b72-9a31-50ce6b7d1000` — phone writes radio bytes
- DATA_RX: `8f6a2c52-3d47-4b72-9a31-50ce6b7d1000` — notifications containing bytes from radio
- CONTROL: `8f6a2c53-3d47-4b72-9a31-50ce6b7d1000` — serial setup/status/session control

See `PROTOCOL.md`.

## First test

1. Flash the S3 and monitor the UART log.
2. Attach a known CH340/CP210x/FTDI programming cable to the native OTG port.
3. You should see `USB serial cable connected; backend auto-selected`.
4. Scan with nRF Connect or PocketCHIRP. `PocketCHIRP Field Programmer` should appear.
5. Connect and discover the custom service.
6. PocketCHIRP's Android transport adapter is the next app-side piece: it maps its existing `RadioTransport` methods to CONTROL/DATA_TX/DATA_RX.

## Production Rev F note

This project intentionally contains no Rev B board-power GPIO assumptions. The Freenove dev board powers the host setup externally during development. For the Rev F PCB, add the exact Rev F VBUS/boost/fault GPIO layer once the current Rev F GPIO map is supplied/available; the BLE and VCP transport layers remain unchanged.

ESP-IDF 6.1 compatibility update: zero-initialize expanded USB host and NimBLE GATT structs to build cleanly with -Werror.

## v0.1.6 cable compatibility

- Adds WCH CH343 `1A86:55D3` to the existing CH34x VCP matcher.
- Adds Prolific `067B:2303` legacy initialization plus standard CDC line control.
- Adds Prolific `067B:23A3` using standard CDC line control.
- Existing CH340/CH341, CP210x, FTDI and generic CDC paths are preserved.
- The CH343 path is the immediate test target for the 8-in-1 cable.


## v0.2.4 Field Programmer recipe teaching

PocketCHIRP can now teach the accessory both READ and WRITE transaction recipes
when it is used as the active BLE-to-USB transport.

- GPIO4: READ/STORE. With a verified read recipe and USB cable present, replays
  the learned read transaction and captures the radio response stream.
- GPIO5: WRITE. Replays only a verified write recipe and checks recorded radio
  replies exactly.
- Serial line configuration (baud/framing and DTR/RTS) is recorded as part of
  both recipes.
- The staged CHIRP image is never overwritten by a standalone read unless the
  taught radio's complete RX stream was byte-for-byte identical to that image.
  Framed/checksummed drivers keep the existing image and preserve the raw capture
  for safety rather than pretending a generic reconstruction is possible.


## v0.2.5 automatic CHIRP raw-image mapping

READ teaching is now driver-agnostic for clone protocols which place the CHIRP
raw mmap bytes unchanged somewhere in their received byte stream.

PocketCHIRP supplies the raw mmap length along with the full .img. At
RECORD_READ_COMMIT the Field Programmer:

1. concatenates the actual learned RX transcript,
2. locates every raw mmap byte in order while skipping framing/ACK/checksum bytes,
3. writes a compact `read.map`,
4. reconstructs the taught raw mmap from that map and requires a byte-for-byte
   self-check before enabling automatic reconstruction.

A later GPIO4 standalone READ uses the same map against the fresh RX transcript,
updates only the raw mmap portion of `image.bin`, preserves the CHIRP metadata
tail, recalculates the full image CRC, and leaves the image untouched if any
mapping/length/metadata guard fails.

Transformed/encrypted protocols fail closed: recipe replay/capture can still
work, but the firmware does not claim it can rebuild the CHIRP image.

WRITE remains deliberately literal/content-bound in v0.2.5. Dynamic WRITE
requires symbolic TX mapping plus checksum regeneration and is not enabled by
this read-mapping change.


## v0.2.6 dynamic standalone WRITE

A successful PocketCHIRP WRITE now teaches a symbolic write map in addition to
the timing/response recipe. The firmware finds unchanged CHIRP raw-mmap spans
inside host->radio packets, records their packet/image offsets, and infers only
repeated tail checksums from a conservative supported set:

- 8-bit additive sum
- 8-bit two's-complement additive sum
- 8-bit XOR
- CRC-16/CCITT-FALSE
- CRC-16/XMODEM
- CRC-16/MODBUS

The map is accepted only after rebuilding every taught TX event from the staged
image and requiring an exact byte-for-byte match with the successful PocketCHIRP
write. Drivers which transform/encrypt image bytes, or whose required checksum
cannot be inferred safely, fail closed and do not enable GPIO5.

GPIO5 now applies the proven image substitutions to the *current* stored image
(the image most recently staged by PocketCHIRP or reconstructed by GPIO4), then
regenerates inferred checksums before transmitting. Recorded radio responses are
still validated exactly.

READ and WRITE recipes are format-bound once their proven maps exist, allowing a
fresh GPIO4 image to be used by GPIO5 without tying either operation to the old
image CRC.


## v0.2.7 WRITE coverage safety gate

Dynamic GPIO5 write maps now receive an additional teach-time coverage proof.
The compiler measures how much of every image-bearing host->radio packet is
actually explained by raw CHIRP mmap substitutions and recognized checksum
fields.

A write map is rejected unless:

- at least 60% of transmitted non-checksum bytes across image-bearing packets
  are proven raw-image substitutions;
- no more than 10% of image-bearing packets are individually weak (less than
  25% mapped);
- when checksum inference is in use, the inferred checksum family covers at
  least 75% of image-bearing packets.

This deliberately rejects apparent maps created from coincidental byte matches
inside transformed/encoded protocols. When rejected, the firmware removes the
dynamic write map and the WRITE teaching commit fails closed, leaving GPIO5
disabled rather than replaying stale literal image data.


## v0.2.8 monotonic/unique WRITE mapping

WRITE teaching now chooses the longest raw-image run in each outbound packet while
requiring image offsets to move strictly forward and never overlap. This prevents
repeated blank/00/FF sequences from mapping many packets back onto the same small
portion of the CHIRP image. A new unique-ratio safety gate requires at least 90% of
all mapped packet bytes to resolve to unique raw-image bytes. Existing packet
coverage, weak-packet, checksum coverage, exact taught-write reconstruction, and
fail-closed behavior remain in place.


## v0.2.9 WRITE compiler watchdog fix

v0.2.8's monotonic WRITE mapper could spend too long walking repeated 8-byte
00/FF/blank-memory matches while RECORD_WRITE_COMMIT was executing in the
NimBLE GATT host callback.  That could starve IDLE0 and trigger the ESP-IDF task
watchdog even though the radio write itself had already completed.

v0.2.9 preserves the v0.2.8 monotonic/non-overlapping safety model but:

- caps duplicate candidate inspection at 8 offsets per packet position instead
  of 256;
- stops duplicate searching when a candidate consumes the rest of the packet;
- yields one RTOS tick after each recorded host->radio TX event while compiling,
  allowing IDLE0/watchdog service to run;
- logs WRITE compiler elapsed time as `compileMs=`.

The GATT command remains synchronous, so no Android/control-protocol change is
required.  GPIO5 remains disabled unless all existing WRITE map/coverage/checksum
safety gates pass.
