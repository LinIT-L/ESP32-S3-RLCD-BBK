/**
 * book_settings.c — 书库「阅读优化」设置（实现见 book_settings.h）
 *
 * 2026-12-13 从 page_book.c 整块搬出：原文件 969 行里有 ~570 行是设置状态/滚轮弹窗/
 * 字体进度窗，与书架/旋转逻辑混在一起。搬出后行为不变（NVS 键、默认值、UI 全部照旧）。
 */
#include "book_settings.h"

#include <stdio.h>
#include <string.h>

#include "ui_common.h"
#include "book_reader.h"
#include "font_book.h"
#include "book_font_sel.h"

#include "input.h"
#include "nv.h"
#include "svc_cfg.h"
#include "esp_log.h"

#define TAG "BSET"
#define BNS "os_book"

/* 默认值: 字号 24px / 进度开 / 中等边距 / 标准行高·字距 / 缩进开 / 旋转「左」/ 震动开 */
static book_settings_t s_st = {
    .fontsize = 1,
    .font     = 0,
    .pagenum  = 1,
    .margin   = 1,
    .lineh    = 1,
    .gap      = 1,
    .indent   = 1,
    .rot      = 2,
    .vib      = 1,
};

book_settings_t *book_settings(void) { return &s_st; }

static int  bset_size_reader_idx(void);   /* 前置: 字号档 → 阅读器内部档位 */
static void bset_apply_internal(void);

/* ================= NVS ================= */
void book_settings_load(void) {
    nvs_handle_t h;
    if (nv_open(BNS, NVS_READONLY, &h) != ESP_OK) return;
    int32_t v;
    /* 字号 0..3 = 16/24/32/48。旧存档只有 0..2，语义不变，天然兼容。 */
    if (nv_get_i32(h, "fs", &v) == ESP_OK)
        s_st.fontsize = (v < 0) ? 1 : (v > 3) ? 3 : (int)v;
    /* 字体: 以文件名 ftn 为准（空=内置）。ft 只作旧档兼容标记 —— 老版本只存了
     * 一个序号，序号没法反查是哪个文件，只能退回内置，不能瞎猜。 */
    {
        char nm[64] = {0};
        size_t nl = sizeof(nm);
        if (nv_get_str(h, "ftn", nm, &nl) == ESP_OK && nm[0]) {
            snprintf(s_st.tfname, sizeof(s_st.tfname), "%.63s", nm);
            s_st.font = 1;
        } else {
            s_st.tfname[0] = 0;
            s_st.font = 0;
        }
    }
    if (nv_get_i32(h, "pn", &v) == ESP_OK && v >= 0 && v <= 1) s_st.pagenum = (int)v;
    if (nv_get_i32(h, "mg", &v) == ESP_OK && v >= 0 && v <= 2) s_st.margin = (int)v;
    if (nv_get_i32(h, "lh", &v) == ESP_OK && v >= 0 && v <= 2) s_st.lineh = (int)v;
    if (nv_get_i32(h, "gp", &v) == ESP_OK && v >= 0 && v <= 2) s_st.gap = (int)v;
    if (nv_get_i32(h, "in", &v) == ESP_OK && v >= 0 && v <= 1) s_st.indent = (int)v;
    if (nv_get_i32(h, "rt", &v) == ESP_OK && v >= 0 && v <= 3) s_st.rot = (int)v;
    if (nv_get_i32(h, "vb", &v) == ESP_OK && v >= 0 && v <= 1) s_st.vib = (int)v;
    /* ★ 2026-10-24 linit: 阅读旋转方向**默认改成「左」**。
     *   老存档里可能存着别的方向(rt)，这里做一次性迁移: 没有 rot_ver 的旧档
     *   统一切成 2(左) 并写 rot_ver=1; 之后用户自己转的方向照常保存、不再覆盖。 */
    if (nv_get_i32(h, "rot_ver", &v) != ESP_OK) {
        s_st.rot = 2;
    }
    nv_close(h);
}

