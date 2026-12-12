/**
 * @file nv.h
 * @brief NVS 最底层封装（rank 0，drivers/libs 可直接用）+ 多键事务
 *
 * 为什么需要这一层（而不是直接用 svc_cfg / 裸 nvs_*）：
 *   `svc_cfg` 属 **services 层（rank 2）**，而 drivers 层（rank 0）
 *   依赖它是反向依赖（`tools/check_deps.py` 会判错）。结果是
 *   `board_battery` / `touch_panel` / `espsdr` 只能各写一套 `nvs_open/set/commit/close`，
 *   既重复、又拿不到事务合并、也没有统一的命名空间登记。见
 *   `docs/架构优化审计报告` P0-5。
 *
 *   ⇒ 把"只做 NVS、不含业务语义"的那一层下沉到 `libs/nv`：
 *       drivers ──> nv (rank 0)
 *       services ─> nv (rank 0)，需要"带命名空间语义的事务"时再叠 svc_cfg
 *
 *   ★ 2026-11-29 收尾：原来的 `services/svc_nvs`（25 个 `svc_nvs_*` 别名）已整体
 *     迁到本头，全仓只有 **一个** NVS 出口 —— 不再有"旧名/新名两套入口"。
 *
 * 分层约束：
 *   · 本文件只暴露 NVS 原语 + 事务，**不持有任何键名/默认值/数据格式**；
 *   · 命名空间的归属仍由各模块自己维护（见 docs/系统开发.md "NVS 命名空间登记"）；
 *   · 任何层都不要再直接调 `nvs_*`（`tools/check_deps.py` 有裸调用清单守卫）。
 *
 * 事务（多键一次 commit）：
 *     nv_txn_t t;
 *     if (nv_txn_begin(&t, "os_hw") != ESP_OK) return;
 *     nv_txn_put_u8(&t, "det_mask", det);
 *     nv_txn_put_u8(&t, "en_mask",  en);
 *     nv_txn_commit(&t);                 // 一次 commit + close
 *
 *   begin 成功之后**必须** commit（写成功与否都要），由 commit 统一 close；
 *   某个 put 失败不会提前中断，错误记在 txn 里由 commit 一并返回，
 *   这样调用点不会出现"写一半就 return、句柄泄漏"。
 */
#ifndef LIN_TOS_LIB_NV_H
#define LIN_TOS_LIB_NV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "nvs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 分区级 ---------------- */

/* nvs_flash_init()；遇到 NO_FREE_PAGES / NEW_VERSION 时自动 erase 后重试一次
 * （这就是此前散落在 app_board / main / web_gamepad 三处的那段样板）。 */
esp_err_t nv_init(void);
esp_err_t nv_erase(void);

/* ---------------- 句柄级（与 nvs_* 一一对应） ---------------- */

esp_err_t nv_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *out);
void      nv_close(nvs_handle_t h);
esp_err_t nv_commit(nvs_handle_t h);
esp_err_t nv_erase_key(nvs_handle_t h, const char *key);
esp_err_t nv_erase_all(nvs_handle_t h);

esp_err_t nv_get_i8 (nvs_handle_t h, const char *key, int8_t   *out);
esp_err_t nv_set_i8 (nvs_handle_t h, const char *key, int8_t    v);
esp_err_t nv_get_u8 (nvs_handle_t h, const char *key, uint8_t  *out);
esp_err_t nv_set_u8 (nvs_handle_t h, const char *key, uint8_t   v);
esp_err_t nv_get_i16(nvs_handle_t h, const char *key, int16_t  *out);
esp_err_t nv_set_i16(nvs_handle_t h, const char *key, int16_t   v);
esp_err_t nv_get_u16(nvs_handle_t h, const char *key, uint16_t *out);
esp_err_t nv_set_u16(nvs_handle_t h, const char *key, uint16_t  v);
esp_err_t nv_get_i32(nvs_handle_t h, const char *key, int32_t  *out);
esp_err_t nv_set_i32(nvs_handle_t h, const char *key, int32_t   v);
esp_err_t nv_get_u32(nvs_handle_t h, const char *key, uint32_t *out);
esp_err_t nv_set_u32(nvs_handle_t h, const char *key, uint32_t  v);
esp_err_t nv_get_i64(nvs_handle_t h, const char *key, int64_t  *out);
esp_err_t nv_set_i64(nvs_handle_t h, const char *key, int64_t   v);
esp_err_t nv_get_u64(nvs_handle_t h, const char *key, uint64_t *out);
esp_err_t nv_set_u64(nvs_handle_t h, const char *key, uint64_t  v);
esp_err_t nv_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);
esp_err_t nv_set_str(nvs_handle_t h, const char *key, const char *v);
esp_err_t nv_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len);
esp_err_t nv_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len);

