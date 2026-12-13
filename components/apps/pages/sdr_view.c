/**
 * sdr_view.c — 频谱仪渲染层实现 (见 sdr_view.h)
 *
 * 绘制顺序不能换 (1bpp 的关键就在这)：
 *   顶栏 → 刻度 → 网格+本底线 → 谱线 → peak-hold → marker → 频率轴 → 信道条 → 瀑布 → 底栏菜单
 *   网格在谱线**之前** → 谱线自动盖住网格
 *   marker 在谱线**之后** → 点线压在谱线上也看得见
 */
#include "os_app_api.h"
#include "sdr_view.h"

#include <stdio.h>
#include <string.h>

/* ============================ 量程 ============================ */

static float s_bot = -100.0f, s_top = 0.0f;

void  sdrv_range_set(float bot_db, float top_db) { s_bot = bot_db; s_top = top_db; }
float sdrv_range_top(void) { return s_top; }
float sdrv_range_bot(void) { return s_bot; }

/* ============================ 小工具 ============================ */

int sdrv_ascii_w(const char *s)
{
    int w = 0;
    for (const uint8_t *p = (const uint8_t *)s; *p; ) {
        if (*p < 0x80) { w += 8; p += 1; }
        else if ((*p & 0xE0) == 0xC0) { w += 16; p += 2; }
        else if ((*p & 0xF0) == 0xE0) { w += 16; p += 3; }
        else { w += 16; p += 4; }
    }
    return w;
}

void sdrv_ascii(st7305_handle_t *lcd, int x, int y, const char *s, bool inv)
{
    for (const char *p = s; *p; p++, x += 8) draw_ascii_small(lcd, x, y, *p, inv);
}

void sdrv_ascii_center(st7305_handle_t *lcd, int cx, int y, const char *s, bool inv)
{
    int w = sdrv_ascii_w(s);
    int x = cx - w / 2;
    if (x < 0) x = 0;
    if (x + w > SDRV_W) x = SDRV_W - w;
    sdrv_ascii(lcd, x, y, s, inv);
}

/* 16px 中英混排, 在 [x0,x1] 内居中 */

static void dotted_hline(st7305_handle_t *lcd, int x0, int x1, int y, int on, int period)
{
    for (int x = x0; x <= x1; x++)
        if ((x % period) < on) ui_draw_pixel(lcd, x, y, ST7305_COLOR_BLACK);
}

/* ============================ 坐标换算 ============================ */

int sdrv_y_of_db(float db)
{
    float t = (db - s_bot) / (s_top - s_bot);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return SDRV_PLOT_Y1 - (int)(t * (float)(SDRV_PLOT_Y1 - SDRV_PLOT_Y0) + 0.5f);
}

int sdrv_x_of_mhz(float mhz, unsigned center_mhz, float span_mhz)
{
    float f0 = (float)center_mhz - span_mhz * 0.5f;
    float t  = (mhz - f0) / span_mhz;
    int   x  = SDRV_PLOT_X0 + (int)(t * (float)(SDRV_PLOT_W - 1) + 0.5f);
    if (x < SDRV_PLOT_X0) x = SDRV_PLOT_X0;
    if (x > SDRV_PLOT_X1) x = SDRV_PLOT_X1;
    return x;
}

float sdrv_mhz_of_x(int x, unsigned center_mhz, float span_mhz)
{
    float f0 = (float)center_mhz - span_mhz * 0.5f;
    return f0 + (float)(x - SDRV_PLOT_X0) * span_mhz / (float)(SDRV_PLOT_W - 1);
}

float sdrv_mhz_of_col(int idx, unsigned center_mhz, float span_mhz)
{
    return sdrv_mhz_of_x(SDRV_PLOT_X0 + idx, center_mhz, span_mhz);
}

int sdrv_axis_ticks(float span_mhz)
{
    int n = (int)(span_mhz / (float)SDRV_TICK_STEP_MHZ + 0.5f) + 1;
    if (n < 2) n = 2;
    if (n > 17) n = 17;
    return n;
}

