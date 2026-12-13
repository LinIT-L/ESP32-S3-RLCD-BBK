# AGENTS.md（仓库根入口 · 给 AI 用）

LinTOS：ESP32-S3 + ST7305 400×300 单色屏掌机固件，一套固件跑四块板。

**规则权威 = [docs/AGENTS.md](docs/AGENTS.md)**（红线 / 真相源 / 授权 / 交付）。本文件只做入口，不复制规则。

## 开工三步

1. [docs/AGENTS.md](docs/AGENTS.md) —— 怎么做（纪律、红线、授权边界）
2. [docs/开发总索引.md](docs/开发总索引.md) —— 这个任务该读哪些文档
3. [docs/综合手册.md](docs/综合手册.md) —— 构建/烧录/按症状查（§1、§2）

## 构建 · 烧录

```bash
PYTHONPATH= ./tools/build.sh          # 编译 + 生成整片镜像 dist/merged_16mb.bin
bash tools/flash_safe.sh [port]       # 日常：只写 factory + apps，保留 nvs
bash tools/merge_flash.sh             # 出整片镜像；换板/清过卡时烧 0x0
```

- 环境：ESP-IDF 6.0.3 + 工具链 esp-15.2.0；`IDF_PATH` / `IDF_PYTHON_ENV_PATH` / `TOOLCHAIN_BIN_DIR` 可覆盖默认路径。
- 构建坑与症状对照：[docs/综合手册.md](docs/综合手册.md) §1（构建烧录）、§2（按症状查）。

## 硬约束摘要（完整版见 docs/AGENTS.md §4）

- 版本只认 `components/system/os/include/lintos_version.h`；引脚只认 `board_pins.c`；分区只认 `tools/partitions.csv`。
- 关机唯一实现 `power_mgr_off()`；⛔ 别处不许调 `esp_deep_sleep_start()`。
- 有 LTC2954 的板固定硬件断电，没有的固定深睡（板型判定只在 `power_mgr_off()` 内）。
- 弹窗一律 `os_dialog`；四块板 UI 完全一致，板型差异只允许出现在驱动与功能可用性。
- 烧录只写 factory + apps（不碰 nvs）；开串口必须 `dtr=True, rts=True`。
- 编译 / 测试 / 烧录 / commit / 发布：**逐次授权**（docs/AGENTS.md §6）。
