# Security and testing limitations

This is prototype firmware. Only the source, build configuration and documentation are included; the radio-specific application/driver remains outside this firmware.

The current GATT characteristics permit connected clients to send serial/control/FILE data without a required authenticated BLE pairing or encrypted-write flag. OTA validates image size, CRC32 and the ESP-IDF image; CRC32 is not a cryptographic signature or a guarantee of authenticity. Do not leave an unattended powered bridge attached to a radio in an untrusted BLE environment. Disconnect/power it down when it is not in use. A future hardened release should add authenticated access and signed firmware verification, coordinated with the PocketCHIRP clients.

The source's physical-switch guards reduce unintended hardware-triggered replay; they do not authenticate commands issued over BLE and do not prove safe behavior for every radio. Test with the exact target model and firmware version, maintain backups, and verify READ and WRITE before relying on standalone mode.

## Publication checks

- v0.2.10 source was compared with the saved v0.2.9 archive. The core firmware delta is the GPIO switch safety behavior and firmware version.
- The ESP-IDF project version metadata was corrected from 0.2.8 to 0.2.10, matching the firmware banner.
- Dependency ranges are preserved rather than silently upgrading USB drivers; there was no dependency lockfile in the recovered source.
- A host-side switch regression test exercises the actual button task with mocked time, GPIO and USB state. Run `python3 tests/test_switch_safety.py` from the project root (a C++17 compiler is required). All 13 cases passed during the publication preparation. This is not a full ESP-IDF build, BLE test or physical radio test.
- A v0.2.10 factory/application binary must be produced from a successful ESP-IDF build. Do not relabel a v0.2.9 binary as v0.2.10.
