idf_component_register(
    SRCS "usb_bt.c" "usb_bt_bth.c"
    INCLUDE_DIRS "include"
    REQUIRES
        tinyusb
    PRIV_REQUIRES esp_tinyusb bt

        bt_ctl nv usb_hid)