int sdrv_axis_tick_x(int i, int n)
{
    if (n < 2) return SDRV_PLOT_X0;
    return SDRV_PLOT_X0 + (int)((long)i * (SDRV_PLOT_W - 1) / (n - 1));
}

/* ============================ ② 谱图 ============================ */

static const int s_tick_rel[4] = { 60, 40, 20, 0 };
static int tick_y(int i) { return sdrv_y_of_db(s_top - (float)(60 - s_tick_rel[i])); }

void sdrv_draw_scale(st7305_handle_t *lcd)
{
    /* ★ 2026-10-15 linit: 最底下那格原来是中文"本底", 改成数字 **0**。
     *   理由: ① 四格统一成 0/20/40/60, 一眼就是"高于本底多少 dB"(相对刻度);
     *         ② 两个汉字 32px 会顶到绘图区左边 (PLOT_X0=32), 单个数字只有 8px, 干净。
     *   (当初写"本底"是怕只写 0 被当成 0dBm 绝对功率 —— 但 60/40/20 已说明是相对量。) */
    for (int i = 0; i < 4; i++) {
        char b[8];
        snprintf(b, sizeof b, "%d", s_tick_rel[i]);
        int y = tick_y(i) - 5;
        if (y < SDRV_PLOT_Y0) y = SDRV_PLOT_Y0;
        if (y > SDRV_PLOT_Y1 - 12) y = SDRV_PLOT_Y1 - 12;
        int w = sdrv_ascii_w(b);
        sdrv_ascii(lcd, (w < 26 ? 26 - w : 0), y, b, false);
    }
}

void sdrv_draw_grid(st7305_handle_t *lcd, const sdrv_info_t *in)
{
    (void)in;
    /* ★ 2026-10-14 linit: "虚线做成一格一格的正方形" —— 横竖都是 **32px 间距**
     *   (绘图区 368×128 ⇒ 横 11 格 / 竖 4 格), 一律点阵 (1bpp 靠"点/实"分层级)。 */
    for (int y = SDRV_PLOT_Y0 + 8; y <= SDRV_PLOT_Y1 - 4; y += 32)
        dotted_hline(lcd, SDRV_PLOT_X0, SDRV_PLOT_X1, y, 1, 4);
    for (int x = SDRV_PLOT_X0; x <= SDRV_PLOT_X1; x += 32)
        for (int y = SDRV_PLOT_Y0; y <= SDRV_PLOT_Y1; y++)
            if ((y % 4) == 0) ui_draw_pixel(lcd, x, y, ST7305_COLOR_BLACK);
}

/* 谱线: 只有线不填面积 (实填/点阵填充在本底偏高时都会糊成一片黑, 实测过) */
static int s_tr_shift;                     /* 谱线水平偏移 (上方拖动调频的跟手预览) */
void sdrv_set_trace_shift(int px) { s_tr_shift = px; }

void sdrv_draw_trace(st7305_handle_t *lcd, const float *db, int n)
{
    /* ⛔ 必须判空: "空白优先"会传 NULL 进来 (2026-10-14 漏判 ⇒ 打开就重启) */
    if (!db || n <= 0) return;
    int prev = -1;
    for (int i = 0; i < n; i++) {
        int x = SDRV_PLOT_X0 + i;
        if (x > SDRV_PLOT_X1) break;
        int si = i - s_tr_shift;           /* ★ 内容跟手平移 (拖动调频时的像素零头) */
        /* ⛔ 越界不要 "跳过不画" —— 那会在拖动方向的反侧留一条空白竖条。
         *   夹到边界 = 边缘值延展, 视觉上跟手更顺 (实测)。 */
        if (si < 0) si = 0;
        if (si >= n) si = n - 1;
        int y = sdrv_y_of_db(db[si]);
        if (y < SDRV_PLOT_Y0) y = SDRV_PLOT_Y0;
        if (y > SDRV_PLOT_Y1) y = SDRV_PLOT_Y1;
        int a = y, b2 = (prev >= 0) ? prev : y;
        if (a > b2) { int t = a; a = b2; b2 = t; }
        if (b2 > a) draw_vline(lcd, x, a, b2, ST7305_COLOR_BLACK);
        else        draw_vline(lcd, x, a, (b2 + 1 <= SDRV_PLOT_Y1) ? b2 + 1 : b2, ST7305_COLOR_BLACK);
        prev = y;
    }
}

