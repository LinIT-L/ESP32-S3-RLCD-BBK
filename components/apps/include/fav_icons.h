/**
 * fav_icons.h — 收藏夹条目图标存储（2026-12-13 从 page_fav.c 抽出）
 *
 * 每个收藏一条 32×32 1bpp 位图（128B），存 TF 卡 /sdcard/fav_icons/iNNN.bin。
 * 旧版本存 NVS("linfav"/imgNNN)：首次有卡时一次性迁移，迁移后不再回读旧键。
 * 整块与收藏数据无关，页面/网页/备份只需这 5 个入口。
 */
#ifndef FAV_ICONS_H
#define FAV_ICONS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FAV_ICON_BYTES 128   /* 32×32 1bpp */
#define FAV_ICON_MAX   256   /* 与收藏表容量一致（page_fav 的 FAV_MAX） */

bool fav_icon_get(int gi, uint8_t *out);
bool fav_icon_set(int gi, const uint8_t *bmp);
void fav_icon_del(int gi);

/* 一次性把旧 NVS 图标搬到 TF（无卡/已迁移则立即返回） */
void fav_icons_migrate(void);

/* 进页面/换卡后作废探测缓存（下次调用重新判断卡与迁移状态） */
void fav_icons_invalidate(void);

#ifdef __cplusplus
}
#endif

#endif /* FAV_ICONS_H */