void book_settings_save(void) {
    /* ★ 2026-11-29 NVS 规范化: 10 个键(含字体文件名 ftn) 合并成**一次 open + 一次 commit**。
     *   原来是 9 次 svc_cfg_set_i32 + 1 次独立 open/commit/close = 10 次 flash 事务。
     *   键名与类型完全不变。 */
    svc_cfg_txn_t t;
    if (svc_cfg_begin(&t, BNS) != ESP_OK) return;
    svc_cfg_put_i32(&t, "fs", s_st.fontsize);
    svc_cfg_put_i32(&t, "ft", s_st.font);
    /* 字体以文件名持久化：阅读器内「字体选择」写同一组键，保证两边状态一致 */
    svc_cfg_put_str(&t, "ftn", s_st.tfname);
    svc_cfg_put_i32(&t, "pn", s_st.pagenum);
    svc_cfg_put_i32(&t, "mg", s_st.margin);
    svc_cfg_put_i32(&t, "lh", s_st.lineh);
    svc_cfg_put_i32(&t, "gp", s_st.gap);
    svc_cfg_put_i32(&t, "in", s_st.indent);
    svc_cfg_put_i32(&t, "rt", s_st.rot);
    svc_cfg_put_i32(&t, "vb", s_st.vib);
    svc_cfg_put_i32(&t, "rot_ver", 1);   /* 迁移标记: 默认方向已定为「左」 */
    svc_cfg_commit(&t);
}

void book_settings_apply(void) { bset_apply_internal(); }

static void bset_apply_internal(void) {
    int style = 0;                                   /* 内置字体只有一套（宋体），style 不再分仿宋/黑体 */
    /* 字体应用收敛到模块：TF 字库不可用时模块内部回退内置并返回 false，
     * 这里把 NVS 记录一并改回内置，避免每次开书都白试一次。 */
    int fidx = book_font_find(s_st.tfname);
    bool dropped = false;
    if (s_st.tfname[0] && fidx == 0) {   /* 记录里有文件名，但卡上已经找不到 ⇒ 视为已删 */
        s_st.font = 0;
        s_st.tfname[0] = 0;
        dropped = true;
    }
    if (!book_font_apply(fidx, s_st.fontsize) || dropped) {
        s_st.font = 0;
        s_st.tfname[0] = 0;
        book_settings_save();
    }
    book_reader_set_settings(false, 1, false, s_st.pagenum != 0, s_st.rot,
                             style, bset_size_reader_idx(), s_st.margin, s_st.lineh,
                             s_st.gap, s_st.indent);
    /* ★ 2026-11-22: 阅读页震动开关 (只影响阅读器内的点按/翻页反馈) */
    book_reader_set_page_vib(s_st.vib != 0);
}

/* ================= 显示名 ================= */
/* 字号表按**当前选中字体**的真实规格给（内置 16/24/32/48；LBF = 原生 N 与 2N）。 */
static const char *bset_fs_name(void) {
    static char b[10];
    snprintf(b, sizeof(b), "%dpx", book_font_size_px(book_font_find(s_st.tfname), s_st.fontsize));
    return b;
}
/* → 阅读器档位。两边现在是**同一套** 0..3 = 16/24/32/48，直接透传。
 * ⚠ 旧实现查的是 {0,2,4}，而阅读器把档位夹在 0..3 ⇒ 32px 档(4) 被夹成 3(24px)，
 *   菜单写 32、实际画 24。现在档位一一对应，不再有夹值。 */
static int bset_size_reader_idx(void) {
    /* 档位 = 当前字体字号表里的下标；越界由阅读器按"最大合法档"收敛
     * （font_book_size_px_at），不会再出现"菜单 32、实际 24"。 */
    return (s_st.fontsize < 0) ? 0 : s_st.fontsize;
}
static const char *bset_font_name(void) {
    /* 2026-10-31: 也走中文短名, 与滚轮/阅读器菜单保持一致（短名由模块给出） */
    static book_font_item_t it;
    if (s_st.tfname[0] && book_font_get(book_font_find(s_st.tfname), &it))
        return it.display;
    return "\xe5\x86\x85\xe7\xbd\xae\xe5\xad\x97\xe4\xbd\x93";   /* 内置字体 */
}
static const char *bset_on_off(int v) { return v ? "\xe5\xbc\x80" : "\xe5\x85\xb3"; } /* 开/关 */
static const char *bset_mg_name(void) {
    switch (s_st.margin) { case 0: return "\xe6\x94\xb6\xe7\xaa\x84"; /*收窄*/ case 2: return "\xe5\x8a\xa0\xe5\xae\xbd"; /*加宽*/ default: return "\xe4\xb8\xad\xe7\xad\x89"; /*中等*/ }
}
static const char *bset_lh_name(void) {
    switch (s_st.lineh) { case 0: return "\xe7\xb4\xa7\xe5\x87\x91"; /*紧凑*/ case 2: return "\xe5\xae\xbd\xe6\x9d\xbe"; /*宽松*/ default: return "\xe6\xa0\x87\xe5\x87\x86"; /*标准*/ }
}
static const char *bset_gap_name(void) {
    switch (s_st.gap) { case 0: return "\xe7\xb4\xa7\xe5\x87\x91"; /*紧凑*/ case 2: return "\xe5\xae\xbd\xe6\x9d\xbe"; /*宽松*/ default: return "\xe6\xa0\x87\xe5\x87\x86"; /*标准*/ }
}
static const char *bset_rot_name(void) {
    switch (s_st.rot) { case 1: return "\xe4\xb8\x8b"; /*下*/ case 2: return "\xe5\xb7\xa6"; /*左*/ case 3: return "\xe5\x8f\xb3"; /*右*/ default: return "\xe4\xb8\x8a"; /*上*/ }
}

