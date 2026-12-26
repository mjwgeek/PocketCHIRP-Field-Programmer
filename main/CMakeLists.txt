idf_component_register(
    SRCS "main.cpp" "ble_bridge.cpp" "usb_bridge.cpp" "field_programmer.cpp" "ota_update.cpp"
    INCLUDE_DIRS "."
    REQUIRES
        nvs_flash
        bt
        esp_driver_gpio
        esp_timer
        spiffs
        app_update
        usb_host_cdc_acm
        usb_host_vcp
        usb_host_cp210x_vcp
        usb_host_ftdi_vcp
        usb_host_ch34x_vcp
        usb_host_pl2303_vcp
)