void sdrv_draw_hold(st7305_handle_t *lcd, const float *hold, int n)
{
    if (!hold || n <= 0) return;      /* 同上: 判空 */
    for (int i = 0; i < n; i++) {
        if ((i % 3) == 2) continue;
        int x = SDRV_PLOT_X0 + i;
        if (x > SDRV_PLOT_X1) break;
        int si = i - s_tr_shift;                       /* 与谱线同步平移 */
        if (si < 0) si = 0;
        if (si >= n) si = n - 1;
        int y = sdrv_y_of_db(hold[si]);
        if (y <= SDRV_PLOT_Y0) y = SDRV_PLOT_Y0 + 1;
        ui_draw_pixel(lcd, x, y, ST7305_COLOR_BLACK);
        if ((i & 1) == 0) ui_draw_pixel(lcd, x, y - 1, ST7305_COLOR_BLACK);
    }
}

/* marker: ▼ + 点线 + **紧跟其下的反白读数框**（读数和标记放一起, 不用来回找） */
void sdrv_draw_marker(st7305_handle_t *lcd, int x, const char *label)
{
    if (x < SDRV_PLOT_X0) x = SDRV_PLOT_X0;
    if (x > SDRV_PLOT_X1) x = SDRV_PLOT_X1;

    for (int k = 0; k < 6; k++)
        draw_hline(lcd, x - (5 - k), x + (5 - k), SDRV_PLOT_Y0 + k, ST7305_COLOR_BLACK);
    for (int y = SDRV_PLOT_Y0 + 7; y <= SDRV_PLOT_Y1; y++)
        if ((y % 3) == 0) ui_draw_pixel(lcd, x, y, ST7305_COLOR_BLACK);

    if (!label || !*label) return;
    int w = ui_text16w(label) + 8;
    int x0 = x - w / 2;
    if (x0 < 2) x0 = 2;
    if (x0 + w > SDRV_W - 2) x0 = SDRV_W - 2 - w;
    int y0 = SDRV_PLOT_Y0 + 13;
    fill_rect(lcd, x0, y0, x0 + w - 1, y0 + 17, ST7305_COLOR_WHITE);
    draw_rect_outline(lcd, x0, y0, x0 + w - 1, y0 + 17, ST7305_COLOR_BLACK);
    ui_text16(lcd, x0 + 4, y0 + 1, label, false);
}

/* ============================ ③ 频率轴 (每 20MHz 才标数字) ============================ */

void sdrv_draw_axis(st7305_handle_t *lcd, const sdrv_info_t *in)
{
    draw_hline(lcd, 0, SDRV_W - 1, SDRV_AXIS_LINE, ST7305_COLOR_BLACK);
    int n = sdrv_axis_ticks(in->span_mhz);
    bool mid_labeled = false;
    for (int i = 0; i < n; i++) {
        int x = sdrv_axis_tick_x(i, n);
        bool mid = (i == n / 2);
        draw_vline(lcd, x, SDRV_AXIS_TICK, SDRV_AXIS_TICK + (mid ? 4 : 2), ST7305_COLOR_BLACK);

        /* tick 每 10MHz 一根(细, 不占地方); **数字每 20MHz 才标一个** */
        if ((i % SDRV_LABEL_EVERY) != 0 && i != n - 1 && !mid) continue;
        if (mid) mid_labeled = true;
        float mhz = (float)in->center_mhz - in->span_mhz * 0.5f
                  + in->span_mhz * (float)i / (float)(n - 1);
        char b[12];
        snprintf(b, sizeof b, "%d", (int)(mhz + 0.5f));
        sdrv_ascii_center(lcd, x, SDRV_AXIS_TXT_Y, b, false);
    }
    (void)mid_labeled;
    /* 轴上不再标 "MHz": 位置和第一个频率数字重叠(实测 "MHz397"),
     * 单位由顶栏"中心2437 / 跨度80M"表达已足够 */
}