/* 旋转方向: 上(0)->左(2)->下(1)->右(3) (逆时针 90°) */
static int bset_rot_next(int rot) {
    static const int seq[4] = { 0, 2, 1, 3 };   /* 上->左->下->右 (逆时针 90°) */
    int i = 0;
    while (i < 4 && seq[i] != (rot & 3)) i++;
    return seq[(i + 1) & 3];
}
static const char *bset_item_name(int idx) {
    switch (idx) {
    case 0: return "\xe5\xad\x97\xe5\x8f\xb7\xef\xbc\x9a";                          /* 字号： */
    case 1: return "\xe5\xad\x97\xe4\xbd\x93\xef\xbc\x9a";                          /* 字体： */
    case 2: return "\xe8\xbf\x9b\xe5\xba\xa6\xef\xbc\x9a";                          /* 进度： */
    case 3: return "\xe8\xbe\xb9\xe8\xb7\x9d\xef\xbc\x9a";                          /* 边距： */
    case 4: return "\xe8\xa1\x8c\xe9\xab\x98\xef\xbc\x9a";                          /* 行高： */
    case 5: return "\xe5\xad\x97\xe8\xb7\x9d\xef\xbc\x9a";                          /* 字距： */
    case 6: return "\xe7\xbc\xa9\xe8\xbf\x9b\xef\xbc\x9a";                          /* 缩进： */
    case 7: return "\xe9\x9c\x87\xe5\x8a\xa8\xef\xbc\x9a";                          /* 震动： */
    default: return "\xe6\x97\x8b\xe8\xbd\xac\xef\xbc\x9a";                        /* 旋转： */
    }
}
static const char *bset_item_value(int idx) {
    switch (idx) {
    case 0: return bset_fs_name();
    case 1: return bset_font_name();
    case 2: return bset_on_off(s_st.pagenum);
    case 3: return bset_mg_name();
    case 4: return bset_lh_name();
    case 5: return bset_gap_name();
    case 6: return bset_on_off(s_st.indent);
    case 7: return bset_on_off(s_st.vib);       /* 震动开关 (2026-11-22) */
    default: return bset_rot_name();
    }
}

/* 右栏: 名称贴左 + 数值贴右 (选中整行反色)。行高 32 / 反色块 30 与原实现一致。
 * ⚠ 不要再改回"补全角空格 + 整块居中" —— 那必然重新出现右侧大片空白。 */
void book_settings_render(ui_ctx_t *ctx, os_pane_t *p, int rx0, int rx1,
                          int list_y, int list_bottom, int top_row, int off_mod) {
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return;
    const int pad    = 8;                 /* 与栏边留 8px, 不贴死分割线 */
    const int x_name = rx0 + pad;
    const int x_right = rx1 - pad;
    for (int i = 0; i < p->settings_count; i++) {
        int idx = top_row + i;
        if (idx >= p->settings_count) break;
        int row_y = list_y + i * 32 - off_mod;   /* 平滑跟手滚动 (游戏菜单同款) */
        if (row_y + 32 < list_y || row_y >= list_bottom) continue;
        bool sel = (p->focus == 1 && idx == p->sel_item);
        if (sel) fill_rect(lcd, rx0, row_y, rx1, row_y + 30, ST7305_COLOR_BLACK);
        draw_text(lcd, x_name, row_y + 4, bset_item_name(idx), sel);
        const char *val = bset_item_value(idx);
        int vx = x_right - text_width(val);
        /* 名称最宽 4 字(96px): 数值至少离名称右沿 8px, 极窄栏位下宁可右侧截止也不叠字 */
        int vx_min = x_name + 4 * 24 + 8;
        if (vx < vx_min) vx = vx_min;
        draw_text(lcd, vx, row_y + 4, val, sel);
    }
}

