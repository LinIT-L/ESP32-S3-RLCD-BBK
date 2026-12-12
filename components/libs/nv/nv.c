/**
 * nv.c — NVS 最底层封装（rank 0）。实现见 nv.h 的分层说明。
 *
 * ⛔ 本文件不加任何业务判断：不猜默认值、不认识键名、不决定何时该写。
 *   唯一"策略"是 nv_init() 里的"分区满/版本变更 ⇒ 擦除重来"，
 *   这是 IDF 官方文档要求应用自己处理的两种错误，此前在三处各写了一遍。
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "nv.h"

#define TAG "NV"

esp_err_t nv_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "分区需重建(%s) ⇒ erase + 重新 init", esp_err_to_name(err));
        esp_err_t e2 = nvs_flash_erase();
        if (e2 != ESP_OK) return e2;
        err = nvs_flash_init();
    }
    return err;
}

esp_err_t nv_erase(void)
{
    return nvs_flash_erase();
}

esp_err_t nv_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *out)
{
    return nvs_open(name, mode, out);
}

void nv_close(nvs_handle_t h)
{
    nvs_close(h);
}

esp_err_t nv_commit(nvs_handle_t h)
{
    return nvs_commit(h);
}

esp_err_t nv_erase_key(nvs_handle_t h, const char *key)
{
    return nvs_erase_key(h, key);
}

esp_err_t nv_erase_all(nvs_handle_t h)
{
    return nvs_erase_all(h);
}

esp_err_t nv_get_i8(nvs_handle_t h, const char *key, int8_t *out)  { return nvs_get_i8(h, key, out); }
esp_err_t nv_set_i8(nvs_handle_t h, const char *key, int8_t v)     { return nvs_set_i8(h, key, v); }
esp_err_t nv_get_u8(nvs_handle_t h, const char *key, uint8_t *out) { return nvs_get_u8(h, key, out); }
esp_err_t nv_set_u8(nvs_handle_t h, const char *key, uint8_t v)    { return nvs_set_u8(h, key, v); }
esp_err_t nv_get_i16(nvs_handle_t h, const char *key, int16_t *out){ return nvs_get_i16(h, key, out); }
esp_err_t nv_set_i16(nvs_handle_t h, const char *key, int16_t v)   { return nvs_set_i16(h, key, v); }
esp_err_t nv_get_u16(nvs_handle_t h, const char *key, uint16_t *out){ return nvs_get_u16(h, key, out); }
esp_err_t nv_set_u16(nvs_handle_t h, const char *key, uint16_t v)  { return nvs_set_u16(h, key, v); }
esp_err_t nv_get_i32(nvs_handle_t h, const char *key, int32_t *out){ return nvs_get_i32(h, key, out); }
esp_err_t nv_set_i32(nvs_handle_t h, const char *key, int32_t v)   { return nvs_set_i32(h, key, v); }
esp_err_t nv_get_u32(nvs_handle_t h, const char *key, uint32_t *out){ return nvs_get_u32(h, key, out); }
esp_err_t nv_set_u32(nvs_handle_t h, const char *key, uint32_t v)  { return nvs_set_u32(h, key, v); }
esp_err_t nv_get_i64(nvs_handle_t h, const char *key, int64_t *out){ return nvs_get_i64(h, key, out); }
esp_err_t nv_set_i64(nvs_handle_t h, const char *key, int64_t v)   { return nvs_set_i64(h, key, v); }
esp_err_t nv_get_u64(nvs_handle_t h, const char *key, uint64_t *out){ return nvs_get_u64(h, key, out); }
esp_err_t nv_set_u64(nvs_handle_t h, const char *key, uint64_t v)  { return nvs_set_u64(h, key, v); }

/* ==================== 命名空间遍历（默认分区） ==================== */

esp_err_t nv_entry_find(const char *ns, nvs_type_t type, nvs_iterator_t *out)
{
    return nvs_entry_find(NVS_DEFAULT_PART_NAME, ns, type, out);
}

esp_err_t nv_entry_next(nvs_iterator_t *it)
{
    return nvs_entry_next(it);
}

esp_err_t nv_entry_info(nvs_iterator_t it, nvs_entry_info_t *out)
{
    return nvs_entry_info(it, out);
}

void nv_release_iterator(nvs_iterator_t it)
{
    nvs_release_iterator(it);
}

esp_err_t nv_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    return nvs_get_str(h, key, out, len);
}

esp_err_t nv_set_str(nvs_handle_t h, const char *key, const char *v)
{
    return nvs_set_str(h, key, v);
}

esp_err_t nv_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    return nvs_get_blob(h, key, out, len);
}

esp_err_t nv_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len)
{
    return nvs_set_blob(h, key, v, len);
}

/* ==================== 单键快捷 ==================== */

/* 单键写的公共骨架：open → set → commit → close，任一步失败都如实返回，
 * 且**保证 close**（早期各模块手写这段时最容易漏 close）。 */
typedef esp_err_t (*nv_put_fn)(nvs_handle_t h, const char *key, const void *v);

