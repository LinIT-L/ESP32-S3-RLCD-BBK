idf_component_register(
    # battery_model.c: 纯 C 算法层 (滤波/曲线/稳定器/充电识别), 依赖仅 stdint, 主机可测
    SRCS "board_battery.c" "battery_model.c"
    INCLUDE_DIRS "include"
    # driver: gpio_config 读 CHRG; board_pins: 引脚唯一真相源 (.chrg)
    # 两者都只在本 .c 里用, 头文件不暴露 ⇒ PRIV_REQUIRES
    PRIV_REQUIRES driver board_pins esp_driver_gpio
    PRIV_REQUIRES
        esp_adc
        esp_timer
        log
        # esp_hw_support: esp_rtc_get_time_us() —— "最近30天电压峰值"窗口的日计时 (跨深睡)。
        # ⛔ 不依赖 usb_hid/nvs: 窗口状态放 RTC 内存 + RTC 计时, 全断电自然重来。
        esp_hw_support
        # nv: 一个月电池日档 (每天 min/max) 持久化
        # ★ 2026-11-29: NVS 原语改走 libs/nv (rank 0) —— 它就是为了让 drivers 层
        #   也能用同一套"一次 open / 多键 / 一次 commit"而生的, 不再裸调 nvs_*。
        #   ⛔ 不依赖 svc_cfg: drivers 引 services 才是反向依赖; nv 是 rank 0, 可以用。
        nv
)
