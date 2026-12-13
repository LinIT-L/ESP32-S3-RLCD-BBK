/**
 * book_font_sel.c — 阅读器「字体选择」模块（2026-12-13 从 page_book.c 抽出）
 *
 * 只做四件事：扫描 TF 字体 / 给字号表 / 同步应用 / 后台加载。
 * 不碰 NVS、不画界面 —— 那两件事分别留给 page_book.c 与 UI 层。
 */
#include "book_font_sel.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

#include "font_book.h"

#define TAG "FONTSEL"

/* TF 字体文件名缓存（PSRAM：16×64B，省内部 RAM） */
EXT_RAM_BSS_ATTR static char s_names[BOOK_FONT_MAX][BOOK_FONT_NAME_MAX];
static int  s_tf_n   = 0;
static bool s_dirty  = true;

int book_font_rescan(void)
{
    s_tf_n = font_book_scan_sd(s_names, BOOK_FONT_MAX);
    if (s_tf_n < 0) s_tf_n = 0;
    s_dirty = false;
    ESP_LOGI(TAG, "TF 字体扫描: %d 个", s_tf_n);
    return s_tf_n;
}

void book_font_invalidate(void) { s_dirty = true; }

int book_font_count(void)
{
    if (s_dirty) book_font_rescan();
    return s_tf_n + 1;                 /* +1 = 内置 */
}

static int tf_index(int idx)
{
    if (s_dirty) book_font_rescan();
    int fi = idx - 1;
    return (fi >= 0 && fi < s_tf_n) ? fi : -1;
}

bool book_font_get(int idx, book_font_item_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (idx <= 0) {
        snprintf(out->display, sizeof(out->display), "内置字体");
        out->cached = true;
        return true;
    }
    int fi = tf_index(idx);
    if (fi < 0) return false;
    snprintf(out->name, sizeof(out->name), "%s", s_names[fi]);
    font_book_short_name(s_names[fi], out->display, sizeof(out->display));
    char p[BOOK_FONT_PATH_MAX];
    book_font_path(idx, p, sizeof(p));
    out->cached = font_book_is_cached(p);
    return true;
}

int book_font_find(const char *name)
{
    if (!name || !name[0]) return 0;
    if (s_dirty) book_font_rescan();
    for (int i = 0; i < s_tf_n; i++)
        if (strcmp(s_names[i], name) == 0) return i + 1;
    return 0;
}

int book_font_path(int idx, char *out, size_t cap)
{
    if (!out || cap == 0) return 0;
    out[0] = 0;
    int fi = tf_index(idx);
    if (fi < 0) return 0;
    snprintf(out, cap, "/sdcard/fonts/%s", s_names[fi]);
    return (int)strlen(out);
}

int book_font_sizes(int idx, int *px, int max)
{
    char p[BOOK_FONT_PATH_MAX];
    book_font_path(idx, p, sizeof(p));
    int n = font_book_size_options_for(p, px, max);
    return (n > 0) ? n : 0;
}

int book_font_size_px(int idx, int size_idx)
{
    char p[BOOK_FONT_PATH_MAX];
    book_font_path(idx, p, sizeof(p));
    return font_book_size_px_for(p, size_idx);
}

bool book_font_apply(int idx, int size_idx)
{
    char p[BOOK_FONT_PATH_MAX];
    book_font_path(idx, p, sizeof(p));
    if (p[0]) {
        if (font_book_select_file(p)) return true;
        ESP_LOGW(TAG, "字体不可用 %s: %s → 回退内置", p, font_book_error());
        font_book_select_embedded(0, font_book_size_px_for("", size_idx));
        return false;
    }
    font_book_select_embedded(0, font_book_size_px_for("", size_idx));
    return true;
}

/* ---------------- 后台加载 ---------------- */
static volatile int s_st   = 0;      /* 0 空闲 / 1 加载中 / 2 成功 / 3 失败 */
static volatile int s_gen  = 0;      /* 代次：页面退出后作废在飞结果 */
static int  s_load_idx = -1;         /* 正在加载的下标 */
static int  s_done_idx = -1;         /* 成功的下标 */
static char s_load_path[BOOK_FONT_PATH_MAX];

static void load_task(void *arg)
{
    int gen = (int)(intptr_t)arg;
    bool ok = font_book_select_file(s_load_path);
    if (gen == s_gen) {
        if (ok) { s_done_idx = s_load_idx; s_st = 2; }
        else    { s_st = 3; }
    } else {
        s_st = 0;      /* 页面已退出：不回报，避免下一轮被当成"刚加载好" */
    }
    vTaskDelete(NULL);
}

bool book_font_load_start(int idx)
{
    char p[BOOK_FONT_PATH_MAX];
    if (book_font_path(idx, p, sizeof(p)) == 0) return false;   /* 内置 */
    if (font_book_is_cached(p)) return false;                   /* 已缓存 ⇒ 同步即可 */
    if (s_st == 1) return false;                                /* 已有一次在跑 */
    snprintf(s_load_path, sizeof(s_load_path), "%s", p);
    s_load_idx = idx;
    s_done_idx = -1;
    s_st = 1;
    if (xTaskCreatePinnedToCore(load_task, "fontload", 4096,
                                (void *)(intptr_t)s_gen, 2, NULL, 0) != pdPASS) {
        s_st = 0;
        return false;
    }
    return true;
}

int  book_font_load_state(void)   { return s_st; }
int  book_font_load_percent(void) { return font_book_load_percent(); }
int  book_font_load_index(void)   { return (s_st == 2) ? s_done_idx : -1; }

void book_font_load_clear(void)
{
    s_st = 0;
    s_done_idx = -1;
    s_load_idx = -1;
}

void book_font_load_cancel(void)
{
    s_gen++;
    if (s_st == 1) s_st = 0;
    s_done_idx = -1;
}
