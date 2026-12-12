# components/svc_rtc — 外挂 RTC（DS3231MZ+）读写 + 自动校时
#
# ★ 2026-11-29: 不再直接依赖 touch_panel 猜"总线是否被重建" —— 改用 drivers/bus_i2c
#   的端口代次（bus_i2c_port_gen）。总线由 touch_panel / 音频 codec 建立并登记，
#   本模块只消费登记表。
idf_component_register(
    SRCS "svc_rtc.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES hw_cfg svc_time
    REQUIRES
        esp_driver_i2c freertos esp_timer bus_i2c
    )
