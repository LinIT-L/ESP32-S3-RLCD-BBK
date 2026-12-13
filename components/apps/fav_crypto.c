/**
 * fav_crypto.c — 收藏夹备份容器（实现见 fav_crypto.h）
 *
 * 2026-12-13 从 apps/pages/page_fav.c 抽出：原先加密/目录逻辑与 3600 行页面代码混在一起，
 * 无法复用也无法单独审查。抽出的代码行为保持不变（含 v1 兼容解密与 .bak.old 掉电恢复）。
 */
#include "fav_crypto.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "psa/crypto.h"

#include "os_bytes.h"    /* os_rd32le / os_wr32le */
#include "os_file.h"     /* os_file_write_atomic / os_file_recover_auto */

static const char *TAG = "FAVBK";

#define FAVBK_VER_NOAAD 1   /* v1(第三轮产物): 头未参与 AAD —— 只读兼容, 绝不写出 */

/* 口令 → 32B 密钥。迭代数用文件头里的值（以前写死常量 ⇒ 将来调参数旧备份解不开） */
static bool favbk_derive(const char *pw, const uint8_t *salt, uint32_t iters, uint8_t out[32]) {
    if (!pw || !pw[0] || iters < 1000) return false;
    psa_crypto_init();
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    psa_status_t st = psa_key_derivation_setup(&op, PSA_ALG_PBKDF2_HMAC(PSA_ALG_SHA_256));
    if (st == PSA_SUCCESS)
        st = psa_key_derivation_input_integer(&op, PSA_KEY_DERIVATION_INPUT_COST, iters);
    if (st == PSA_SUCCESS)
        st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, salt, FAVBK_SALT);
    if (st == PSA_SUCCESS)
        st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_PASSWORD,
                                            (const uint8_t *)pw, strlen(pw));
    if (st == PSA_SUCCESS)
        st = psa_key_derivation_output_bytes(&op, out, 32);
    psa_key_derivation_abort(&op);
    return st == PSA_SUCCESS;
}

/* AES-256-GCM；返回输出长度，失败 0。AAD = 文件头（任何一位被改都会让 tag 校验失败） */
static size_t favbk_gcm(int enc, const uint8_t key[32], const uint8_t *nonce,
                        const uint8_t *aad, size_t aad_len,
                        const uint8_t *in, size_t n, uint8_t *out) {
    psa_key_attributes_t at = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&at, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&at, 256);
    psa_set_key_usage_flags(&at, enc ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&at, PSA_ALG_GCM);
    psa_key_id_t k = 0;
    if (psa_import_key(&at, key, 32, &k) != PSA_SUCCESS) return 0;
    size_t olen = 0;
    psa_status_t st;
    if (enc)
        st = psa_aead_encrypt(k, PSA_ALG_GCM, nonce, FAVBK_NONCE, aad, aad_len,
                              in, n, out, n + FAVBK_TAG, &olen);
    else
        st = psa_aead_decrypt(k, PSA_ALG_GCM, nonce, FAVBK_NONCE, aad, aad_len,
                              in, n, out, n, &olen);
    psa_destroy_key(k);
    return (st == PSA_SUCCESS) ? olen : 0;
}

void favbk_mkdir(void) { mkdir(FAVBK_DIR, 0777); }

/* ★ 掉电残留的备份叫 "<名字>.bak.old"。
 *   这时**正式 .bak 已不存在**, readdir 只会返回 ".bak.old" 这个名字 ——
 *   下面主循环只处理以 ".bak" 结尾的项, 永远碰不到它, 于是"备份凭空消失"。
 *   所以先单独走一遍: 把每个 *.bak.old 复位成对应的 .bak。
 *   正常目录里没有 *.old, 这里只多一次 readdir (备份目录通常就几个文件)。 */
static void favbk_recover_pass(void)
{
    DIR *d = opendir(FAVBK_DIR);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        size_t L = strlen(nm);
        if (L < 9 || strcasecmp(nm + L - 8, ".bak.old") != 0) continue;
        char fin[64];
        /* 去掉末尾 4 个字符 ".old" ⇒ 原来的 .bak 路径 */
        if (snprintf(fin, sizeof(fin), "%s/%.*s", FAVBK_DIR, (int)(L - 4), nm) >= (int)sizeof(fin))
            continue;
        if (os_file_recover_auto(fin) == OS_FS_REC_RESTORED)
            ESP_LOGW(TAG, "备份掉电恢复: %s", fin);
    }
    closedir(d);
}

