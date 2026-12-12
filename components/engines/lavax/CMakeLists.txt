# lavax — 文曲星 LavaX 虚拟机.
#
# ★ 2026-12-12 引擎替换 (linit 授权): 用 EmberOS 的 LavaVM MIT 核心
#   (lava/, 纯 C++11 平台无关 VM) 替换 2015 老 lavaxvm.
#   - 字体 100% 用 LinTOS 系统字库 (fonts 组件), 不引入 EmberOS 2.7MB 字库;
#   - 老源码 core/source/ 与 lavax_emu.c 完整保留在磁盘, 不编译;
#     回滚: 把下面 SRCS 换回注释中的老清单即可, 无需动上层任何代码.
idf_component_register(
    LDFRAGMENTS "linker.lf"
    SRCS
        "lavax_emu_new.cpp"
        "lavax_hal.cpp"
        "lavax_vfs.cpp"
        "lava/lava_vm.cpp"
        "lava/gb2312.cpp"
        # 回滚用老清单 (取消注释并注释掉上面 5 行):
        # "lavax_emu.c"
        # "core/source/lava.c" "core/source/file.c" "core/source/gmode16.c"
        # "core/source/hardware.c" "core/source/lcd.c" "core/source/main.c"
        # "core/source/myctype.c" "core/source/pinyin.c" "core/source/py2gb.c"
        # "core/source/platform.c" "core/source/lavax_platform_api.c"
    INCLUDE_DIRS
        "."
        "lava"
        "core/source"
        "core/include"
        "${CMAKE_SOURCE_DIR}/components/drivers/st7305"
        "${CMAKE_SOURCE_DIR}/components/system/input"
        "${CMAKE_SOURCE_DIR}/components/ui/virtual_keys"
        "${CMAKE_SOURCE_DIR}/components/ui/fonts"
    PRIV_REQUIRES cheater fonts input vid_tune virtual_keys
    REQUIRES
        "st7305"
        "fatfs"
    )

# LavaVM 是 C++11; 保留 -O2. 老引擎的宽松告警开关对新核心不再需要.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -O2
)
