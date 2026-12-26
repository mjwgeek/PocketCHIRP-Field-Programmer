# USB VCP compatibility additions in v0.1.6

PocketCHIRP keeps Espressif's proven VCP service for routing and adds two local backend components:

1. `components/usb_host_ch34x_vcp`
   - forward-patched from Espressif's CH34x 2.2.x implementation
   - preserves CH340 7522/7523 and CH341 5523
   - adds CH343 PID 55D3 under WCH VID 1A86

2. `components/usb_host_pl2303_vcp`
   - supports Prolific VID 067B
   - classic PID 2303 uses the established vendor initialization sequence, then CDC line coding/control
   - PID 23A3 uses CDC line coding/control

The BLE protocol and PocketCHIRP app-side transport are unchanged.


## v0.1.6 correction

- CH343 VID:PID 1A86:55D3 is opened by the WCH matcher but retains the CDC-ACM line-coding/control callbacks installed by usb_host_cdc_acm. It is **not** driven with the CH340/CH341 0x9A/0xA4 register protocol.
- Primary Prolific VID 067B family IDs included: 2303, 2304, 23A3, 23B3, 23C3, 23D3, 23E3, 23F3.
- Existing CH340/CH341, CP210x, FTDI and PocketCHIRP BLE behavior are unchanged.
