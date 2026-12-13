/**
 * fav_store.h — 收藏数据层（2026-12-13 从 page_fav.c 抽出）
 *
 * 职责：收藏条目/分类的内存模型、NVS 编解码、密码段 AES-GCM、首次内置站点。
 * 不含任何 UI：页面通过 fav_store_view() 拿数组指针直接编辑，改完调 fav_store_save()。
 *
 * ⚠ 数据格式（NVS 命名空间 linfav，键 blob/enc/categories/catn）与历史版本一字节不变，
 *   老存档必须继续可读；改这里前先看 page_fav 的迁移分支（v1/v2/16 条/V4/V5）。
 */
#ifndef FAV_STORE_H
#define FAV_STORE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FAV_MAX 256   /* 变长存储后 256 条约 15KB (定长 635B/条 撑不住) */
#define CR_MAX  10

#define FAV_URL_SZ  56
#define FAV_NAME_SZ 24
#define FAV_DESC_SZ 32

/* 分类上限 = os_pane 左栏槽位数（os_pane.h: char folders[24][64]） */
#define CAT_MAX 24
#define CAT_SZ  25   /* 8 个汉字(UTF8 3B) + 1 */

typedef struct { char user[26]; char pass[26]; } cred_t;

typedef struct {
    uint8_t icon; uint8_t cat;
    char name[FAV_NAME_SZ]; char desc[FAV_DESC_SZ];
    char url[FAV_URL_SZ];
    uint8_t nc;
    cred_t cr[CR_MAX];
} fav_t;

/* 历史布局（只用于导入旧归档 / sizeof 判定，切勿再写入 NVS） */
typedef struct {
    uint8_t icon; uint8_t cat;
    char name[14]; char desc[20];
    uint8_t nc;
    cred_t cr[CR_MAX];
} fav_old_t;

typedef struct {
    uint8_t icon; uint8_t cat;
    char name[14]; char desc[20];
    char url[FAV_URL_SZ];
    uint8_t nc;
    cred_t cr[CR_MAX];
} fav_v2_t;

/* 只读视图：指针归数据层所有，页面可直接改内容（改完自行保存） */
typedef struct {
    fav_t       *items;          /* 条目数组（惰性分配，未 load 前可能为 NULL） */
    int         *count;          /* 有效条目数 */
    char       (*cats)[CAT_SZ];  /* 分类名数组 */
    int         *cat_count;      /* 分类数 */
    volatile bool *enc_loaded;   /* 密码段是否已解密到内存（false 时禁止保存） */
    volatile bool *enc_mismatch; /* 密码段与条目版本不一致（需重新导入备份） */
    volatile bool *importing;    /* 导入进行中：禁止落盘 */
} fav_store_view_t;

const fav_store_view_t *fav_store_view(void);

void fav_store_load(void);        /* NVS → 内存（含分类、V1..V5 迁移、首次内置站点） */
bool fav_store_save(void);        /* 内存 → NVS（失败必须让上层提示用户） */
bool fav_store_load_enc(void);    /* 解出密码段（需已解锁 applock） */
void fav_store_cats_save(void);   /* 只保存分类 */
void fav_store_scrub(void);       /* 退出页面：清密码段缓冲与已载入标记 */

#ifdef __cplusplus
}
#endif

#endif /* FAV_STORE_H */
