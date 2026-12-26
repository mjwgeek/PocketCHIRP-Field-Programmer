# PocketCHIRP Field Programmer

ESP32-S3 firmware for a Bluetooth Low Energy (BLE) to USB-host radio programming bridge, with experimental standalone READ/STORE and WRITE support.

**Current source: v0.2.10 · BLE protocol: v4 · Hardware: Freenove ESP32-S3-WROOM N16R8 (16 MB flash, 8 MB PSRAM)**

```text
PocketCHIRP (phone)  <--- BLE --->  ESP32-S3 Field Programmer
                                          |
                                       USB host
                                          |
                                  USB programming cable
                                          |
                                        Radio
```

The Field Programmer is an accessory, not the Android application or the CHIRP Engine. It does not run CHIRP drivers. PocketCHIRP runs the radio-specific driver and controls the bridge's baud rate, framing, modem lines and byte transport.

## Features

- Native PocketCHIRP BLE service with DATA_TX, DATA_RX, CONTROL and FILE characteristics.
- Additional FF00/FF01/FF02 and FFE0/FFE1 BLE-UART compatibility profiles (9600 8N1 when auto-opening a session).
- USB host support for CH340/CH341, CH343, CP210x, FTDI, CDC ACM and selected Prolific PL2303 family adapters. Cable/chipset and radio compatibility can vary.
- Local SPIFFS storage for a staged radio image and learned transaction recipes; verified dynamic READ/WRITE mapping for compatible clone protocols.
- A/B firmware update slots with CRC/length validation and ESP-IDF rollback.
- Active-low hardware controls: GPIO4 READ/STORE and GPIO5 WRITE.

### What's new in v0.2.10

- Hardware switches start disarmed; they must be released (HIGH) for at least 500 ms before arming.
- A fresh HIGH-to-LOW transition must remain LOW for 150 ms to trigger a one-shot action.
- An input held LOW during boot or USB attachment does not trigger an operation. Cable attach/detach disarms both controls; both LOW simultaneously locks out both operations.
- Retains v0.2.9's watchdog mitigation during WRITE recipe compilation and the existing mapping/checksum coverage gates.

See [development history](docs/CHANGELOG.md) for earlier versions. v0.2.10 is a source update; the previously built v0.2.9 firmware image does not contain these switch changes.

## Hardware and connections

### Choosing the correct ESP32-S3 board

The reference hardware is the **Freenove ESP32-S3-WROOM N16R8** (16 MB flash, 8 MB PSRAM). Equivalent boards must meet all of these requirements:

- ESP32-S3-N16R8 module, not a standard ESP32, ESP32-C3 or a smaller flash variant.
- **Two USB-C ports:** a UART/download port (often marked COM or UART) and a native USB port (often marked USB or OTG).
- Native USB OTG **host** operation with a suitable 5 V VBUS supply for the radio programming cable. Two USB-C connectors alone do not guarantee host support.

#### USB_OTG solder jumper

![Front and back of ESP32-S3-N16R8 dual USB-C development board, showing the COM and USB ports and the rear USB_OTG solder pads](docs/images/esp32-s3-n16r8-dual-usb-c.webp)

*Example board (front on left, back on right). The rear view shows the COM and USB port labels at the bottom and the two USB_OTG solder pads just above the USB connector. This is an example board layout, not a guarantee that every ESP32-S3-N16R8 board is wired identically.*

Many inexpensive dual-USB-C ESP32-S3 boards have two exposed solder pads marked `USB_OTG` on the back, near the native USB connector. Some boards ship with OTG host power already enabled; others require these pads to be bridged with solder.

1. Check the exact board's documentation and verify that the jumper is intended to enable USB host VBUS.
2. Disconnect all USB cables, batteries and other power before soldering.
3. If required by that board, bridge only the two designated USB_OTG pads with a small amount of solder. Do not bridge unrelated pads or bypass protection circuitry.
4. Inspect for shorts and verify the native USB port provides the correct host VBUS before attaching a radio cable. Do not connect the native port to a computer while it is sourcing host power.

Use the COM/UART USB-C port for flashing and logs, and the USB/OTG USB-C port with a host adapter for the radio programming cable. If the board cannot safely supply host VBUS, use a properly isolated external host power arrangement as described below. Board revisions vary; do not assume every jumper has the same electrical function.

