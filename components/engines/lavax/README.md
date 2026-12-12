# lavax — 文曲星 LavaX 引擎（新版 LavaVM）

## 当前实现（2026-12-12 替换）

用 EmberOS 的 **LavaVM** 核心（MIT，李杰 2015 / EmberOS 2026 重写）替换 2015 老 lavaxvm。
VM 核心是纯 C++11、平台无关，显示/输入/文件全走 `lava::Hal` / `lava::FileBackend` 虚类。

- `lava/` — MIT 核心（`lava_vm.cpp/.h`、`gb2312`、`py2gb_table`），原样保留，许可见 `lava/MIT-LavaXVM.txt`
- `lavax_emu_new.cpp` — 对外 API（与 `lavax_emu.h` 完全一致），加载 .lav、驱动 VM、退出释放
- `lavax_hal.cpp` — `lava::Hal` 实现：双 1bpp 索引画布 → ST7305 400×300 1bpp，30fps 限流
- `lavax_vfs.cpp` — `lava::FileBackend`：LavaX 文件调用 → POSIX VFS（SD 卡存档）

## 字体（linit 2026-12-12 要求：只用系统字体）

⛔ 不引入 EmberOS 的 2.7MB 字库。本组件字体 100% 复用 LinTOS 现有字库：
- ASCII：`FONT8X12`（`font_ascii.c`，系统 8×16 VGA 点阵）
- 汉字：GB2312 区位码 → UTF-8 → `glyph_render()`（`font_zh.bin` / `font_zh16.bin`）
- `lava/lava_gb2uni.h` 只是约 16KB 的 GB2312→Unicode **编码转换表**，不含任何字体数据。

## 内存

- VM 数据区、双画布（最多 320×240×2）、程序字节全走 PSRAM（`LavaPsramAlloc` / `heap_caps_malloc`）。
- 内部 RAM 仅在 PSRAM 分配失败时兜底。

## 回滚

老源码 `core/source/`、`lavax_emu.c` **完整保留未删除**。回滚只需把 `CMakeLists.txt` 的
`SRCS` 从新文件列表换回注释中的老清单，上层 `page_engine.c` / `engine_manager.c` 无需改动。

## 未验证

本轮按授权只做静态移植，未编译、未烧录、未真机测试。第三方 MIT 许可见 `lava/MIT-LavaXVM.txt`。