/* ============================ ⑤ 瀑布 ============================ */

void sdrv_draw_waterfall(st7305_handle_t *lcd, const uint8_t *bmp)
{
    if (!bmp) return;
    /* ★ 轴与瀑布之间的分隔基线 (2px): 明确切开"频谱区"与"时间轴" */
    draw_hline(lcd, 6, SDRV_W - 7, SDRV_WF_Y0 - 3, ST7305_COLOR_BLACK);
    draw_hline(lcd, 6, SDRV_W - 7, SDRV_WF_Y0 - 2, ST7305_COLOR_BLACK);
    /* ⛔ 2026-10-14 linit: 瀑布左侧的「强/弱」标注与强度刻度不要显示 */
    st7305_draw_bitmap_1bit(lcd, SDRV_PLOT_X0, SDRV_WF_Y0, SDRV_PLOT_W, SDRV_WF_H, bmp);
}

/* ============================ 提示 ============================ */

void sdrv_draw_notice(st7305_handle_t *lcd, const char *line1, const char *line2)
{
    const int cx = (SDRV_PLOT_X0 + SDRV_PLOT_X1) / 2;
    if (line1) ui_text16c(lcd, cx, SDRV_PLOT_Y0 + 40, line1, false);
    if (line2) ui_text16c(lcd, cx, SDRV_PLOT_Y0 + 62, line2, false);
}

/* ============================ 按功能分屏 ============================
 * 一屏只干一件事: 全景只看图; 信道只看 13 根柱; 蓝牙只看三条; 干扰只看三行指示。
 * 不再把"图 + 统计 + 结论 + 建议"拼在一屏里。 */

/* 顶栏: 左=当前源/页名 (16px) · 右=频段 (11px) —— **不画标题横线** */
void sdrv_draw_topbar(st7305_handle_t *lcd, const char *title, const char *right)
{
    if (title && *title) ui_text16(lcd, 6, 1, title, false);
    if (right && *right) {
        int w = sdrv_ascii_w(right);
        sdrv_ascii(lcd, SDRV_W - 6 - w, 4, right, false);
    }
}

/* 底栏软键栏 (与 netdect / logdiag 同套): 盖子线 + 左右斜坡 + 谷线; 凹口放状态字 */
void sdrv_draw_softbar(st7305_handle_t *lcd, const char *left, const char *right, const char *mid)
{
    int wl = (left && *left) ? ui_text16w(left) : 0;
    int wr = (right && *right) ? ui_text16w(right) : 0;
    if (wl) ui_text16(lcd, SDRV_SOFT_MARGIN, SDRV_SOFT_KEYY, left, false);
    if (wr) ui_text16(lcd, SDRV_W - SDRV_SOFT_MARGIN - wr, SDRV_SOFT_KEYY, right, false);
    if (mid && *mid) {
        int w = sdrv_ascii_w(mid);
        sdrv_ascii(lcd, (SDRV_W - w) / 2, SDRV_SOFT_VALLEY - 13, mid, false);
    }
    int Lend = wl ? (SDRV_SOFT_MARGIN + wl + 12) : 40;
    int Rstart = wr ? (SDRV_W - SDRV_SOFT_MARGIN - wr - 12) : (SDRV_W - 40);
    draw_hline(lcd, 0, Lend, SDRV_SOFT_LID, ST7305_COLOR_BLACK);
    draw_hline(lcd, Rstart, SDRV_W - 1, SDRV_SOFT_LID, ST7305_COLOR_BLACK);
    int slope = SDRV_SOFT_VALLEY - SDRV_SOFT_LID;
    if (Lend + slope < Rstart - slope)
        draw_hline(lcd, Lend + slope, Rstart - slope, SDRV_SOFT_VALLEY, ST7305_COLOR_BLACK);
    for (int d = 0; d <= slope && d < 40; d++) {
        ui_draw_pixel(lcd, Lend + d, SDRV_SOFT_LID + d, ST7305_COLOR_BLACK);
        ui_draw_pixel(lcd, Rstart - d, SDRV_SOFT_LID + d, ST7305_COLOR_BLACK);
    }
}

