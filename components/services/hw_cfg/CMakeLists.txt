idf_component_register(
    SRCS "hw_cfg.c"
    INCLUDE_DIRS "include"
    # ★ 2026-11-29: I2C 探测统一走 drivers/bus_i2c（全机唯一允许临时建总线的地方）；
    #   NVS 走 svc_cfg（多键事务），底层是 libs/nv。
    PRIV_REQUIRES board_pins svc_cfg
    REQUIRES
        driver esp_driver_i2c esp_driver_gpio bus_i2c
    )
