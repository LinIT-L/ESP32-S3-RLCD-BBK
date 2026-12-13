/**
 * fav_store.c — 收藏数据层（实现见 fav_store.h）
 *
 * 2026-12-13 从 page_fav.c 抽出：NVS 编码/解码、密码段 AES-GCM、分类、内存分配、
 * 首次内置站点、历史脏数据修复。**格式与键名一字未改**，老存档照常读取。
 * 页面通过 fav_store_view() 拿到数组指针直接编辑，编辑完调 fav_store_save()。
 */
#include "fav_store.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv.h"
#include "applock.h"
#include "os_bytes.h"
#include "icons_main_enum.h"
#include "str_trunc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#define TAG "FAVSTORE"

#define FAV_MAX 256  /* 变长存储后 256 条约 15KB (原来定长 635B/条 撑不住) */
#define CR_MAX  10

/* NVS 键: 保持历史名字不变 */
#define NVS_NS  "linfav"
#define NVS_DATA "blob"
#define NVS_ENC  "enc"    /* ★ 密码单独加密存放 (AES-256-GCM, 密钥来自 applock) */
#define NVS_PIN "pinsset"
#define NVS_CATS "categories"
#define NVS_PINBLOB "pinblob"

/* 分类上限 = os_pane 左栏槽位数 (os_pane.h: char folders[24][64]), 超了也显示不出来 */
static char s_cats[CAT_MAX][CAT_SZ] = {
    "\xe8\xae\xba\xe5\x9d\x9b\xe7\xbd\x91\xe7\xab\x99",
    "\xe5\xb7\xa5\xe4\xbd\x9c\xe6\x8a\x80\xe6\x9c\xaf",
    "\xe7\x9f\xa5\xe8\xaf\x86\xe5\xad\xa6\xe4\xb9\xa0",
    "\xe4\xb8\xaa\xe4\xba\xba\xe5\xa8\xb1\xe4\xb9\x90",
};
static int s_cat_n = 4;

/* ★ 2026-10-25 内存优化: 原为静态 163KB(256条×636B, 每条含 10 组账号密码)。
 *   只有真正进收藏页/用收藏接口时才分配 —— 开机不占。容量与字段一个没改。 */
