# j2me_emu — J2ME 模拟器引擎（LinTOS）

把开源 [nano_j2me](https://github.com/lucinhu/nano_j2me)（MIT）作为独立模拟器引擎接入 LinTOS，
运行经典功能机时代的 `.jar` 游戏。运行时源码在 `src/` 与 `include/`，为上游原样拷贝；
`j2me_port.c` / `j2me_emu.c` / `j2me_internal.h` 是 LinTOS 适配层。

## 许可

- 运行时：MIT，版权归 lucinhu 与 nano_j2me 贡献者，见 `LICENSE`。
- 第三方数据（字体 / AMR / 编解码器出处）的独立许可见 `docs/licenses/` 与根目录的
  `*LICENSES.md`、`CODEC_PROVENANCE.md`。合包并非纯 MIT，分发时须一并保留这些声明。

## 实际支持能力

- CLDC 1.1 解释器 + MIDP 2.0 LCDUI、`lcdui.game`（Canvas / GameCanvas / Sprite /
  LayerManager / TiledLayer）、RMS（RecordStore）、基础输入、`javax.microedition.media`
  音调与 PCM（经 LinTOS 音频模块）。
- 图像解码：PNG / JPEG / GIF / ZIP(DEFLATE) 均为上游内置实现。
- **未编入**：M3G(JSR184) / Mascot Micro3D / MP3 / AMR / 视频硬解码 / TTF / JIT / 网络。
  这些在 CMake 里以 `NJ_ENABLE_*=0` 关闭，编译期裁剪，不影响 2D 经典游戏。

## 文件与路径

- 游戏库：`/sdcard/roms/j2me/*.jar`（`os_pane` 双栏列表，左栏为子目录分类）。
- 存档：`/sdcard/data/saves/j2me/<游戏名>/`（每个 JAR 一个 RMS 目录，路径沙箱）。
- 导入：`os_pane` 设置项「导入JAR」→ 浏览 `/sdcard` 选 `.jar` → 复制到游戏库。
- 删除：游戏库中长按游戏 → 系统确认框。

## 设置（持久化到 NVS `j2me_emu`）

| 键 | 含义 | 默认 |
|---|---|---|
| `rot` | 画面旋转 0/90/180/270 | 90 |
| `vk` | 虚拟手柄 关/开/自动（自动=无蓝牙手柄时显示） | 开 |
| `num` | J2ME 数字键盘显示 | 开 |
| `scale` | 适应(留边)/填充(裁剪) | 适应 |

旋转在合成阶段同步处理：画布采样、输入坐标反变换均按同一 `rot` 计算，虚拟手柄沿用
LinTOS 共享模块 `virtual_keys`（命中框为屏幕绝对坐标，不随旋转改变，符合其他引擎惯例）。

## 内存与资源

- Java 堆：4 MB，经 `nj_port.alloc` 从 PSRAM 分配（16 字节对齐，内部 RAM 兜底）。
- 游戏画布：240×320 RGB565，150 KB，PSRAM 优先。
- VM 任务栈：48 KB，PSRAM 静态分配（`EXT_RAM_BSS_ATTR`）。
- 退出：投递 `NJ_EV_QUIT` → MIDlet 走 `destroyApp` 保存 → `nj_vm_destroy` 释放全部对象，
  页面 `j2me_emu_wait()` 回收画布与事件队列。

## 按键映射

LinTOS GB joypad（低有效）→ J2ME：方向上/下/左/右 → 方向键；A→5；B→左软键；
SEL→右软键；STA→CLEAR。屏幕数字键盘（1-9/0/*/#）映射到对应 `Canvas.KEY_NUM*`。

## 未验证

本移植未执行编译、烧录或真机测试（按授权边界）。上游运行时在 ESP32-S3 有官方移植与
兼容性测试记录，但本 LinTOS 集成的编译与实机行为需另行授权验证。
