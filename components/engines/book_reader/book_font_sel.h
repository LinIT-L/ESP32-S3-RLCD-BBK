/**
 * book_font_sel.h — 阅读器「字体选择」模块（2026-12-13 从 page_book.c 抽出）
 *
 * 职责：只管**字体来源与加载**，不画任何界面。
 *   · 扫描 TF 卡 /sdcard/fonts 目录下的 .lbf（结果缓存，可强制重扫）
 *   · 下标约定：0 = 内置字体，1..N = TF 字体（与 UI 滚轮顺序一致）
 *   · 应用选择（同步）/ 后台加载大字体（异步，带状态与进度）
 *   · 字号表按**目标字体**给出（内置 16/24/32/48；LBF = 原生 N 与 2N）
 *
 * UI 侧（page_book.c）只负责：滚轮/进度窗渲染 + NVS 持久化（键 ftn/ft/fs）。
 * 上层若要在别处复用（如设置页字体入口），调本模块即可，不用再抄一遍扫描逻辑。
 */
#ifndef BOOK_FONT_SEL_H
#define BOOK_FONT_SEL_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BOOK_FONT_MAX       16     /* 最多扫描的 TF 字体数（与 UI 滚轮上限一致） */
#define BOOK_FONT_NAME_MAX  64
#define BOOK_FONT_PATH_MAX  128

typedef struct {
    char name[BOOK_FONT_NAME_MAX];   /* TF 文件名（内置为空串） */
    char display[24];                /* 中文短名，供 UI 直接显示 */
    bool cached;                     /* 已驻留 ⇒ 切过去不用读卡 */
} book_font_item_t;

/* ---- 列表 ---- */
int  book_font_rescan(void);                 /* 强制重扫 TF，返回 TF 字体数 */
void book_font_invalidate(void);             /* 标脏：下次取列表时再扫（装/卸/拷贝字体后调用） */
int  book_font_count(void);                  /* 含"内置"：1 + TF 数 */
bool book_font_get(int idx, book_font_item_t *out);
int  book_font_find(const char *name);       /* 按文件名找下标；空/未找到 ⇒ 0（内置） */
int  book_font_path(int idx, char *out, size_t cap);   /* 全路径；内置返回 0 且 out="" */

/* ---- 字号 ---- */
int  book_font_sizes(int idx, int *px, int max);   /* 该字体支持的显示字号（px） */
int  book_font_size_px(int idx, int size_idx);     /* 字号档 → 有效 px（越界收敛） */

/* ---- 应用 ---- */
/* 同步应用（选择字体 + 字号档）。TF 字体不可用时**自动回退内置**并返回 false，
 * 调用方据此把 NVS 的 ftn 改回空串。 */
bool book_font_apply(int idx, int size_idx);

/* ---- 异步加载（未缓存的大字体；1~2 秒读卡，不能占 UI 任务）---- */
bool book_font_load_start(int idx);   /* 已缓存/内置/已有任务在跑 ⇒ false（直接 apply 即可） */
int  book_font_load_state(void);      /* 0=空闲 1=加载中 2=成功 3=失败 */
int  book_font_load_percent(void);    /* 0~100，-1=不在加载 */
int  book_font_load_index(void);      /* 成功后要应用的字体下标；否则 -1 */
void book_font_load_clear(void);      /* 收尾：状态与结果归零（UI poll 处理完后调用） */
void book_font_load_cancel(void);     /* 页面退出：作废在飞任务的结果（use-after-free 由 font_book 锁兜底） */

#ifdef __cplusplus
}
#endif

#endif /* BOOK_FONT_SEL_H */