static esp_err_t nv_put_one(const char *ns, const char *key, nv_put_fn fn, const void *v)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(ns, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = fn(h, key, v);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

static esp_err_t put_u8_fn(nvs_handle_t h, const char *k, const void *v)
{
    return nvs_set_u8(h, k, *(const uint8_t *)v);
}
static esp_err_t put_u32_fn(nvs_handle_t h, const char *k, const void *v)
{
    return nvs_set_u32(h, k, *(const uint32_t *)v);
}
static esp_err_t put_i32_fn(nvs_handle_t h, const char *k, const void *v)
{
    return nvs_set_i32(h, k, *(const int32_t *)v);
}
/* blob 的"值"是 {ptr,len} 两段，不能塞进一个指针 ⇒ 单独实现 */
typedef struct { const void *p; size_t n; } blob_arg_t;
static esp_err_t put_blob_fn(nvs_handle_t h, const char *k, const void *v)
{
    const blob_arg_t *a = (const blob_arg_t *)v;
    return nvs_set_blob(h, k, a->p, a->n);
}

esp_err_t nv_set_u8_ns(const char *ns, const char *key, uint8_t v)
{
    return nv_put_one(ns, key, put_u8_fn, &v);
}

esp_err_t nv_set_u32_ns(const char *ns, const char *key, uint32_t v)
{
    return nv_put_one(ns, key, put_u32_fn, &v);
}

esp_err_t nv_set_i32_ns(const char *ns, const char *key, int32_t v)
{
    return nv_put_one(ns, key, put_i32_fn, &v);
}

esp_err_t nv_set_blob_ns(const char *ns, const char *key, const void *v, size_t n)
{
    blob_arg_t a = { v, n };
    return nv_put_one(ns, key, put_blob_fn, &a);
}

esp_err_t nv_set_str_ns(const char *ns, const char *key, const char *v)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(ns, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_set_str(h, key, v);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

esp_err_t nv_erase_ns(const char *ns, const char *key)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(ns, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_erase_key(h, key);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

uint8_t nv_get_u8_ns(const char *ns, const char *key, uint8_t dflt)
{
    nvs_handle_t h;
    uint8_t v;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) return dflt;
    esp_err_t e = nvs_get_u8(h, key, &v);
    nvs_close(h);
    return (e == ESP_OK) ? v : dflt;
}

uint32_t nv_get_u32_ns(const char *ns, const char *key, uint32_t dflt)
{
    nvs_handle_t h;
    uint32_t v;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) return dflt;
    esp_err_t e = nvs_get_u32(h, key, &v);
    nvs_close(h);
    return (e == ESP_OK) ? v : dflt;
}

int32_t nv_get_i32_ns(const char *ns, const char *key, int32_t dflt)
{
    nvs_handle_t h;
    int32_t v;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) return dflt;
    esp_err_t e = nvs_get_i32(h, key, &v);
    nvs_close(h);
    return (e == ESP_OK) ? v : dflt;
}

bool nv_try_get_u8_ns(const char *ns, const char *key, uint8_t *out)
{
    if (!out) return false;
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) return false;
    esp_err_t e = nvs_get_u8(h, key, out);
    nvs_close(h);
    return e == ESP_OK;
}

/* ==================== 事务 ==================== */

static esp_err_t txn_note(nv_txn_t *t, esp_err_t e)
{
    if (!t || !t->open) return ESP_ERR_INVALID_STATE;
    if (e != ESP_OK && t->first_err == ESP_OK) t->first_err = e;
    return e;
}

esp_err_t nv_txn_begin(nv_txn_t *t, const char *ns)
{
    if (!t) return ESP_ERR_INVALID_ARG;
    t->h         = 0;
    t->open      = false;
    t->first_err = ESP_OK;
    if (!ns) return ESP_ERR_INVALID_ARG;
    esp_err_t e = nvs_open(ns, NVS_READWRITE, &t->h);
    if (e != ESP_OK) return e;
    t->open = true;
    return ESP_OK;
}

esp_err_t nv_txn_put_u8(nv_txn_t *t, const char *key, uint8_t v)
{
    if (!t || !t->open) return ESP_ERR_INVALID_STATE;
    return txn_note(t, nvs_set_u8(t->h, key, v));
}

esp_err_t nv_txn_put_u32(nv_txn_t *t, const char *key, uint32_t v)
{
    if (!t || !t->open) return ESP_ERR_INVALID_STATE;
    return txn_note(t, nvs_set_u32(t->h, key, v));
}

esp_err_t nv_txn_put_i32(nv_txn_t *t, const char *key, int32_t v)
{
    if (!t || !t->open) return ESP_ERR_INVALID_STATE;
    return txn_note(t, nvs_set_i32(t->h, key, v));
}

esp_err_t nv_txn_put_blob(nv_txn_t *t, const char *key, const void *v, size_t n)
{
    if (!t || !t->open) return ESP_ERR_INVALID_STATE;
    return txn_note(t, nvs_set_blob(t->h, key, v, n));
}

esp_err_t nv_txn_put_str(nv_txn_t *t, const char *key, const char *v)
{
    if (!t || !t->open) return ESP_ERR_INVALID_STATE;
    return txn_note(t, nvs_set_str(t->h, key, v));
}

esp_err_t nv_txn_erase(nv_txn_t *t, const char *key)
{
    if (!t || !t->open) return ESP_ERR_INVALID_STATE;
    return txn_note(t, nvs_erase_key(t->h, key));
}

bool nv_txn_get_u8(nv_txn_t *t, const char *key, uint8_t *out)
{
    if (!t || !t->open || !out) return false;
    return nvs_get_u8(t->h, key, out) == ESP_OK;
}

bool nv_txn_get_u32(nv_txn_t *t, const char *key, uint32_t *out)
{
    if (!t || !t->open || !out) return false;
    return nvs_get_u32(t->h, key, out) == ESP_OK;
}

esp_err_t nv_txn_commit(nv_txn_t *t)
{
    if (!t) return ESP_ERR_INVALID_ARG;
    if (!t->open) return ESP_ERR_INVALID_STATE;

    esp_err_t first = t->first_err;
    esp_err_t ec = nvs_commit(t->h);
    nvs_close(t->h);

    t->h    = 0;
    t->open = false;

    if (first != ESP_OK) return first;
    return ec;
}