void sdrv_draw_carousel(st7305_handle_t *lcd, const char *const *nm, int n, int sel, int dx)
{
    const int step = 76;                       /* 项间距 (靠中间一点, 保证两边文字显示全) */
    const int base = SDRV_SOFT_VALLEY - 18;    /* 16px 字的顶 (按 linit 要求上移 3px) */
    /* ★ 2026-10-14 linit: 下面这条是"当前在第几页"的指示器, **不是 1:1 跟手** ——
     *   上面拖满一屏(400px) ⇒ 下面正好走 **一个项间距**(即两个名字之间的距离),
     *   比例 ≈ step/SDRV_W (76/400)。原来直接把 s_slide(±400) 当位移用,
     *   一拖名字就全飞出凹口 ⇒ 看起来"滑动时没有名字"。 */
    const int cdx = dx * step / SDRV_W;
    for (int k = -1; k <= 1; k++) {
        /* ★ 环形轮播: 首尾相接 ⇒ **名字永远都在** (linit: "只显示两个")
         *   ⛔ 原来是线性的 (i<0 就跳过) ⇒ 停在第一页时左边没有上一项, 只画得出 2 个。 */
        int i = (sel + k + n) % n;
        /* ★ 方向: 手指往右拖(dx>0) → 内容跟着往右 → 左边的项移进来 (同向) */
        int vx = k * step + cdx;
        if (vx < -190 || vx > 190) continue;
        int w = ui_text16w(nm[i]);
        int x = SDRV_W / 2 + vx - w / 2;
        /* ★ 拖动时三个名字都画出来 (linit: "提前加载所有菜单文字, 别等松手才显示");
         *   超出凹口的部分由**软键栏的线**盖住 (绘制顺序: 轮播 → 涂白 → 软键栏)。 */
        ui_text16(lcd, x, base, nm[i], false);
    }
}

void sdrv_draw_modebar(st7305_handle_t *lcd, const char *title)
{
    ui_text16(lcd, 6, 2, title, false);
    draw_hline(lcd, 0, SDRV_W - 1, 22, ST7305_COLOR_BLACK);
    draw_hline(lcd, 0, SDRV_W - 1, 23, ST7305_COLOR_BLACK);
    draw_hline(lcd, 0, SDRV_W - 1, 24, ST7305_COLOR_BLACK);
}

void sdrv_draw_panorama(st7305_handle_t *lcd, const sdrv_info_t *in,
                        const float *trace, const float *hold, int n, const uint8_t *wf)
{
    /* 纯图: 频谱 + 瀑布。只有刻度这种"读图必需"的字, 没有任何统计/结论 */
    sdrv_draw_scale(lcd);
    sdrv_draw_grid(lcd, in);
    sdrv_draw_trace(lcd, trace, n);
    sdrv_draw_hold(lcd, hold, n);
    sdrv_draw_axis(lcd, in);
    sdrv_draw_waterfall(lcd, wf);
}

void sdrv_draw_jampage(st7305_handle_t *lcd, const sdrv_report_t *r)
{
    char b[40];
    const int y0 = 64, rh = 46;
    ui_text16(lcd, 14, y0,        "宽带干扰", false);
    ui_text16(lcd, 210, y0, r->broadband ? "有" : "无", false);
    ui_text16(lcd, 14, y0 + rh,   "明显信号", false);
    snprintf(b, sizeof b, "%d 个", r->n_sig);
    ui_text16(lcd, 210, y0 + rh, b, false);
    ui_text16(lcd, 14, y0 + rh * 2, "最挤信道", false);
    if (r->worst_ch) snprintf(b, sizeof b, "ch%d", r->worst_ch);
    else             snprintf(b, sizeof b, "--");
    ui_text16(lcd, 210, y0 + rh * 2, b, false);
    draw_hline(lcd, 8, SDRV_W - 9, 214, ST7305_COLOR_BLACK);
    ui_text16(lcd, 14, 226, r->verdict ? r->verdict : "", false);
}