/* ---------------- 命名空间遍历（默认分区） ----------------
 * 只有"把整个命名空间搬走"这类工具需要（现在只有 svc_backup 的 NVS 导出）。
 * 包一层是为了让上层不再出现裸 nvs_entry_*：分区名恒为 NVS_DEFAULT_PART_NAME，
 * 调用方不需要、也不应该自己决定。用法与 IDF 原接口一致：
 *     nvs_iterator_t it;
 *     if (nv_entry_find(ns, NVS_TYPE_ANY, &it) == ESP_OK) {
 *         for (;;) { nvs_entry_info_t info; nv_entry_info(it, &info); ...;
 *                    if (nv_entry_next(&it) != ESP_OK) break; }
 *         nv_release_iterator(it);
 *     } */
esp_err_t nv_entry_find(const char *ns, nvs_type_t type, nvs_iterator_t *out);
esp_err_t nv_entry_next(nvs_iterator_t *it);
esp_err_t nv_entry_info(nvs_iterator_t it, nvs_entry_info_t *out);
void      nv_release_iterator(nvs_iterator_t it);

/* ---------------- 单键快捷（open → 操作 → commit → close，一次事务） ----------------
 * 这是全仓最常用的形态：一个键一次落盘。需要多键合并时用下面的 txn。
 * 写接口返回 esp_err_t（失败可上报）；读接口失败时返回 dflt。 */
esp_err_t nv_set_u8_ns (const char *ns, const char *key, uint8_t v);
esp_err_t nv_set_u32_ns(const char *ns, const char *key, uint32_t v);
esp_err_t nv_set_i32_ns(const char *ns, const char *key, int32_t v);
esp_err_t nv_set_blob_ns(const char *ns, const char *key, const void *v, size_t n);
esp_err_t nv_set_str_ns(const char *ns, const char *key, const char *v);
esp_err_t nv_erase_ns  (const char *ns, const char *key);

uint8_t  nv_get_u8_ns (const char *ns, const char *key, uint8_t dflt);
uint32_t nv_get_u32_ns(const char *ns, const char *key, uint32_t dflt);
int32_t  nv_get_i32_ns(const char *ns, const char *key, int32_t dflt);

/* 需要区分"键不存在"与"值就是 0"时用它（返回 false = 不存在/读失败，out 不动）。 */
bool     nv_try_get_u8_ns(const char *ns, const char *key, uint8_t *out);

/* ---------------- 多键事务 ---------------- */

typedef struct {
    nvs_handle_t h;
    bool         open;      /* begin 成功 ⇒ 句柄有效 */
    esp_err_t    first_err; /* 首个错误，commit 时一并返回 */
} nv_txn_t;

esp_err_t nv_txn_begin(nv_txn_t *t, const char *ns);
esp_err_t nv_txn_put_u8(nv_txn_t *t, const char *key, uint8_t v);
esp_err_t nv_txn_put_u32(nv_txn_t *t, const char *key, uint32_t v);
esp_err_t nv_txn_put_i32(nv_txn_t *t, const char *key, int32_t v);
esp_err_t nv_txn_put_blob(nv_txn_t *t, const char *key, const void *v, size_t n);
esp_err_t nv_txn_put_str(nv_txn_t *t, const char *key, const char *v);
esp_err_t nv_txn_erase(nv_txn_t *t, const char *key);
/* 事务内读（复用已打开的句柄；读失败返回 false，out 不动） */
bool      nv_txn_get_u8(nv_txn_t *t, const char *key, uint8_t *out);
bool      nv_txn_get_u32(nv_txn_t *t, const char *key, uint32_t *out);
/* 一次 commit + close。返回首个错误（put 失败 或 commit 失败）。 */
esp_err_t nv_txn_commit(nv_txn_t *t);

#ifdef __cplusplus
}
#endif

#endif /* LIN_TOS_LIB_NV_H */
