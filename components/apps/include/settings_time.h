/**
 * settings_time.h — 设置页「日期/时间」与「壁纸时间/关机时间」（2026-12-13 抽出）
 *
 * 实现见 apps/settings_time.c。两块都用滚轮弹窗：
 *   · settings_time_open_datetime(mode)  日期/时间 3 列滚轮（mode 0=日期 1=时间 2=合并: 先日期后时间），确认即写 RTC
 *   · settings_time_open_wp_min()    壁纸时间（NVS os_wp/min）
 *   · settings_time_open_shut_min()  关机时间（NVS os_wp/wp_shut）
 *
 * 睡眠策略弹窗仍由 page_settings 持有，重构时通过 settings_menu.h 的
 * settings_menu_open_sleepgrp() 回调重建，避免模块间直接互相依赖。
 */
#ifndef SETTINGS_TIME_H
#define SETTINGS_TIME_H

#include "os.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void settings_time_open_datetime(ui_ctx_t *ctx, int mode);   /* mode: 0=日期 1=时间 2=调整时间(日期→时间合并) */
void settings_time_open_wp_min(ui_ctx_t *ctx);
void settings_time_open_shut_min(ui_ctx_t *ctx);

/* 当前生效值（分钟，0=不进入/不关机）与时长文本（"N分"/"N小时"） */
int  settings_time_wp_min(void);
int  settings_time_shut_min(void);
void settings_time_fmt_span(int mins, char *out, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* SETTINGS_TIME_H */
