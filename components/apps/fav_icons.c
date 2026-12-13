/**
 * fav_icons.c — 收藏图标存储（实现见 fav_icons.h）
 *
 * 2026-12-13 从 page_fav.c 抽出：原文件 3400 行里这段与收藏数据完全解耦，
 * 只有 TF/NVS 存取与一次性迁移。行为与键名完全保留。
 */
#include "fav_icons.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "nv.h"
#include "esp_log.h"

#define TAG "FAVICON"
#define NVS_NS "linfav"

/* ================= 自定义图标 (32×32 1bpp, NVS linfav/imgNN) ================
 * 设备不解码图片: 浏览器把图转成 32×32 黑白位图(128B)后上传, 这里只存取。 */

/* ================= R4: 收藏夹图标改存 TF 卡 =================
 * 文件: /sdcard/fav_icons/iNNN.bin  (128 B, 32×32 1bpp) —— 索引 000~255 一一对应。
 * 旧 NVS("imgNNN" / "imgNN") 只在新目录**还没迁移**时读一次；迁移完成后永不回读，
 * 因此"删条目后旧图标复活到新条目"的问题从根上消失。
 * NVS 里的旧图标本轮**不删除**，留作兼容备份（迁移失败还能回退）。 */
#define FAV_ICON_DIR   "/sdcard/fav_icons"
#define FAV_ICON_MARK  FAV_ICON_DIR "/.migrated"

static int s_ic_tf  = -1;      /* -1 未探测 / 0 不可用 / 1 可用 */
static int s_ic_mig = -1;      /* -1 未探测 / 0 未迁移 / 1 已迁移 */

static bool fav_icon_path(int gi, char *out, size_t cap) {
    if (gi < 0 || gi >= FAV_ICON_MAX) return false;
    snprintf(out, cap, FAV_ICON_DIR "/i%03d.bin", gi);
    return true;
}
/* TF 是否可用（每次进页面探测一次，避免"没卡还反复 fopen"） */
static bool fav_tf_ok(void) {
    if (s_ic_tf >= 0) return s_ic_tf == 1;
    struct stat st;
    s_ic_tf = 0;
    if (stat("/sdcard", &st) == 0) {
        mkdir(FAV_ICON_DIR, 0777);                    /* 已存在返回 EEXIST, 忽略 */
        if (stat(FAV_ICON_DIR, &st) == 0) s_ic_tf = 1; /* 目录建不出来(只读/无卡) → 判不可用 */
    }
    return s_ic_tf == 1;
}
/* 迁移完成标记: 文件标记 + NVS 标记双保险。
 *   ⚠ 只认文件标记是不够的 —— 卡拔掉后 stat 失败会被判成"没迁移过", 于是又回读旧 NVS,
 *   被删掉的旧图标就"复活"了。所以完成时同时写一个 NVS 标记, 之后永远只认 TF。 */
static bool fav_ic_migrated(void) {
    if (s_ic_mig < 0) {
        struct stat st;
        bool by_file = (fav_tf_ok() && stat(FAV_ICON_MARK, &st) == 0);
        bool by_nvs  = false;
        nvs_handle_t h; uint8_t v = 0;
        if (nv_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
            if (nv_get_u8(h, "imgmig", &v) == ESP_OK && v == 1) by_nvs = true;
            nv_close(h);
        }
        s_ic_mig = (by_file || by_nvs) ? 1 : 0;
    }
    return s_ic_mig == 1;
}

/* ---- TF 读写：写后校验长度，失败不留半截文件 ---- */
static bool fav_icon_tf_get(int gi, uint8_t *out) {
    char p[48];
    if (!out || !fav_icon_path(gi, p, sizeof(p))) return false;
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    size_t n = fread(out, 1, FAV_ICON_BYTES, f);
    fclose(f);
    return n == FAV_ICON_BYTES;
}
static bool fav_icon_tf_set(int gi, const uint8_t *bmp) {
    char p[48];
    if (!bmp || !fav_icon_path(gi, p, sizeof(p))) return false;
    FILE *f = fopen(p, "wb");
    if (!f) return false;
    size_t n = fwrite(bmp, 1, FAV_ICON_BYTES, f);
    if (n == FAV_ICON_BYTES) fflush(f);
    fclose(f);
    struct stat st;
    if (n != FAV_ICON_BYTES || stat(p, &st) != 0 || (size_t)st.st_size != FAV_ICON_BYTES) {
        remove(p);
        ESP_LOGW("FAV", "图标写入失败: %s", p);
        return false;
    }
    return true;
}
static void fav_icon_tf_del(int gi) {
    char p[48];
    if (fav_icon_path(gi, p, sizeof(p))) remove(p);
}