int favbk_scan(favbk_entry_t *out, int max)
{
    if (!out || max <= 0) return 0;
    favbk_mkdir();
    favbk_recover_pass();          /* 先复位掉电残留的 .bak.old, 主循环才看得到它们 */
    int n = 0;
    DIR *d = opendir(FAVBK_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && n < max) {
            const char *nm = e->d_name;
            size_t L = strlen(nm);
            if (nm[0] == '.' || L < 5) continue;
            if (strcasecmp(nm + L - 4, ".bak") != 0) continue;
            snprintf(out[n].path, sizeof(out[n].path), "%s/%s", FAVBK_DIR, nm);
            /* 这里仍调一次 recover: 覆盖"正式文件是 0 字节空壳"的情形
             * (掉电让目录项写进去、数据簇没写), 那种情况下 .old 会被顶替上来。
             * 正常的 .bak 只多一次 stat。 */
            (void)os_file_recover_auto(out[n].path);
            snprintf(out[n].label, sizeof(out[n].label), "%s", nm);
            n++;
        }
        closedir(d);
    }
    if (n < max) {                            /* 兼容老位置的单文件备份 */
        FILE *f = fopen(FAVBK_OLD, "rb");
        if (f) {
            fclose(f);
            snprintf(out[n].path, sizeof(out[n].path), "%s", FAVBK_OLD);
            snprintf(out[n].label, sizeof(out[n].label), "%s", "fav.bak (旧位置)");
            n++;
        }
    }
    return n;
}

bool favbk_new_path(char *out, size_t cap)
{
    if (!out || cap == 0) return false;
    favbk_mkdir();
    char p[96];
    /* 严格限制在 FAVBK_MAX 内: 再多就超出 favbk_scan 的可见范围(用户看不到也导不回来) */
    for (int i = 1; i <= (int)FAVBK_MAX; i++) {
        snprintf(p, sizeof(p), "%s/fav_%02d.bak", FAVBK_DIR, i);
        FILE *f = fopen(p, "rb");
        if (!f) { snprintf(out, cap, "%s", p); return true; }
        fclose(f);
    }
    /* 16 个都满: 覆盖**最旧**的那个（按 mtime，不按文件名猜，避免误删最新备份） */
    int oldest = -1; long long ot = 0;
    for (int i = 1; i <= (int)FAVBK_MAX; i++) {
        snprintf(p, sizeof(p), "%s/fav_%02d.bak", FAVBK_DIR, i);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (oldest < 0 || (long long)st.st_mtime < ot) { ot = (long long)st.st_mtime; oldest = i; }
    }
    if (oldest < 0) {                       /* 16 个都"存在"却全都 stat 不出来 ⇒ 目录坏了 */
        ESP_LOGE(TAG, "备份目录不可读(stat 全部失败), 拒绝导出");
        out[0] = 0;
        return false;
    }
    snprintf(out, cap, "%s/fav_%02d.bak", FAVBK_DIR, oldest);
    ESP_LOGW(TAG, "备份已满 %d 个, 覆盖最旧的 fav_%02d.bak", (int)FAVBK_MAX, oldest);
    return true;
}

bool favbk_is_encrypted(const uint8_t *head, size_t n)
{
    return head && n >= 8 && memcmp(head, FAVBK_MAGIC, 8) == 0;
}

int favbk_encrypt_file(const char *path, const char *pw,
                       const uint8_t *plain, size_t plen)
{
    if (!path || !plain) return -1;
    if (!pw || !pw[0]) { ESP_LOGW(TAG, "未设置备份口令, 拒绝导出"); return -3; }

    /* 1) salt / nonce / 密钥 */
    uint8_t salt[FAVBK_SALT], nonce[FAVBK_NONCE], key[32];
    for (int i = 0; i < FAVBK_SALT; i++)  salt[i]  = (uint8_t)(esp_random() & 0xFF);
    for (int i = 0; i < FAVBK_NONCE; i++) nonce[i] = (uint8_t)(esp_random() & 0xFF);
    if (!favbk_derive(pw, salt, FAVBK_ITERS, key)) return -1;

    /* 2) 先拼文件头（ctlen 已知 = plen + tag） */
    uint8_t hdr[FAVBK_HDR];
    memcpy(hdr, FAVBK_MAGIC, 8);
    hdr[8] = FAVBK_VER; hdr[9] = FAVBK_KDF;
    os_wr32le(hdr + 10, FAVBK_ITERS);
    memcpy(hdr + 14, salt, FAVBK_SALT);
    memcpy(hdr + 14 + FAVBK_SALT, nonce, FAVBK_NONCE);
    os_wr32le(hdr + 14 + FAVBK_SALT + FAVBK_NONCE, (uint32_t)(plen + FAVBK_TAG));

    /* 3) 加密（AAD = 文件头） */
    uint8_t *ct = heap_caps_malloc(plen + FAVBK_TAG, MALLOC_CAP_SPIRAM);
    if (!ct) return -1;
    size_t ctlen = favbk_gcm(1, key, nonce, hdr, FAVBK_HDR, plain, plen, ct);
    if (ctlen == 0) { heap_caps_free(ct); return -1; }

    /* 4) 原子写: .tmp → 长度校验 → 旧档挪 .old → 换名 → 删 .old
     *   统一走 os_file_write_atomic(): 覆盖也成立（FatFs 的 rename 不覆盖已存在目标）,
     *   且掉电不会把旧备份弄坏。 */
    int rc = os_file_write_atomic(path, hdr, FAVBK_HDR, ct, ctlen);
    heap_caps_free(ct);
    if (rc != 0) { ESP_LOGW(TAG, "导出失败 rc=%d (旧备份未改动)", rc); return -1; }
    ESP_LOGI(TAG, "已加密导出到 %s (明文 %u B → 密文 %u B)",
             path, (unsigned)plen, (unsigned)ctlen);
    return 0;
}