/* ==== 自适应滚轮弹窗 (字号/字体): 尺寸随内容伸缩, 单列纵向循环滚动 ==== */
#define BS_WHEEL_SIDE  2
#define BS_WHEEL_STEP  30
static const char *s_wheel_opts[24];   /* 选项文字 (UTF-8) */
static int   s_wheel_n = 0;
static int   s_wheel_idx = 0;
static void (*s_wheel_commit)(void);   /* 确认提交回调 */

/* 自适应几何: 宽=最长选项+边距, 高=可见行+按钮区, 均夹在屏幕内 */
static void bset_wheel_geom(int *bx, int *by, int *W, int *H) {
    int mw = 44;
    for (int i = 0; i < s_wheel_n; i++) {
        int tw = text_width(s_wheel_opts[i]);
        if (tw > mw) mw = tw;
    }
    int w = mw + 48;
    if (w < 140) w = 140;
    if (w > ui_screen_w() - 12) w = ui_screen_w() - 12;
    int h = (2 * BS_WHEEL_SIDE + 1) * BS_WHEEL_STEP + 50;
    if (h < 150) h = 150;
    if (h > ui_screen_h() - 12) h = ui_screen_h() - 12;
    *W = w; *H = h;
    *bx = (ui_screen_w() - w) / 2;
    *by = (ui_screen_h() - h) / 2;
}

/* 按像素宽截断 UTF-8 文本 (至少保留 1 个完整字符) */
static void bset_wheel_fit(const char *s, int maxw, char *out, size_t n) {
    size_t w = 0;
    int i = 0;
    while (s[i] && i + 1 < (int)n) {
        unsigned char c = (unsigned char)s[i];
        int cl = (c < 0x80) ? 1 : ((c & 0xF0) == 0xE0) ? 3 : ((c & 0xE0) == 0xC0) ? 2 : 4;
        int cw = (c < 0x80) ? font_book_ascii_w() : font_book_cell_w();
        if (w > 0 && w + (size_t)cw > (size_t)maxw) break;
        for (int k = 0; k < cl && s[i + k] && (int)w + k + 1 < (int)n; k++) out[w++] = s[i + k];
        i += cl;
    }
    out[w] = 0;
}

static bool bset_wheel_render(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)d; (void)ud;
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return true;
    int bx, by, W, H; bset_wheel_geom(&bx, &by, &W, &H);
    fill_rect(lcd, bx, by, bx + W - 1, by + H - 1, ST7305_COLOR_WHITE);
    for (int k = 0; k < 2; k++) {
        draw_hline(lcd, bx + k, bx + W - 1 - k, by + k, ST7305_COLOR_BLACK);
        draw_hline(lcd, bx + k, bx + W - 1 - k, by + H - 1 - k, ST7305_COLOR_BLACK);
        draw_vline(lcd, bx + k, by + k, by + H - 1 - k, ST7305_COLOR_BLACK);
        draw_vline(lcd, bx + W - 1 - k, by + k, by + H - 1 - k, ST7305_COLOR_BLACK);
    }
    const int bbt = by + H - 2 - 44;   /* 底部按钮区顶 */
    const int cy = by + 2 + (bbt - (by + 2)) / 2;
    const int y0 = cy - 13;
    int ccx = bx + W / 2;
    int n = s_wheel_n; if (n < 1) n = 1;
    char tmp[40];
    for (int k = -BS_WHEEL_SIDE; k <= BS_WHEEL_SIDE; k++) {
        if (k == 0) continue;
        int idx = (s_wheel_idx + k + n * 4) % n;
        bset_wheel_fit(s_wheel_opts[idx], W - 24, tmp, sizeof(tmp));
        draw_text(lcd, ccx - text_width(tmp) / 2, y0 + k * BS_WHEEL_STEP, tmp, false);
    }
    /* 当前值黑框反色 */
    bset_wheel_fit(s_wheel_opts[s_wheel_idx], W - 24, tmp, sizeof(tmp));
    int vw = text_width(tmp);
    fill_rect(lcd, ccx - vw / 2 - 4, y0 - 3, ccx + vw / 2 + 3, y0 + 25, ST7305_COLOR_BLACK);
    draw_text(lcd, ccx - vw / 2, y0, tmp, true);
    /* 底部 确认/取消 */
    draw_hline(lcd, bx + 2, bx + W - 1 - 2, bbt, ST7305_COLOR_BLACK);
    int mid = bx + W / 2;
    draw_vline(lcd, mid, bbt, by + H - 1 - 2, ST7305_COLOR_BLACK);
    int ty = bbt + 10;
    draw_text(lcd, bx + W / 4 - text_width("\xe7\xa1\xae\xe8\xae\xa4") / 2, ty, "\xe7\xa1\xae\xe8\xae\xa4", false);   /* 确认 */
    draw_text(lcd, bx + W * 3 / 4 - text_width("\xe5\x8f\x96\xe6\xb6\x88") / 2, ty, "\xe5\x8f\x96\xe6\xb6\x88", false);  /* 取消 */
    return true;
}

