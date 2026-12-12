# bt_ctl — 蓝牙子系统独立组件 (从 menu 拆出).
# 提供 BLE 扫描/HID 设备管理/按键映射/连接管理; 供 menu_system 与 os(gamepad) 共用.
# 依赖: 官方 esp_hid(Bluedroid BLE HID Host) + bt + nv(NVS 出口).
idf_component_register(
    LDFRAGMENTS "linker.lf"
    SRCS "bt_core.c" "bt_manager.c" "bt_map.c" "bt_kbd.c" "bt_hid_desc.c" "esp_hid_gap.c"
         "bt_gtouch.c" "bt_gtouch_proto.c" "bt_gtouch_tab.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES nv
    REQUIRES
        bt esp_hid esp_system esp_timer
    )

# 显式公开 include: 依赖本组件的组件 (menu/os) 需经此看到 bt_manager.h 等.
target_include_directories(${COMPONENT_LIB} PUBLIC "${COMPONENT_DIR}/include")

if(CONFIG_BT_ENABLED)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CONFIG_BT_ENABLED=1)
endif()
