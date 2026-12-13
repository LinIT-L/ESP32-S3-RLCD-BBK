# osutil — 最底层基础工具 (rank 0: drivers/libs/ui/services/system/engines/apps 都可依赖)
#
# 现有内容:
#   include/os_time.h  lintos_now_ms() —— 毫秒时间戳 (原 6 处 static now_ms 的合并)
#   include/os_file.h  文件整体替换 / 掉电恢复 (FatFs 的 f_rename 不覆盖已存在目标,
#                      "先删再 rename" 在两步之间掉电会丢档 —— 顺序收敛成一份)
#   include/os_fs.h    TF 卡访问统一入口 (卡仲裁闸门 + 有界整文件读写)。
#                      闸门由 drivers/sd_scan 运行时注入, 见 os_fs.h 抬头说明。
#
# 约定: 只放"与业务无关、与硬件无关"的纯工具。任何带状态或依赖外设的东西不要放这里。
#   ⚠ os_file.c 只用 libc, 不 include ESP-IDF ⇒ 主机测试可直接编译 (见 tests/)。
#   ⚠ os_fs.c 用 esp_heap_caps/esp_log (PSRAM 分配与告警), 不参与主机测试。
idf_component_register(
    SRCS "os_file.c" "os_fs.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer heap log
)
