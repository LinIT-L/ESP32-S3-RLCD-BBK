/**
 * fav_crypto.h — 收藏夹备份：目录管理 + 整包加密容器（2026-12-13 从 page_fav.c 抽出）
 *
 * 职责（只管文件，不碰收藏数据本身）：
 *   · 备份目录 /sdcard/backup 的建立、扫描、命名（fav_01.bak ...）
 *   · 掉电残留 .bak.old 的复位（os_file_recover_auto）
 *   · 整包加密容器 FAVENCC1：PBKDF2-HMAC-SHA256 + AES-256-GCM（头参与 AAD）
 *
 * **不负责**序列化：明文格式（FAVEXP2）由页面自己拼，本模块只把字节块加密落盘、
 * 或把文件解回内存。这样别的应用（密钥管理器等）想复用备份加密，传自己的明文即可。
 *
 * 文件格式:
 *   "FAVENCC1"(8) | ver(1) | kdf(1) | iters(u32 LE) | salt(16) | nonce(12)
 *   | ctlen(u32 LE) | ciphertext | tag(16)
 *   - 密钥 = PBKDF2-HMAC-SHA256(口令, salt, iters, 32B)，iters 以文件头为准
 *   - v2 起文件头参与 AAD；v1（旧产物）只读兼容，绝不写出
 *   - 口令独立于设备 PIN，不写入文件
 */
#ifndef FAV_CRYPTO_H
#define FAV_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FAVBK_DIR          "/sdcard/backup"
#define FAVBK_OLD          "/sdcard/fav.bak"          /* 老位置, 兼容读取 */
#define FAVBK_MAX          16                          /* 备份份数上限 */
#define FAVBK_DEFAULT_PATH FAVBK_DIR "/fav_01.bak"     /* 调试导出用的默认路径 */

#define FAVBK_PATH_SZ      56
#define FAVBK_LABEL_SZ     40

#define FAVBK_MAGIC        "FAVENCC1"
#define FAVBK_VER          2       /* v2: 文件头参与 AAD */
#define FAVBK_KDF          1       /* 1 = PBKDF2-HMAC-SHA256 */
#define FAVBK_ITERS        20000u  /* 新文件写入的迭代数（读取时以头为准） */
#define FAVBK_SALT         16
#define FAVBK_NONCE        12
#define FAVBK_TAG          16
#define FAVBK_HDR          (8 + 1 + 1 + 4 + FAVBK_SALT + FAVBK_NONCE + 4)

/* 备份列表项（扫描结果） */
typedef struct {
    char path[FAVBK_PATH_SZ];     /* 可直接 fopen/remove 的完整路径 */
    char label[FAVBK_LABEL_SZ];   /* 给 UI 显示的名字 */
} favbk_entry_t;

/* ---- 目录 ---- */
void favbk_mkdir(void);

/* 扫描备份目录（含老位置 /sdcard/fav.bak），返回条数（≤ max）。
 * 先复位掉电残留的 *.bak.old，再枚举 *.bak。 */
int  favbk_scan(favbk_entry_t *out, int max);

/* 取下一个备份路径 fav_01.bak..fav_16.bak；满 16 个时覆盖 mtime 最旧的。
 * 返回 false = 目录不可读，调用方必须**拒绝导出**。 */
bool favbk_new_path(char *out, size_t cap);

/* 头部是否加密容器（只需前 8 字节）。n < 8 ⇒ false */
bool favbk_is_encrypted(const uint8_t *head, size_t n);

/* ---- 整包加密 / 解密 ---- */
/* 把明文块整包加密写入 path（原子写，失败不动旧文件）。
 * 返回 0=成功 / -1=内存或加密或写盘失败 / -3=未给口令 */
int favbk_encrypt_file(const char *path, const char *pw,
                       const uint8_t *plain, size_t plen);

/* 解密到**内存**（PSRAM 分配，调用方 heap_caps_free）。
 * 返回 0=成功 / -2=口令错或数据被改 / -4=格式或 IO 错 */
int favbk_decrypt_mem(const char *path, const char *pw,
                      uint8_t **out, size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* FAV_CRYPTO_H */
