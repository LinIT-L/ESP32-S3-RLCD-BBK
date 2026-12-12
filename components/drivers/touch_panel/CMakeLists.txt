idf_component_register(
    SRCS "touch_panel.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES board_pins
    # ★ 2026-11-29: NVS 走 libs/nv (rank 0)，drivers 不再裸调 nvs_*（nvs_handle_t 等类型
    #   由 nv.h 转出的 nvs.h 提供）。
    # bus_i2c: 触摸是 I2C 总线的主人，建/删总线时向 bus_i2c 登记代次与引脚。
    REQUIRES
        driver nv esp_driver_gpio esp_driver_i2c bus_i2c
    )