static bool bset_wheel_key(ui_ctx_t *ctx, os_dlg_stack_t *d, os_action_t a, void *ud) {
    (void)d; (void)ud;
    int n = s_wheel_n; if (n < 1) n = 1;
    switch (a) {
    case OS_ACTION_UP:   s_wheel_idx = (s_wheel_idx + 1) % n; ctx->needs_redraw = true; return true;
    case OS_ACTION_DOWN: s_wheel_idx = (s_wheel_idx + n - 1) % n; ctx->needs_redraw = true; return true;
    case OS_ACTION_CONFIRM: if (s_wheel_commit) s_wheel_commit(); os_dialog_pop(ctx); return true;
    default: return false;   /* BACK → 默认取消 */
    }
}

static void bset_wheel_poll(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)d; (void)ud;
    int tx, ty;
    static int s_w_last = -1, s_w_acc = 0;
    if (input_get_touch_pos(&tx, &ty)) {
        /* ★ 2026-11-22: input_get_touch_pos() 返回的就是**已按 s_screen_rot 旋转的
         *   逻辑坐标** (input_poll_touch / input_touch_resample 两个写入者都调了
         *   rotate_screen_coord)。书库现在把旋转交给 input, 所以这里直接使用,
         *   不能再映射一次 —— 否则竖屏滚轮会朝反方向跳。 */
        if (s_w_last < 0) { s_w_last = ty; s_w_acc = 0; }
        else {
            s_w_acc += ty - s_w_last;
            s_w_last = ty;
            int n = s_wheel_n; if (n < 1) n = 1;
            bool changed = false;
            while (s_w_acc <= -BS_WHEEL_STEP) { s_wheel_idx = (s_wheel_idx + 1) % n; s_w_acc += BS_WHEEL_STEP; changed = true; }
            while (s_w_acc >= +BS_WHEEL_STEP) { s_wheel_idx = (s_wheel_idx + n - 1) % n; s_w_acc -= BS_WHEEL_STEP; changed = true; }
            if (changed) ctx->needs_redraw = true;
        }
    } else {
        s_w_last = -1; s_w_acc = 0;
    }
}

static bool bset_wheel_touch(ui_ctx_t *ctx, os_dlg_stack_t *d, int x, int y, void *ud) {
    (void)d; (void)ud;
    int bx, by, W, H; bset_wheel_geom(&bx, &by, &W, &H);
    if (x < bx || x > bx + W - 1 || y < by || y > by + H - 1) return false;
    const int bbt = by + H - 2 - 44;
    if (y >= bbt) {
        int mid = bx + W / 2;
        if (x < mid && s_wheel_commit) s_wheel_commit();
        os_dialog_pop(ctx);
        return true;
    }
    return true;   /* 弹窗内其他区域吞掉 (拖动调值由 poll 处理) */
}

static ui_ctx_t *s_wheel_ctx;   /* 滚轮弹窗的 ctx：commit 回调没有 ctx 参数，靠这个拿 */

static void bset_wheel_push(ui_ctx_t *ctx) {
    s_wheel_ctx = ctx;
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    dlg.no_footer = true;
    dlg.on_render = bset_wheel_render;
    dlg.on_key    = bset_wheel_key;
    dlg.on_poll   = bset_wheel_poll;
    dlg.on_touch  = bset_wheel_touch;
    os_dialog_push(ctx, &dlg);
}