### Wiring and connections

| ESP32-S3 / supply | Connection |
| --- | --- |
| UART/download USB | Computer for firmware flashing and logs |
| Native USB OTG GPIO19 | USB D− |
| Native USB OTG GPIO20 | USB D+ |
| GPIO4 | READ/STORE switch to GND (internal pull-up) |
| GPIO5 | WRITE switch to GND (internal pull-up) |
| 5 V supply | USB-A radio-cable VBUS, using a suitably protected source |
| GND | Common ground |

Attach the programming cable through an appropriate USB-C OTG host adapter, or use the prototype USB-A breakout. The board SKU and host VBUS power arrangement matter.

The original [prototype wiring guide (PDF)](docs/PocketCHIRP_Field_Programmer_Prototype_Wiring_Guide.pdf) is for the low-profile v8 enclosure, not a production PCB schematic. Do not connect 5 V to 3V3, backfeed a computer USB port, tie two independent 5 V supplies together without proper power-path isolation, or charge an unprotected/mismatched battery. Consult the individual board and charger/boost module documentation before wiring.

The firmware does not implement production Rev F power/fault GPIO control.

## Build and flash

This is an ESP-IDF C/C++ project, not an Arduino sketch. The source originated from an ESP-IDF 6.1 development environment; use ESP-IDF 6.1 as the initial build target. Component-manager dependencies are declared in `main/idf_component.yml` and the local component manifests. Older ESP-IDF versions have not been revalidated for this publication.

Open an ESP-IDF terminal (ESP-IDF PowerShell on Windows) in this directory:

```sh
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

Replace `COMx` with the UART/download COM port, or a device such as `/dev/ttyUSB0` on Linux. Leave the native USB port available for USB host operation.

The application binary is `build/pocketchirp_field_programmer.bin`. Use the full `idf.py flash` command for initial installation: the bootloader, partition table, OTA metadata and application must be flashed at their correct addresses. Do not flash a raw application binary at address zero. To create a merged initial-install image after building, use `idf.py merge-bin` and follow its reported output and flash address.

The included partition layout targets 16 MB flash and contains two 7 MiB app slots and a 1.875 MiB SPIFFS storage partition. Erase-flash wipes stored images, recipes and configuration; back up any important radio data before using it.

## First use

1. Keep both hardware switches released. Flash the firmware and observe the UART log; it should identify Field Programmer v0.2.10.
2. Plug a known compatible USB programming cable into the native USB host port.
3. In PocketCHIRP, select the Field Programmer BLE transport. Its advertised name is `PocketCHIRP Field Programmer`.
4. Select the correct radio model and perform READ first. Save a backup on the phone before any WRITE.
5. Teach the accessory compatible READ and WRITE recipes using a successful PocketCHIRP operation before attempting standalone use. Do not assume every radio or driver supports recipe mapping.
6. With both switches released for at least 500 ms after USB attachment, use GPIO4 for a learned READ/STORE or GPIO5 for the guarded learned WRITE. Use the same supported radio/model and verify the resulting radio configuration.

The stored image alone is insufficient to synthesize a radio protocol. The firmware enables dynamic WRITE only when a taught successful transaction can be reconstructed and its safety checks pass. Encoded or transformed clone protocols may not qualify. A learned read can preserve a raw capture without claiming it has reconstructed an image. Do not treat those limitations as radio compatibility guarantees.

## Documentation and source

- [BLE protocol and command framing](PROTOCOL.md)
- [USB serial cable backends and compatibility](USB_VCP_COMPAT.md)
- [Prototype wiring guide](docs/PocketCHIRP_Field_Programmer_Prototype_Wiring_Guide.pdf)
- [Development history](docs/CHANGELOG.md)
- [Windows quick start](FLASH_WINDOWS.txt)
- [Security and testing limitations](docs/SECURITY-AND-TESTING.md)
- [Third-party notices](THIRD_PARTY_NOTICES.md)

## License

PocketCHIRP Field Programmer firmware is published under the [Apache License 2.0](LICENSE). Third-party components retain their own notices and licenses. See [third-party notices](THIRD_PARTY_NOTICES.md).

## Project links

- [PocketCHIRP website](https://pocketchirp.com)
- [Optional support on Ko-fi](https://ko-fi.com/mjwgeek)

73 de WG5EEK
