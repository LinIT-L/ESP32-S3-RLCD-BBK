/**
 * @file os_fs.h
 * @brief TF 卡文件访问统一入口（rank 0）：卡仲裁 + 整文件读写 + 落盘原子替换
 *
 * 为什么需要它（2026-11-29 架构审计 P0-4）：
 *   `drivers/sd_scan` 提供了 `sd_arb_*` 状态机（本机 / 交卡给 USB MSC / 收回），
 *   并明确警告："某个模块手里攥着 FILE* 跨过交卡点，之后 fclose/fread ⇒ 悬垂指针 UAF"。
 *   但全仓只有 6 个文件真的调用 `sd_arb_enter()`，而读写最重的模块
 *   （book_reader、Lua fs/img/pkg、各模拟器、收藏夹/白板）全是裸 `fopen`。
 *   ⇒ 保护覆盖的恰好是不怎么碰卡的模块。
 *
 *   本模块把"拿卡 → 做完整一次逻辑访问 → 还卡"收敛成一个入口，并复用
 *   `libs/osutil/os_file` 的"可恢复替换"语义（写 .tmp → 校验长度 → 旧档挪 .old →
 *   换名 → 成功后删 .old），避免各模块再手写一遍 .tmp/.old 逻辑。
 *
 * 注入（关键设计）：
 *   libs 是 rank 0，不能依赖 drivers/sd_scan。所以由 sd_scan 反向注入：
 *   `sd_arb_set_state()` 里调 `os_fs_set_gate(sd_arb_enter, sd_arb_leave, NULL)`。
 *   没有注入时（主机测试 / 极早期启动）所有函数退化为"无闸直通"，行为与裸 fopen 一致，
 *   迁移期不会因为"没人注入"就直接不能读写；但设备上这种情况只该出现在闸门注入之前，
 *   os_fs.c 会**报一次警告**，不让架构约束被静默绕过。
 *
 * 使用约束：
 *   · 一次**有界**的逻辑访问用 os_fs_enter_path()/os_fs_leave_path() 包住（微秒级计数，
 *     可在渲染循环调用）；
 *   · 需要跨用户交互长时间持有 FILE* 的（阅读器正文、模拟器 ROM）**不在本层解决** ——
 *     那类要么整包读入内存（推荐），要么在交卡前显式关闭。见 docs/系统开发.md。
 *
 * 路径范围（重要）：
 *   只有 "/sdcard" 前缀下的路径归 TF 卡。SPIFFS 卷（"apps"）、littlefs 卷与 SDMMC 无关，
 *   本模块对它们**不过闸门**（否则卡不在手上时会连这些卷一起读失败）。
 *   所有入口（读 / 写 / mkdirs / exists / size / enter_path）都按路径自动判断。
 */
#ifndef LIN_TOS_OS_FS_H
#define LIN_TOS_OS_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 卡仲裁闸门（由 sd_scan 注入） ---------------- */

typedef bool (*os_fs_gate_fn)(void *ctx);   /* true = 拿到卡 */
typedef void (*os_fs_ungate_fn)(void *ctx);

void os_fs_set_gate(os_fs_gate_fn enter, os_fs_ungate_fn leave, void *ctx);

/* 改 TF 卡挂载前缀（默认 "/sdcard"）。挂载点若被改到别处，由 sd_scan 同步一次。 */
void os_fs_set_sd_prefix(const char *prefix);

/* 声明"我要访问 path": 只有 "/sdcard" 下的路径才会去要卡; SPIFFS("apps")/littlefs
 * 等与 SDMMC 无关的卷直接放行（否则卡交给电脑时连设置文件都读不了）。
 * 返回 false = 当前没有卡（交卡中/未挂载）—— 调用方按"无卡"处理, ⛔ 不要忙等重试。
 * 可嵌套（计数在闸门实现侧: sd_arb 的 inflight），但**必须成对**调用；
 * 非卡路径时 leave 是空操作（与 enter 对称，不需要调用方自己判卷）。 */
bool os_fs_enter_path(const char *path);
void os_fs_leave_path(const char *path);

/* ---------------- 有界整文件操作（内部自动 enter/leave） ---------------- */

/* 读整个文件到 buf（最多 cap 字节，含结尾 0）。
 * 返回实际字节数；-1 = 打不开/无卡；-2 = 文件比 cap 大。 */
int os_fs_read_text(const char *path, char *buf, size_t cap);

/* 读整个二进制文件到 out（*len 入参是容量，返回实际长度）。返回 0 成功。 */
int os_fs_read_all(const char *path, void *out, size_t *len);

/* 读整个文件到新分配的缓冲（优先 PSRAM）；调用方 free()。返回 0 成功。 */
int os_fs_read_alloc(const char *path, void **out, size_t *len, size_t max_len);

/* 写整个文件（hdr 可 NULL），内部走 os_file_write_atomic：
 * 掉电最坏只留 .tmp / .old，正式文件要么旧要么新，不会半截。返回 0 成功。 */
int os_fs_write_atomic(const char *path, const void *hdr, size_t hdr_len,
                       const void *body, size_t body_len);

/* 启动/加载前调用：把掉电留下的 .old 复位（薄转发 os_file_recover_auto）。 */
int os_fs_recover(const char *path);

/* ---------------- 元信息 ---------------- */

bool   os_fs_exists(const char *path);
size_t os_fs_size(const char *path);       /* 失败返回 0 */

/* ---------------- 目录与路径（全仓唯一实现） ----------------
 * 原来 "逐级建目录" 在 am_asset.c / am_lpkg.c / lua_sandbox.c / luat_lib_fs.c
 * 各写了一遍（末尾要不要建、返回什么各不相同），"取父目录" 在 am_asset.c 与
 * am_asset_multi.c 各写一遍。统一到这里：改一处即全仓生效，且自动过卡闸门。 */

/* 逐级创建目录（末段也建）。true = 调用返回时末级目录存在。 */
bool os_fs_mkdirs(const char *path);

/* 取父目录（最后一个 '/' 之前的部分，不含尾斜杠）。无 '/' ⇒ 输出空串。
 * cap 不足时按 cap-1 截断并保证有 0 结尾。返回 out（便于链式嵌入）。 */
char *os_fs_parent(const char *path, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* LIN_TOS_OS_FS_H */
