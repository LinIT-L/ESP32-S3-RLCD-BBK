#ifndef LIN_TOS_SVC_CFG_H
#define LIN_TOS_SVC_CFG_H

// svc_cfg — 配置类 NVS 读写的统一入口（单键快捷 + 多键批量）
//
// 三种用法，按场景选：
//   ① 单键读     svc_cfg_get_u32/i32/u8/blob/str   （一次只读事务，不写 flash）
//   ② 单键写     svc_cfg_set_u32/i32/u8/blob/str   （open → set → commit → close）
//   ③ 多键批量   svc_cfg_begin → svc_cfg_put_* → svc_cfg_commit
//                 ★ **同一份配置的多个键必须用这个**：一次 open、一次 commit。
//                   否则 N 个键 = N 次 flash 事务，每次 commit 都可能触发页擦除，
//                   写 flash 期间 cache 被关，界面会掉帧。
//
// ⛔ 业务代码不要自己写 nvs_open / nvs_set_* / nvs_commit —— 一律走本文件或 nv。
//    本文件只做"命名空间 + 键"级别的薄封装，**不持有任何业务语义**（键名、默认值、
//    数据格式仍由各模块自己维护，避免变成一个巨大的集中式配置模块）。
//
// ★ 2026-11-29 架构改造：底层实现下沉到 libs/nv（rank 0），本文件只保留"命名空间语义"。
//   · drivers / libs 层请直接用 nv_*（它们不能依赖 services 层的本文件）；
//   · 事务类型直接复用 nv_txn_t（字段布局一致，调用点用法不变）。

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "nv.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 单键读写 ----------------
 * set 返回 esp_err_t（失败可上报）；不需要错误的调用点照旧忽略返回值即可。 */

esp_err_t svc_cfg_set_u32(const char *ns, const char *key, uint32_t v);
uint32_t  svc_cfg_get_u32(const char *ns, const char *key, uint32_t dflt);
esp_err_t svc_cfg_set_i32(const char *ns, const char *key, int32_t v);
int32_t   svc_cfg_get_i32(const char *ns, const char *key, int32_t dflt);
esp_err_t svc_cfg_set_u8(const char *ns, const char *key, uint8_t v);
uint8_t   svc_cfg_get_u8(const char *ns, const char *key, uint8_t dflt);
/* 区分"键不存在"与"值就是 0"：返回 false = 不存在/读失败（需要迁移旧存档时用）。 */
bool      svc_cfg_try_get_u8(const char *ns, const char *key, uint8_t *out);

/* blob / str：返回 esp_err_t，便于调用方如实上报"落盘失败"。
 * get_blob / get_str 的 *len 为 in/out：入参是缓冲区容量，返回实际长度。 */
esp_err_t svc_cfg_set_blob(const char *ns, const char *key, const void *v, size_t n);
esp_err_t svc_cfg_get_blob(const char *ns, const char *key, void *out, size_t *len);
esp_err_t svc_cfg_set_str(const char *ns, const char *key, const char *v);
esp_err_t svc_cfg_get_str(const char *ns, const char *key, char *out, size_t *len);

/* 删一个键（一次事务） */
esp_err_t svc_cfg_erase(const char *ns, const char *key);

/* ---------------- 多键批量事务 ----------------
 * 用法：
 *     svc_cfg_txn_t t;
 *     if (svc_cfg_begin(&t, "pomodoro") != ESP_OK) return;   // 失败时后续 put 全部 no-op
 *     svc_cfg_put_u32(&t, "work", 25);
 *     svc_cfg_put_u32(&t, "rest", 5);
 *     if (svc_cfg_commit(&t) != ESP_OK) { ... }              // 一次 commit（内部保证 close）
 *
 * ⚠ 约定：begin **成功**之后必须调用 commit（写成功与否都要），由 commit 统一 close。
 *   begin 失败时句柄没打开，可以直接 return。
 *   某个 put 失败不会提前中断，错误码记在 txn 里由 commit 一并返回，
 *   这样调用点不会出现"写了一半就 return，句柄泄漏"的情况。
 */
typedef nv_txn_t svc_cfg_txn_t;   /* 同一个事务实现（libs/nv），不再各写一份 */

esp_err_t svc_cfg_begin(svc_cfg_txn_t *t, const char *ns);
esp_err_t svc_cfg_put_u8(svc_cfg_txn_t *t, const char *key, uint8_t v);
esp_err_t svc_cfg_put_u32(svc_cfg_txn_t *t, const char *key, uint32_t v);
esp_err_t svc_cfg_put_i32(svc_cfg_txn_t *t, const char *key, int32_t v);
esp_err_t svc_cfg_put_blob(svc_cfg_txn_t *t, const char *key, const void *v, size_t n);
esp_err_t svc_cfg_put_str(svc_cfg_txn_t *t, const char *key, const char *v);
/* 一次 commit + close。返回首个错误（put 失败 或 commit 失败）。 */
esp_err_t svc_cfg_commit(svc_cfg_txn_t *t);

#ifdef __cplusplus
}
#endif

#endif // LIN_TOS_SVC_CFG_H
