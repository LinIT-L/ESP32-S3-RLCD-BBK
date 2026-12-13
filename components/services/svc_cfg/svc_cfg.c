// svc_cfg — 配置类 NVS 读写的统一入口（单键快捷 + 多键批量事务）
//
// 设计边界：
//   · 只封装"命名空间 + 键 + 一次事务"这一层，不含任何业务语义；
//   · 单键 set = open → set → commit → close；单键 get = open → get → close；
//   · 批量 = begin 一次 open，N 次 put 只产生 **一次 commit**（脏页只可能擦一次）。
//
// ★ 2026-11-29 架构改造：实现全部改走 libs/nv（rank 0），
//   · 单键写/读直接调 nv_set_*/nv_get_*（不再自己 open/close 一遍样板）；
//   · 事务直接复用 nv_txn_*（svc_cfg_txn_t 就是 nv_txn_t）。
//   ⇒ 全仓只有 libs/nv 一处真正碰 nvs_*，drivers 层也能用同一套原语。
#include <string.h>
#include "nv.h"
#include "svc_cfg.h"

/* ==================== 单键写（open → set → commit → close 已收进 nv_* ） ==================== */

esp_err_t svc_cfg_set_u32(const char *ns, const char *key, uint32_t v)
{
    return nv_set_u32_ns(ns, key, v);
}

esp_err_t svc_cfg_set_i32(const char *ns, const char *key, int32_t v)
{
    return nv_set_i32_ns(ns, key, v);
}

esp_err_t svc_cfg_set_u8(const char *ns, const char *key, uint8_t v)
{
    /* ★ 2026-12-02「无变化不写」: 先只读比对, 值相同直接返回 —— 省掉一次 NVS 事务
     *   (每次写入都可能触发页擦除)。读一次 <1ms 且不产生磨损, 比反复写划算。
     *   典型收益点: 状态栏/电池/网络状态这类"每个事件都 set 一遍"的调用。
     *   ⚠ 只在"键已存在且值相等"时跳过; 键不存在一定写, 语义不变。 */
    nvs_handle_t h;
    if (nv_open(ns, NVS_READONLY, &h) == ESP_OK) {
        uint8_t cur = 0;
        esp_err_t r = nv_get_u8(h, key, &cur);
        nv_close(h);
        if (r == ESP_OK && cur == v) return ESP_OK;
    }
    return nv_set_u8_ns(ns, key, v);
}

esp_err_t svc_cfg_set_blob(const char *ns, const char *key, const void *v, size_t n)
{
    return nv_set_blob_ns(ns, key, v, n);
}

esp_err_t svc_cfg_set_str(const char *ns, const char *key, const char *v)
{
    return nv_set_str_ns(ns, key, v);
}

esp_err_t svc_cfg_erase(const char *ns, const char *key)
{
    return nv_erase_ns(ns, key);
}

/* ==================== 单键读 ==================== */

uint32_t svc_cfg_get_u32(const char *ns, const char *key, uint32_t dflt)
{
    return nv_get_u32_ns(ns, key, dflt);
}

int32_t svc_cfg_get_i32(const char *ns, const char *key, int32_t dflt)
{
    return nv_get_i32_ns(ns, key, dflt);
}

uint8_t svc_cfg_get_u8(const char *ns, const char *key, uint8_t dflt)
{
    return nv_get_u8_ns(ns, key, dflt);
}

bool svc_cfg_try_get_u8(const char *ns, const char *key, uint8_t *out)
{
    return nv_try_get_u8_ns(ns, key, out);
}

esp_err_t svc_cfg_get_blob(const char *ns, const char *key, void *out, size_t *len)
{
    nvs_handle_t h;
    esp_err_t e = nv_open(ns, NVS_READONLY, &h);
    if (e != ESP_OK) return e;
    e = nv_get_blob(h, key, out, len);
    nv_close(h);
    return e;
}

esp_err_t svc_cfg_get_str(const char *ns, const char *key, char *out, size_t *len)
{
    nvs_handle_t h;
    esp_err_t e = nv_open(ns, NVS_READONLY, &h);
    if (e != ESP_OK) return e;
    e = nv_get_str(h, key, out, len);
    nv_close(h);
    return e;
}

/* ==================== 多键批量事务 ==================== */

esp_err_t svc_cfg_begin(svc_cfg_txn_t *t, const char *ns)
{
    esp_err_t e = nv_txn_begin(t, ns);
    /* 保留旧语义：begin 失败也把错误记进 txn，commit 时原样上抛 */
    if (e != ESP_OK && t) t->first_err = e;
    return e;
}

esp_err_t svc_cfg_put_u8(svc_cfg_txn_t *t, const char *key, uint8_t v)   { return nv_txn_put_u8(t, key, v); }
esp_err_t svc_cfg_put_u32(svc_cfg_txn_t *t, const char *key, uint32_t v) { return nv_txn_put_u32(t, key, v); }
esp_err_t svc_cfg_put_i32(svc_cfg_txn_t *t, const char *key, int32_t v)  { return nv_txn_put_i32(t, key, v); }
esp_err_t svc_cfg_put_blob(svc_cfg_txn_t *t, const char *key, const void *v, size_t n)
{
    return nv_txn_put_blob(t, key, v, n);
}
esp_err_t svc_cfg_put_str(svc_cfg_txn_t *t, const char *key, const char *v)
{
    return nv_txn_put_str(t, key, v);
}

esp_err_t svc_cfg_commit(svc_cfg_txn_t *t)
{
    if (!t) return ESP_ERR_INVALID_ARG;
    if (!t->open) return t->first_err;   /* begin 就失败：错误原样上抛（与旧实现一致） */
    return nv_txn_commit(t);
}
