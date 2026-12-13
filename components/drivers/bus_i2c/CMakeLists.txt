# components/drivers/bus_i2c — I2C 总线登记表 / 代次 / 探测会话 (rank 0)
#
# 为什么在 drivers 而不是 services: 使用的双方里, touch_panel 与音频 codec 都是 rank 0
# 驱动, 它们不能依赖 services。放 rank 0 后 services(hw_cfg/svc_rtc) 依赖它是合法方向。
#
# ⛔ 这里只放"谁能碰总线、句柄何时失效"的记账, 不放任何芯片语义 (地址/寄存器/时序)。
idf_component_register(
    SRCS "bus_i2c.c"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_driver_i2c log
    PRIV_REQUIRES freertos
)
