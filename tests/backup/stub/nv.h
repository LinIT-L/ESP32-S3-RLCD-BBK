/* 测试专用 nv.h —— svc_backup.c 现在只走 nv_*（全仓唯一 NVS 出口）。
 * 本测试不调用 bkp_save_nvs/bkp_load_nvs（NVS 备份属真机项，dead_strip 会丢掉），
 * 因此这里只需能与 nvs_stub.c 对上、让链接通过。类型/枚举复用同目录的 nvs.h 桩。 */
#pragma once
#include "nvs.h"

int  nv_open(const char *ns, int mode, nvs_handle_t *out);
void nv_close(nvs_handle_t h);
int  nv_commit(nvs_handle_t h);

/* 命名空间遍历：真实实现在 libs/nv 里只补了分区名，这里同构简化 */
int  nv_entry_find(const char *ns, nvs_type_t type, nvs_iterator_t *out);
int  nv_entry_next(nvs_iterator_t *it);
int  nv_entry_info(nvs_iterator_t it, nvs_entry_info_t *info);
void nv_release_iterator(nvs_iterator_t it);

int  nv_get_u8(nvs_handle_t h, const char *k, uint8_t *v);
int  nv_get_i16(nvs_handle_t h, const char *k, int16_t *v);
int  nv_get_u16(nvs_handle_t h, const char *k, uint16_t *v);
int  nv_get_i32(nvs_handle_t h, const char *k, int32_t *v);
int  nv_get_u32(nvs_handle_t h, const char *k, uint32_t *v);
int  nv_get_i64(nvs_handle_t h, const char *k, int64_t *v);
int  nv_get_u64(nvs_handle_t h, const char *k, uint64_t *v);
int  nv_get_str(nvs_handle_t h, const char *k, char *v, size_t *len);
int  nv_get_blob(nvs_handle_t h, const char *k, void *v, size_t *len);
int  nv_set_u8(nvs_handle_t h, const char *k, uint8_t v);
int  nv_set_i16(nvs_handle_t h, const char *k, int16_t v);
int  nv_set_u16(nvs_handle_t h, const char *k, uint16_t v);
int  nv_set_i32(nvs_handle_t h, const char *k, int32_t v);
int  nv_set_u32(nvs_handle_t h, const char *k, uint32_t v);
int  nv_set_i64(nvs_handle_t h, const char *k, int64_t v);
int  nv_set_u64(nvs_handle_t h, const char *k, uint64_t v);
int  nv_set_str(nvs_handle_t h, const char *k, const char *v);
int  nv_set_blob(nvs_handle_t h, const char *k, const void *v, size_t len);