/* 字号：**按当前选中字体动态生成**（内置 16/24/32/48；8px 点阵字体只有 8/16）。
 * 字号表由 book_font_sel 给出 —— 站在书库时 LBF 还没加载也能拿到真实规格。
 * 静态缓冲按条目保存 —— 滚轮长期持有 opts 指针，不能指向临时栈。 */
static char s_size_disp[8][8];
static void bset_wheel_commit_size(void) { s_st.fontsize = s_wheel_idx; book_settings_save(); bset_apply_internal(); }
static void bset_size_wheel_open(ui_ctx_t *ctx) {
    int px[8];
    int n = book_font_sizes(book_font_find(s_st.tfname), px, 8);
    if (n <= 0) { px[0] = 24; n = 1; }
    for (int i = 0; i < n; i++) {
        snprintf(s_size_disp[i], sizeof(s_size_disp[i]), "%dpx", px[i]);
        s_wheel_opts[i] = s_size_disp[i];
    }
    s_wheel_n = n;
    s_wheel_idx = (s_st.fontsize < 0) ? 0 : (s_st.fontsize >= n ? n - 1 : s_st.fontsize);
    s_wheel_commit = bset_wheel_commit_size;
    bset_wheel_push(ctx);
}

/* ★ 2026-11-22: 字体载入进度窗（用户要求"载入字体中 + 进度条"）
 *   进度来自 lbf_open() 的 32KB 分块读（font_book_load_percent()）。
 *   只用内置 16px 字绘制，绝不依赖正在加载的那套字库（否则会取字形死等）。 */
static bool bset_font_wait_render(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud)
{
    (void)ud;
    st7305_handle_t *lcd = ctx->lcd;
    const int w = 264, h = 116;
    int x = (UI_SCREEN_W - w) / 2, y = (UI_SCREEN_H - h) / 2;

    fill_rect(lcd, x, y, x + w - 1, y + h - 1, ST7305_COLOR_WHITE);
    draw_dialog_frame(lcd, x, y, w, h, 2);
    ui_text16c(lcd, x + w / 2, y + 10, d->title, false);

    int pct = font_book_load_percent();
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    int bx = x + 24, by = y + 40, bw = w - 48, bh = 18;
    draw_rect_outline(lcd, bx, by, bx + bw - 1, by + bh - 1, ST7305_COLOR_BLACK);
    int inner = bw - 4;
    int fillw = inner * pct / 100;
    if (fillw > 0)
        fill_rect(lcd, bx + 2, by + 2, bx + 2 + fillw - 1, by + bh - 3, ST7305_COLOR_BLACK);

    char buf[32];
    snprintf(buf, sizeof(buf), "载入字体 %d%%", pct);
    ui_text16c(lcd, x + w / 2, by + bh + 6, buf, false);
    return true;      /* 已消费：不走默认列表渲染 */
}

static bool bset_font_wait_key(ui_ctx_t *ctx, os_dlg_stack_t *d, os_action_t a, void *ud)
{
    (void)ctx; (void)d; (void)a; (void)ud;
    return true;      /* 加载中吞掉按键：中途退出会留下半加载状态 */
}

/* 加载完成收尾：应用字体设置 + 关提示窗（在 UI 任务里执行，安全） */
static void bset_commit_font_index(int idx);
static void bset_font_wait_poll(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud)
{
    (void)d; (void)ud;
    int st = book_font_load_state();
    if (st == 1) {                                 /* 还在读卡 */
        ctx->needs_redraw = true;                  /* ★ 进度在动 → 持续重绘 */
        return;
    }
    if (st == 2) {
        bset_commit_font_index(book_font_load_index());
    } else if (st == 3) {
        ESP_LOGW(TAG, "字体加载失败: %s", font_book_error());
    }
    book_font_load_clear();
    os_dialog_pop(ctx);
    ctx->needs_redraw = true;
}

static void bset_font_wait_push(ui_ctx_t *ctx)
{
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    snprintf(dlg.title, sizeof(dlg.title), "字体");
    dlg.count = 1;
    snprintf(dlg.items[0], sizeof(dlg.items[0]), "正在载入字体…");
    dlg.sel = -1;
    dlg.no_footer = true;
    dlg.on_render = bset_font_wait_render;   /* ★ 自绘: 进度条 + 百分比 */
    dlg.on_key    = bset_font_wait_key;      /* ★ 加载中吞按键 */
    dlg.on_poll = bset_font_wait_poll;
    os_dialog_push(ctx, &dlg);
}

