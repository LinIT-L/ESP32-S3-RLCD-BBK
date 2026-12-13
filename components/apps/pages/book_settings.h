/**
 * book_settings.h — 书库「阅读优化」设置（2026-12-13 从 page_book.c 抽出）
 *
 * 职责：设置项的**唯一状态 + NVS 持久化 + 应用给阅读器 + 右栏渲染 + 滚轮/字体进度窗**。
 *   · NVS 命名空间 os_book，键 fs/ft/ftn/pn/mg/lh/gp/in/rt/vb/rot_ver（与旧版完全一致）
 *   · 字体扫描/字号表/异步加载仍归 book_font_sel（本模块只管"选了哪个"并落盘）
 *   · 滚轮弹窗（字号/字体）与字体载入进度窗都封在这里，页面不用再碰
 *
 * page_book.c 只保留：书库双栏、书架旋转、阅读器开关。
 */
#ifndef BOOK_SETTINGS_H
#define BOOK_SETTINGS_H

#include "os.h"
#include "os_pane.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 右栏设置项数：字号/字体/显示进度/边距/行高/字距/段落缩进/震动/旋转方向 */
#define BOOK_SETTINGS_ITEMS 9

typedef struct {
    int  fontsize;          /* 0..3 → 字体字号表下标 (内置 16/24/32/48) */
    int  font;              /* 0=内置 1=TF（旧档兼容标记，真实选择看 tfname） */
    char tfname[64];        /* 选中的 TF 字库文件名，"" = 内置 */
    int  pagenum;           /* 0=关 1=开 */
    int  margin;            /* 0=窄 1=中 2=宽 */
    int  lineh;             /* 0=紧凑 1=标准 2=宽松 */
    int  gap;               /* 0=紧凑 1=标准 2=宽松 */
    int  indent;            /* 0=关 1=开 */
    int  rot;               /* 0=上 1=下 2=左 3=右 */
    int  vib;               /* 0=关 1=开（阅读页点按/翻页震动） */
} book_settings_t;

/* 读写设置状态（唯一实例） */
book_settings_t *book_settings(void);

void book_settings_load(void);    /* NVS → 状态（进页面 / 阅读器改完旋转后调用） */
void book_settings_save(void);    /* 状态 → NVS（单次事务） */
void book_settings_apply(void);   /* 应用到字体模块与阅读器（含 TF 字体缺失回退） */

/* 右栏渲染：名称贴左 + 数值贴右（选中整行反色），供 os_pane.settings_render 直接用 */
void book_settings_render(ui_ctx_t *ctx, os_pane_t *p, int rx0, int rx1,
                          int list_y, int list_bottom, int top_row, int off_mod);

/* 选中项动作（弹滚轮 / 循环切换），供 os_pane.on_settings_select 直接用 */
void book_settings_select(ui_ctx_t *ctx, int item);

#ifdef __cplusplus
}
#endif

#endif /* BOOK_SETTINGS_H */