int favbk_decrypt_mem(const char *path, const char *pw,
                      uint8_t **out_buf, size_t *out_len)
{
    if (!out_buf || !out_len) return -4;
    *out_buf = NULL; *out_len = 0;
    if (!pw || !pw[0]) return -2;
    FILE *f = fopen(path, "rb");
    if (!f) return -4;
    uint8_t hdr[FAVBK_HDR];
    if (fread(hdr, 1, FAVBK_HDR, f) != FAVBK_HDR) { fclose(f); return -4; }
    if (!favbk_is_encrypted(hdr, 8)) { fclose(f); return -4; }
    /* 兼容: 三个版本可能同时存在于用户的卡上 ——
     *     v1-a  第三轮产物: 头不参与 AAD
     *     v1-b  第四轮中间构建: 版本号仍写 1, 但**头已经参与 AAD**（这是个坑：
     *           只看版本号会把它当成 v1-a，用 AAD=NULL 去解必然失败）
     *     v2    本次起: 头参与 AAD
     *   所以 v1 一律"两种 AAD 各试一次" —— GCM 靠 tag 自己判定用哪种，
     *   试错的那次只是多算一遍，不会误解出垃圾（tag 不过就不给数据）。
     *   v2 不走回退：新格式必须严格带头认证，不接受任何降级。 */
    if ((hdr[8] != FAVBK_VER && hdr[8] != FAVBK_VER_NOAAD) || hdr[9] != FAVBK_KDF) {
        fclose(f); return -4;
    }
    uint32_t iters = os_rd32le(hdr + 10);
    if (iters < 1000 || iters > 500000) { fclose(f); return -4; }   /* 防恶意参数把设备拖死 */
    const uint8_t *salt  = hdr + 14;
    const uint8_t *nonce = hdr + 14 + FAVBK_SALT;
    uint32_t ctlen = os_rd32le(hdr + 14 + FAVBK_SALT + FAVBK_NONCE);
    if (ctlen < FAVBK_TAG || ctlen > (8u << 20)) { fclose(f); return -4; }
    uint8_t *ct = heap_caps_malloc(ctlen, MALLOC_CAP_SPIRAM);
    if (!ct) { fclose(f); return -4; }
    if (fread(ct, 1, ctlen, f) != ctlen) { heap_caps_free(ct); fclose(f); return -4; }
    fclose(f);

    uint8_t key[32];
    if (!favbk_derive(pw, salt, iters, key)) { heap_caps_free(ct); return -2; }
    size_t plen = (size_t)ctlen - FAVBK_TAG;
    uint8_t *pt = heap_caps_malloc(plen ? plen : 1, MALLOC_CAP_SPIRAM);
    if (!pt) { heap_caps_free(ct); return -4; }
    size_t got;
    if (hdr[8] == FAVBK_VER) {
        got = favbk_gcm(0, key, nonce, hdr, FAVBK_HDR, ct, ctlen, pt);
    } else {
        /* v1：先按"带头 AAD"（第四轮中间构建），失败再按"无 AAD"（第三轮） */
        got = favbk_gcm(0, key, nonce, hdr, FAVBK_HDR, ct, ctlen, pt);
        if (got == 0) got = favbk_gcm(0, key, nonce, NULL, 0, ct, ctlen, pt);
        if (got) ESP_LOGW(TAG, "已按 v1 兼容格式解出备份(旧版 FAVENCC1)");
    }
    heap_caps_free(ct);
    if (got == 0) { heap_caps_free(pt); return -2; }        /* 口令错 / 数据被篡改 */
    *out_buf = pt; *out_len = got;
    return 0;
}