/* 字体: 内置 + TF 字库（与阅读器内「字体选择」是同一份状态：都认 NVS 的 ftn）
 * 选择落地统一走这里：写 tfname/font，按目标字体收敛字号档，再 save+apply。 */
static void bset_commit_font_index(int idx)
{
    book_font_item_t it;
    if (!book_font_get(idx, &it)) return;
    if (idx <= 0) {
        s_st.font = 0;
        s_st.tfname[0] = 0;
    } else {
        s_st.font = 1;
        snprintf(s_st.tfname, sizeof(s_st.tfname), "%s", it.name);
    }
    int px[8];
    int cnt = book_font_sizes(idx, px, 8);
    if (cnt > 0 && s_st.fontsize >= cnt) s_st.fontsize = cnt - 1;
    book_settings_save();
    bset_apply_internal();
}

static void bset_wheel_commit_font(void)
{
    int idx = s_wheel_idx;
    book_font_item_t it;
    if (!book_font_get(idx, &it)) return;

    ESP_LOGI(TAG, "字体提交: idx=%d name=%s cached=%d",
             idx, it.name[0] ? it.name : "(内置)", (int)it.cached);

    /* 内置 / 已缓存（最近用过 3 个之内）→ 同步切换，零 IO、无提示 */
    if (idx <= 0 || it.cached) { bset_commit_font_index(idx); return; }

    /* 未缓存 → 模块内部起后台任务读卡，本处只弹进度窗 */
    if (book_font_load_state() == 1) return;      /* 已有一次在跑，忽略连点 */
    ui_ctx_t *ctx = s_wheel_ctx;
    if (!ctx || !book_font_load_start(idx)) {
        /* 没有 UI 上下文 / 任务创建失败 ⇒ 同步加载（会卡 1~2 秒，但至少能切） */
        ESP_LOGW(TAG, "字体: 走同步加载 (ctx=%p)", (void *)ctx);
        bset_commit_font_index(idx);
        return;
    }
    bset_font_wait_push(ctx);                          /* 先把提示画出来 */
}

/* 2026-10-31: 滚轮显示**中文短名**（原来直接列 "fusion8.lbf" 这种文件名）。
 *   短名由 book_font_sel 统一给出，阅读器菜单与滚轮永远一致。
 *   条目结构静态保存 —— 滚轮长期持有 display 指针，不能指向临时栈缓冲。 */
static book_font_item_t s_font_items[BOOK_FONT_MAX + 1];
static void bset_font_wheel_open(ui_ctx_t *ctx) {
    int n = book_font_count();
    if (n > BOOK_FONT_MAX + 1) n = BOOK_FONT_MAX + 1;
    int sel = 0;
    for (int i = 0; i < n; i++) {
        if (!book_font_get(i, &s_font_items[i])) { n = i; break; }
        s_wheel_opts[i] = s_font_items[i].display;
        /* 选中项按**文件名**定位，不按序号 —— 序号会随目录增删错位 */
        if (i > 0 && s_st.tfname[0] && strcmp(s_st.tfname, s_font_items[i].name) == 0) sel = i;
    }
    s_wheel_n = n;
    s_wheel_idx = sel;
    s_wheel_commit = bset_wheel_commit_font;
    bset_wheel_push(ctx);
}

void book_settings_select(ui_ctx_t *ctx, int item) {
    switch (item) {
    case 0: bset_size_wheel_open(ctx); return;    /* 字号(16/24/32/48) → 滚轮 */
    case 1: bset_font_wheel_open(ctx); return;    /* 字体(内置/TF 字库) → 滚轮 */
    case 2: s_st.pagenum ^= 1; break;           /* 显示进度 点击切换 */
    case 3: s_st.margin = (s_st.margin + 1) % 3; break;   /* 边距 点击循环 */
    case 4: s_st.lineh = (s_st.lineh + 1) % 3; break;     /* 行高 点击循环 */
    case 5: s_st.gap = (s_st.gap + 1) % 3; break;         /* 字距 紧凑/标准/宽松 */
    case 6: s_st.indent ^= 1; break;            /* 段落缩进 点击切换 */
    case 7: s_st.vib ^= 1; break;               /* 震动 开↔关 (阅读页点按/翻页反馈) */
    default: s_st.rot = bset_rot_next(s_st.rot); break;   /* 旋转方向 顺时针+90° */
    }
    book_settings_save(); bset_apply_internal();
    ctx->needs_redraw = true;
}