static fav_t *s_fav;
static bool fav_ensure(void) {
    if (s_fav) return true;
    s_fav = heap_caps_calloc(FAV_MAX, sizeof(fav_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_fav) ESP_LOGW("FAV", "收藏表分配失败 (%u B)", (unsigned)(FAV_MAX * sizeof(fav_t)));
    return s_fav != NULL;
}
static int   s_n = 0;
/* ================= NVS ================= */
/* [归整] 账号收藏沿用 "linfav" 命名空间; catn 与 categories blob 同事务写, 保持 nv 直写 (数据格式不变) */
static void cats_save(void){
    nvs_handle_t h; if(nv_open(NVS_NS,NVS_READWRITE,&h)==ESP_OK){ nv_set_blob(h,NVS_CATS,s_cats,sizeof(s_cats)); nv_set_i32(h,"catn",s_cat_n); nv_commit(h); nv_close(h); }
}
static void cats_load(void){
    nvs_handle_t h; int32_t n=0; bool got=false;
    static char tmp[CAT_MAX][CAT_SZ];      /* 600B 静态: 别放栈 (httpd/UI 任务栈都不宽裕) */
    size_t sz=sizeof(tmp);
    if(nv_open(NVS_NS,NVS_READONLY,&h)==ESP_OK){
        /* ★★ 2026-10-20: 不再硬比 `sz == sizeof(s_cats)` —— CAT_MAX 从 8 提到 24 后,
         *   老存档只有 8*25 字节, 长度不等就被整份丢弃 ⇒ 用户分类全回默认。
         *   改为按 CAT_SZ 整除解析: 存了几个槽就认几个槽, 下次 cats_save() 自动升到 24 槽。 */
        if(nv_get_blob(h,NVS_CATS,tmp,&sz)==ESP_OK && sz>0 && sz<=sizeof(tmp) &&
           (sz%CAT_SZ)==0 && nv_get_i32(h,"catn",&n)==ESP_OK){
            int stored=(int)(sz/CAT_SZ);
            if(n>stored) n=stored;         /* catn 不能超过档案里真正存下的槽数 */
            if(n>0){ memcpy(s_cats,tmp,sz); s_cat_n=(int)n; got=true; }
        }
        nv_close(h);
    }
    if(!got||s_cat_n<=0||s_cat_n>CAT_MAX) s_cat_n=4;
}
/* 密码段加密缓冲: 每条 [present 1B][len 2B][nonce12+ct+tag16] */
#define FAV_ENC_MAXB (24u * 1024u)   /* ⛔ 别按 FAV_MAX*CR_MAX 算: 256 条会变 142KB 静态 */
static uint8_t s_encbuf[FAV_ENC_MAXB];   /* 密码段共用缓冲(必须在内部 RAM: NVS 写时关 cache) */

/* ★ R4 (2026-10-30) 一致性/安全标记 —— 修 P0"导入后密码被清空覆盖"与"blob/enc 版本错配":
 *   s_enc_loaded : 密码段已成功解到内存(或确认本来就是空)。为 false 时**禁止**改写 NVS_ENC,
 *                  否则会把"内存里的空密码"当成真相写回去, 密码永久丢。
 *   s_blob_v5    : 当前 NVS_DATA 是不是带 seq 的新格式
 *   s_blob_seq   : blob 里记录的版本序号, 与 enc 头部的 seq 必须一致, 否则拒绝解密(不让密码串号)
 *   s_enc_mismatch: 检测到不一致 → 界面提示"密码段与条目不同步" */

static bool     s_enc_loaded   = false;
/* ★ 收尾核查: 导入过程中 s_fav 处于"清空 → 逐条填"的中间态, 此刻任何一次 fav_save()
 *   (比如并发的网页写操作)都会把这个半成品落盘。用标志把保存挡在外面, 几行代码挡住真丢数据。 */
static volatile bool s_importing = false;
static bool     s_blob_v5      = false;
static volatile bool s_enc_mismatch = false;

static uint32_t s_blob_seq     = 0;

/* 把 s_fav 里的密码加密成 blob; 成功返回长度, 失败 0 */
static size_t fav_build_enc(uint8_t *out, size_t cap, uint32_t seq){
    if(!applock_key()) return 0;          /* 未解锁不写, 防止把明文换成空 */
    if (cap < 5) return 0;
    os_wr32le(out, seq);                   /* ★ R4: 前 4 字节 = 版本序号, 与 blob 里的 seq 对齐 */
    size_t o = 4;
    for(int i=0;i<s_n;i++){
        for(int c=0;c<s_fav[i].nc && c<CR_MAX;c++){
            const char *pw = s_fav[i].cr[c].pass;
            size_t pl = strlen(pw);
            if(pl == 0){ if(o+1>cap) return 0; out[o++]=0; continue; }
            /* ★ 2026-11-22 修越界写: 原来先把密文写进 out+o+3, 之后才判 "o+3+cn > cap" ——
             *   越界已经发生了(s_encbuf 只有 24KB, 踩穿会破坏相邻全局变量)。
             *   GCM 密文长度恒为 12(nonce)+明文+16(tag), 所以先按最大长度验容量再写。 */
            if (o + 3 + pl + 28u > cap) return 0;
            size_t cn = applock_encrypt(pw, pl, out + o + 3);
            if(cn == 0 || o + 3 + cn > cap) return 0;
            out[o] = 1;
            out[o+1] = (uint8_t)(cn & 0xFF);
            out[o+2] = (uint8_t)((cn >> 8) & 0xFF);
            o += 3 + cn;
        }
    }
    return o;
}

/* 保存收藏。★ R4: 返回 bool, 任何关键写入失败都如实返回 false（以前 void + 忽略返回值 ⇒
 *   NVS 满了也当成功, UI 显示"已保存", 用户下次开机发现数据没了）。 */
static bool fav_save(void){
    if (s_importing) {                    /* 导入进行中: 内存是半成品, 不许落盘 */
        ESP_LOGW("FAV", "导入进行中, 本次保存跳过");
        return false;
    }
    /* ① 密码段没载入内存 ⇒ 一个字节都不写。写了就是拿空密码覆盖真密文(P0-1)。 */
    if (s_n > 0 && !s_enc_loaded) {
        ESP_LOGW("FAV", "密码未载入内存, 拒绝保存(防止用空密码覆盖旧密文)");
        return false;
    }

    uint32_t seq = s_blob_seq + 1;
    /* ② 先算密文: 超限/失败就整次放弃, 绝不出现"blob 新、enc 旧" */
    size_t el0 = 0;
    if (s_n > 0) {
        el0 = fav_build_enc(s_encbuf, sizeof(s_encbuf), seq);
        if (el0 == 0) {
            ESP_LOGE("FAV", "密码密文构建失败/超限(%u KB), 本次不保存", (unsigned)(sizeof(s_encbuf)/1024));
            return false;
        }
    } else if (applock_key()) {
        os_wr32le(s_encbuf, seq);          /* 空收藏: 也写 4 字节头, 保持格式一致 */
        el0 = 4;
    }

    nvs_handle_t h;
    if (nv_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE("FAV", "NVS 打不开, 保存失败");
        return false;
    }

    /* ③ blob: V5 = magic(3) + seq(4) + n(u16) + 条目 */
    size_t need = 9;
    for(int i=0;i<s_n;i++){
        fav_t *f=&s_fav[i];
        need += 3 + 1+strlen(f->name) + 1+strlen(f->desc) + 1+strlen(f->url);
        for(int c=0;c<f->nc && c<CR_MAX;c++) need += 1+strlen(f->cr[c].user);
    }
    uint8_t *blob = heap_caps_malloc(need, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if(!blob){ nv_close(h); ESP_LOGE("FAV","内部RAM不足, 保存失败"); return false; }
    size_t o=0;
    blob[o++]=0xFA; blob[o++]=0x56; blob[o++]=0x05;      /* magic "FV5" */
    os_wr32le(blob+o, seq); o += 4;
    blob[o++]=(uint8_t)(s_n & 0xFF); blob[o++]=(uint8_t)((s_n>>8)&0xFF);
    for(int i=0;i<s_n;i++){
        fav_t *f=&s_fav[i];
        blob[o++]=f->icon; blob[o++]=f->cat; blob[o++]=f->nc;
        #define PUTS(field) do{ size_t l=strlen(f->field); if(l>255)l=255; \
            blob[o++]=(uint8_t)l; memcpy(blob+o,f->field,l); o+=l; }while(0)
        PUTS(name); PUTS(desc); PUTS(url);
        for(int c=0;c<f->nc && c<CR_MAX;c++){
            size_t l=strlen(f->cr[c].user); if(l>255)l=255;
            blob[o++]=(uint8_t)l; memcpy(blob+o,f->cr[c].user,l); o+=l;
        }
        #undef PUTS
    }
    esp_err_t e1 = nv_set_blob(h, NVS_DATA, blob, o);
    free(blob);
    esp_err_t e2 = (s_n == 0)
                 ? nv_set_blob(h, NVS_ENC, s_encbuf, 0)
                 : nv_set_blob(h, NVS_ENC, s_encbuf, el0);
    esp_err_t ec = nv_commit(h);   /* ★ 2026-11-22: commit 失败也算失败, 不能报"已保存" */
    nv_close(h);

    if (e1 != ESP_OK || e2 != ESP_OK || ec != ESP_OK) {
        ESP_LOGE("FAV", "NVS 写入失败(blob=%s enc=%s commit=%s) —— 可能是空间不足",
                 esp_err_to_name(e1), esp_err_to_name(e2), esp_err_to_name(ec));
        return false;
    }
    s_blob_v5 = true; s_blob_seq = seq; s_enc_mismatch = false;
    return true;
}


/* 载入后把密码解密回内存 (需要已解锁; 未解锁时留空, 解锁后再调一次) */
/* 载入后把密码解密回内存。★ R4 修两处:
 *   ① 缓冲长度原来写成 sizeof(enc)(指针=4) ⇒ 只要存过密码就 INVALID_LENGTH, 密码从没解出来过;
 *   ② 校验 enc 头部 seq 与 blob 的 seq 一致, 不一致就**拒绝解密**, 不许把密码解到别的账号上。 */
/* 载入后把密码解密回内存。
 *   ★ 收尾核查(2026-10-30): 只有"结构完整 + 每一项都解密成功"才置 s_enc_loaded = true。
 *   以前三条路径会把"部分成功"当成功:
 *     ① 长度不够(o+2>el / o+cn>el) 直接 s_enc_loaded=true 返回;
 *     ② applock_decrypt 返回 0 时静默跳过(密码留空), 最后照样置 true;
 *     ③ 密文比条目少时循环提前结束, 没人发现。
 *   一旦被当成 true, 下一次 fav_save() 就会用"空密码"覆盖真密文 —— 密码永久丢。
 *   现在任何异常都保持 false + s_enc_mismatch, 让上层拒绝保存并提示重新导入备份。 */
static bool fav_load_enc(void){
    s_enc_loaded = false;
    if(!applock_key()) return false;
    nvs_handle_t h;
    if(nv_open(NVS_NS,NVS_READONLY,&h)!=ESP_OK) return false;
    uint8_t *enc = s_encbuf;
    size_t el = sizeof(s_encbuf);
    esp_err_t er = nv_get_blob(h,NVS_ENC,enc,&el);
    nv_close(h);

    /* 首次使用: 确认 NVS_ENC 确实不存在 → 允许空密码初始化 */
    if (er == ESP_ERR_NVS_NOT_FOUND || (er == ESP_OK && el == 0)) {
        s_enc_loaded = true;
        return true;
    }
    if (er != ESP_OK) {
        ESP_LOGE("FAV", "密码段读取失败: %s", esp_err_to_name(er));
        return false;
    }
    if (s_n == 0) {                       /* 没有条目 = 没有密码要保护: 直接放行,
                                           * 否则残留密文会让"删空后再新增"被永久卡住 */
        memset(enc, 0, el);
        s_enc_loaded = true;
        return true;
    }

    size_t o = 0;
    if (s_blob_v5) {
        if (el < 4) { s_enc_mismatch = true; ESP_LOGE("FAV", "密码段格式异常(太短)"); return false; }
        uint32_t es = os_rd32le(enc);
        if (es != s_blob_seq) {
            s_enc_mismatch = true;
            ESP_LOGE("FAV", "密码段与条目版本不一致(enc=%u blob=%u), 拒绝解密",
                     (unsigned)es, (unsigned)s_blob_seq);
            return false;
        }
        o = 4;
    }

    bool ok = true;
    size_t slots = 0;
    for (int i = 0; i < s_n && ok; i++) {
        for (int c = 0; c < s_fav[i].nc && c < CR_MAX && ok; c++) {
            slots++;
            if (o >= el) { ok = false; break; }           /* 条目比密文多 ⇒ 截断 */
            uint8_t present = enc[o++];
            if (!present) continue;
            if (o + 2 > el) { ok = false; break; }
            size_t cn = (size_t)enc[o] | ((size_t)enc[o+1] << 8);
            o += 2;
            if (cn == 0 || o + cn > el) { ok = false; break; }
            char tmp[64];
            size_t pl = applock_decrypt(enc + o, cn, tmp);
            o += cn;
            if (pl == 0 || pl >= sizeof(tmp)) { ok = false; break; }   /* 解不开 ⇒ 整体失败 */
            tmp[pl] = 0;
            str_trunc(s_fav[i].cr[c].pass, sizeof(s_fav[i].cr[c].pass), tmp);
        }
    }
    if (ok && o != el) ok = false;      /* 尾部多余字节 ⇒ 结构不对 */

    if (!ok) {
        s_enc_mismatch = true;
        ESP_LOGE("FAV", "密码段结构异常/解密失败(用 %u/%u B, %u 槽), 拒绝标记为已载入",
                 (unsigned)o, (unsigned)el, (unsigned)slots);
    }
    memset(enc, 0, el);                 /* 密文缓冲用完即清 */
    s_enc_loaded = ok;
    return ok;
}
static int fav_hexv(char c){
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
/* 就地修复历史脏数据: 早期 /api/add 没解码, 中文被存成 %E8%AE%BA... */
static void fav_pct_fix(char *s, size_t cap)
{
    if (!s || !s[0] || !strchr(s, '%')) return;
    char out[128]; size_t o = 0;
    for (char *p = s; *p && o + 1 < sizeof(out); p++) {
        if (*p == '%' && fav_hexv(p[1]) >= 0 && fav_hexv(p[2]) >= 0) {
            out[o++] = (char)((fav_hexv(p[1]) << 4) | fav_hexv(p[2]));
            p += 2;
        } else {
            out[o++] = *p;
        }
    }
    out[o] = 0;
    if (o) str_trunc(s, cap, out);
}

static void fav_load(void){
    if (!fav_ensure()) return;                 /* 按需分配 (见 fav_ensure) */
    nvs_handle_t h; memset(s_fav, 0, (size_t)FAV_MAX * sizeof(fav_t)); s_n=0;
    s_enc_loaded = false; s_enc_mismatch = false;   /* ★ R4: 密码已在内存里清空, 必须重新载入才算数 */
    /* ★★ 2026-10-20 必须**先**载分类: 下面解析每条时要用 s_cat_n 判断 cat 是否越界,
     *   放在后面时 s_cat_n 还是初值 4 ⇒ 4/5/6 号分类的网站全被当成越界清成 0
     *   ⇒ "把网站拖到新分类, 重启后又回原分类"。 */
    cats_load();
    /* ★★ 2026-10-20: 先问长度再分配 —— 定长时代的 1+635*256=162KB 根本分配不出来。
     * 内部 RAM 分配 (NVS 读要关 cache, PSRAM 缓冲会 panic)。 */
    size_t sz = 0;
    uint8_t *p = NULL;
    if (nv_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nv_get_blob(h, NVS_DATA, NULL, &sz) == ESP_OK && sz > 0)
            p = heap_caps_malloc(sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        nv_close(h);
    }
    if(p){
        if(nv_open(NVS_NS,NVS_READONLY,&h)==ESP_OK){
            if(nv_get_blob(h,NVS_DATA,p,&sz)==ESP_OK&&sz>=5 &&
               p[0]==0xFA && p[1]==0x56 && (p[2]==0x04 || p[2]==0x05)){
                /* ---------- V4/V5 变长 (V5 多 4 字节 seq, 与密码段对齐) ---------- */
                int n = 0; size_t o = 5;
                if (p[2] == 0x05 && sz >= 9) {
                    s_blob_v5 = true; s_blob_seq = os_rd32le(p + 3);
                    n = p[7] | (p[8] << 8); o = 9;
                } else {
                    s_blob_v5 = false; s_blob_seq = 0;
                    if (sz >= 5) n = p[3] | (p[4]<<8);
                }
                if(n > FAV_MAX) n = FAV_MAX;
                for(int i=0;i<n && o+3<=sz;i++){
                    fav_t *f=&s_fav[i];
                    f->icon=p[o++]; f->cat=p[o++]; f->nc=p[o++];
                    if(f->nc > CR_MAX) f->nc = CR_MAX;
                    #define GETS(field,cap) do{ if(o>=sz) break; int l=p[o++];                         if(l>(int)(cap)-1) l=(int)(cap)-1;                         if(o+(size_t)l>sz) l=(int)(sz-o);                         memcpy(f->field,p+o,l); f->field[l]=0; o+=l; }while(0)
                    GETS(name, sizeof(f->name));
                    GETS(desc, sizeof(f->desc));
                    GETS(url,  sizeof(f->url));
                    for(int c=0;c<f->nc;c++) GETS(cr[c].user, sizeof(f->cr[c].user));
                    #undef GETS
                    if(f->icon >= MAIN_ICON_COUNT) f->icon = 0;
                    if(f->cat  >= s_cat_n) f->cat = 0;
                }
                s_n = n;
                ESP_LOGI("FAV","V4 变长载入 %d 条 (%u B) 分类=%d", s_n, (unsigned)sz, s_cat_n);
            } else if(sz>=1){
                int n=p[0]; if(n>FAV_MAX)n=FAV_MAX;
                /* ★ 2026-10-19: 布局迁移 —— 旧档(无 url)按 fav_old_t 逐字段搬, 不丢数据 */
                if(sz == 1u + sizeof(fav_old_t)*FAV_MAX){
                    fav_old_t *o=(fav_old_t*)&p[1];
                    for(int i=0;i<n;i++){
                        memset(&s_fav[i],0,sizeof(fav_t));
                        s_fav[i].icon=o[i].icon; s_fav[i].cat=o[i].cat;
                        memcpy(s_fav[i].name,o[i].name,sizeof(o[i].name));
                        memcpy(s_fav[i].desc,o[i].desc,sizeof(o[i].desc));
                        s_fav[i].nc=o[i].nc;
                        memcpy(s_fav[i].cr,o[i].cr,sizeof(o[i].cr));
                        if(s_fav[i].icon >= MAIN_ICON_COUNT) s_fav[i].icon = 0;
                    }
                    s_n=n;
                    ESP_LOGI("FAV","布局迁移 v1->v3 (%d 条)", s_n);
                    fav_save();
                } else if(sz == 1u + sizeof(fav_v2_t)*FAV_MAX){
                    fav_v2_t *o=(fav_v2_t*)&p[1];
                    for(int i=0;i<n;i++){
                        memset(&s_fav[i],0,sizeof(fav_t));
                        s_fav[i].icon=o[i].icon; s_fav[i].cat=o[i].cat;
                        memcpy(s_fav[i].name,o[i].name,sizeof(o[i].name));
                        memcpy(s_fav[i].desc,o[i].desc,sizeof(o[i].desc));
                        memcpy(s_fav[i].url, o[i].url, sizeof(o[i].url));
                        s_fav[i].nc=o[i].nc;
                        memcpy(s_fav[i].cr,o[i].cr,sizeof(o[i].cr));
                        if(s_fav[i].icon >= MAIN_ICON_COUNT) s_fav[i].icon = 0;
                    }
                    s_n=n;
                    ESP_LOGI("FAV","布局迁移 v2->v3 (%d 条)", s_n);
                    fav_save();
                } else if (sz == 1u + sizeof(fav_t)*16) {
                    /* ★ 2026-10-20: FAV_MAX 16→32 的老档迁移 (按 16 条读, 存成新布局) */
                    fav_t *arr = (fav_t *)&p[1];
                    for (int i = 0; i < n && i < 16; i++) s_fav[i] = arr[i];
                    s_n = (n > 16) ? 16 : n;
                    ESP_LOGI("FAV", "布局迁移 16→%d 条上限", FAV_MAX);
                    fav_save();
                } else if(sz >= 1u + sizeof(fav_t)*FAV_MAX){
                    fav_t*arr=(fav_t*)&p[1];
                    for(int i=0;i<n;i++){
                        s_fav[i]=arr[i];
                        /* 图标索引随固件重排会失效: 越界一律回退到 0, 避免画出错/越界 */
                        if(s_fav[i].icon >= MAIN_ICON_COUNT) s_fav[i].icon = 0;
                    }
                    s_n=n;
                }
            }
            nv_close(h);
        }
        free(p);
    }
    /* 修历史脏数据 (%XX 未解码) */
    for (int i = 0; i < s_n; i++) {
        fav_pct_fix(s_fav[i].name, sizeof(s_fav[i].name));
        fav_pct_fix(s_fav[i].desc, sizeof(s_fav[i].desc));
        fav_pct_fix(s_fav[i].url,  sizeof(s_fav[i].url));
    }
    for (int i = 0; i < s_cat_n; i++) fav_pct_fix(s_cats[i], CAT_SZ);

    /* ★ 2026-10-19 首次启动: 内置两个常用站点 (bilibili / 本仓库) */
    if (s_n == 0) {
        fav_t *a = &s_fav[0];
        a->icon = (uint8_t)ICON_BILI; a->cat = 0; a->nc = 0;
        snprintf(a->name, sizeof(a->name), "\xe5\x93\x94\xe5\x93\xa9\xe5\x93\x94\xe5\x93\xa9");           /* 哔哩哔哩 */
        snprintf(a->desc, sizeof(a->desc), "\xe5\xbc\xb9\xe5\xb9\x95\xe8\xa7\x86\xe9\xa2\x91\xe7\xbd\x91\xe7\xab\x99"); /* 弹幕视频网站 */

        fav_t *b = &s_fav[1];
        b->icon = (uint8_t)ICON_GITHUB; b->cat = 0; b->nc = 0;
        snprintf(b->name, sizeof(b->name), "GitHub");
        snprintf(b->desc, sizeof(b->desc), "\xe6\x9c\xac\xe6\x9c\xba\xe5\x9b\xba\xe4\xbb\xb6\xe4\xbb\x93\xe5\xba\x93"); /* 本机固件仓库 */

        s_n = 2;
        fav_save();
    }
}


/* ==================== 对外视图 / API ==================== */
static fav_store_view_t s_view;

const fav_store_view_t *fav_store_view(void)
{
    s_view.items        = s_fav;
    s_view.count        = &s_n;
    s_view.cats         = s_cats;
    s_view.cat_count    = &s_cat_n;
    s_view.enc_loaded   = &s_enc_loaded;
    s_view.enc_mismatch = &s_enc_mismatch;
    s_view.importing    = &s_importing;
    return &s_view;
}

bool fav_store_save(void)     { return fav_save(); }
bool fav_store_load_enc(void) { return fav_load_enc(); }
void fav_store_cats_save(void){ cats_save(); }

void fav_store_load(void)
{
    fav_load();
}

void fav_store_scrub(void)
{
    memset(s_encbuf, 0, sizeof(s_encbuf));
    s_enc_loaded = false;
}