/* ---- 旧 NVS 键（仅迁移/未迁移时读） ---- */
static void fav_img_key(int gi, char *k, size_t n) {
    if (!k || n < 8) return;
    unsigned v = (gi < 0) ? 0u : ((unsigned)gi > (FAV_ICON_MAX - 1) ? (FAV_ICON_MAX - 1) : (unsigned)gi);
    k[0]='i'; k[1]='m'; k[2]='g';
    k[3]=(char)('0' + (v / 100u));
    k[4]=(char)('0' + ((v / 10u) % 10u));
    k[5]=(char)('0' + (v % 10u));
    k[6]='\0';
}
static void fav_img_key_legacy(int gi, char *k, size_t n) {   /* 老版本 img00~img99 */
    if (!k || n < 6) return;
    unsigned v = (gi < 0) ? 0u : ((unsigned)gi > 99u ? 99u : (unsigned)gi);
    k[0]='i'; k[1]='m'; k[2]='g';
    k[3]=(char)('0' + (v / 10u));
    k[4]=(char)('0' + (v % 10u));
    k[5]='\0';
}
static bool fav_icon_nvs_get(int gi, uint8_t *out) {
    nvs_handle_t h; char k[10]; fav_img_key(gi, k, sizeof(k));
    if (!out || nv_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t sz = FAV_ICON_BYTES;
    bool ok = (nv_get_blob(h, k, out, &sz) == ESP_OK && sz == FAV_ICON_BYTES);
    nv_close(h);
    if (ok) return true;
    char lk[6]; fav_img_key_legacy(gi, lk, sizeof(lk));
    nvs_handle_t h2;
    if (nv_open(NVS_NS, NVS_READONLY, &h2) != ESP_OK) return false;
    sz = FAV_ICON_BYTES;
    ok = (nv_get_blob(h2, lk, out, &sz) == ESP_OK && sz == FAV_ICON_BYTES);
    nv_close(h2);
    return ok;
}
static void fav_icon_nvs_erase(int gi) {
    char k[10], lk[6];
    fav_img_key(gi, k, sizeof(k));
    fav_img_key_legacy(gi, lk, sizeof(lk));
    nvs_handle_t h;
    if (nv_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nv_erase_key(h, k);
    nv_erase_key(h, lk);
    nv_commit(h); nv_close(h);
}

/* ---- 对外接口 ---- */
bool fav_icon_get(int gi, uint8_t *out) {
    if (!out) return false;
    if (fav_tf_ok() && fav_icon_tf_get(gi, out)) return true;
    if (fav_ic_migrated()) return false;      /* 迁移过 ⇒ 只认 TF, 绝不回读 NVS */
    return fav_icon_nvs_get(gi, out);         /* 还没迁移过 ⇒ 用旧 NVS */
}
bool fav_icon_set(int gi, const uint8_t *bmp) {
    if (!bmp) return false;
    if (!fav_tf_ok()) {                       /* 无卡: 明确失败, 不静默当成功 */
        ESP_LOGW("FAV", "TF 卡不可用, 图标未保存 (item %d)", gi);
        return false;
    }
    return fav_icon_tf_set(gi, bmp);
}
void fav_icon_del(int gi) {
    fav_icon_tf_del(gi);
    if (!fav_ic_migrated()) fav_icon_nvs_erase(gi);   /* 迁移前顺手清旧键, 免得之后读回来 */
}

/* ---- 一次性迁移: NVS → TF。全部成功才写标记；失败保留旧数据下次重试 ---- */
void fav_icons_migrate(void) {
    if (!fav_tf_ok() || fav_ic_migrated()) return;
    uint8_t b[FAV_ICON_BYTES];
    int moved = 0, fail = 0;
    for (int i = 0; i < FAV_ICON_MAX; i++) {
        if (!fav_icon_nvs_get(i, b)) continue;
        if (fav_icon_tf_set(i, b)) moved++;
        else if (++fail >= 4) break;          /* 明显写不进去就停手, 别把 256 次全试一遍 */
    }
    if (fail) { ESP_LOGW("FAV", "图标迁移中断(已迁 %d, 失败 %d), 下次重试", moved, fail); return; }

    /* ★ 收尾核查: 两个标记都写, 且**先写 NVS 那个** —— 卡拔掉后只有 NVS 标记还认得,
     *   文件标记在没卡时 stat 不到。任一写失败都记日志：
     *   真正危险的是"NVS 标记没写成功", 那下次无卡启动会回退读旧 NVS 图标(复活)。
     *   写失败不影响本次会话(s_ic_mig=1), 但下次开机可能退化 —— 所以必须留痕。 */
    esp_err_t me = ESP_FAIL;
    {
        nvs_handle_t h; uint8_t v = 1;
        if (nv_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            me = nv_set_u8(h, "imgmig", v);
            if (me == ESP_OK) me = nv_commit(h);   /* ★ commit 失败 = 标记没写成功 */
            nv_close(h);
        }
    }
    bool fok = false;
    FILE *m = fopen(FAV_ICON_MARK, "wb");
    if (m) { fok = (fputs("1", m) >= 0); if (fclose(m) != 0) fok = false; }
    if (me != ESP_OK || !fok)
        ESP_LOGW("FAV", "图标迁移标记写入不全(NVS=%s 文件=%d)：拔卡后可能回退读旧图标",
                 esp_err_to_name(me), (int)fok);

    s_ic_mig = 1;
    if (moved) ESP_LOGI("FAV", "图标已迁移到 TF: %d 个", moved);
}


void fav_icons_invalidate(void)
{
    s_ic_tf = -1;
    s_ic_mig = -1;
}
