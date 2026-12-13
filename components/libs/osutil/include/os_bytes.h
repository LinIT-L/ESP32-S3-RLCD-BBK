/**
 * os_bytes.h — 小端整数读写的**唯一**实现（纯 C，零 ESP 依赖，可主机测试）
 *
 * 为什么集中：以前 page_fav / svc_backup / luat_lib_pkg / lpk1 / lpk_vfs 各自写了
 * 一份 `rd32le`/`wr_u32le`（5 份逐字节拼装，写法略有差别）。存档格式、包格式和
 * 备份头都靠这些函数对齐字节序，散在多处时改一处漏一处就是"偶发解析错"。
 *
 * 约定：显式按字节拼，**不依赖对齐、不依赖主机字节序**（ESP32-S3 是小端，但
 * 主机单测跑在别处也可能不是 —— 拼字节永远正确）。
 */
#ifndef LIN_TOS_OS_BYTES_H
#define LIN_TOS_OS_BYTES_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline uint16_t os_rd16le(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;
    return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static inline uint32_t os_rd32le(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static inline void os_wr16le(void *p, uint16_t v)
{
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
}

static inline void os_wr32le(void *p, uint32_t v)
{
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
}

#ifdef __cplusplus
}
#endif

#endif /* LIN_TOS_OS_BYTES_H */
