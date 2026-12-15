/**
 * settings_time.c — 日期/时间 + 壁纸时间/关机时间（2026-12-13 从 page_settings.c 抽出）
 *
 * 两块都围绕「时间」这一个语义：
 *   · 日期/时间：3 列滚轮（年/月/日 或 时/分/秒），确认即写 RTC
 *   · 壁纸/关机时间：单列滚轮，档位与 wallpapers.c 的 k_shut_mins[] 同源
 *
 * 对外只暴露 6 个入口（settings_time.h），睡眠策略弹窗仍留在 page_settings，
 * 通过 settings_menu.h 的 settings_menu_open_sleepgrp() 回调重建。
 */
#include "settings_time.h"
#include "settings_menu.h"

#include "os.h"
#include "ui_common.h"
#include "input.h"
#include "wallpapers.h"
#include "svc_rtc.h"
#include "svc_time.h"
#include "svc_cfg.h"
#include "vibrator.h"
#include "esp_log.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define TAG "SETTIME"

/* ---- 时间设置: 3.3 风格滚轮弹窗.
 * 单行横排 "年 月 日 时:分:秒", 焦点字段反色高亮;
 * 焦点字段上下显示相邻值 (prev/current/next), 上滑/下滑拖动调值, 也可 LEFT/RIGHT 切字段、UP/DOWN 调值.
 * CONFIRM 保存到 RTC 并关闭, BACK 丢弃关闭. */
static struct tm s_edit_tm;
static bool s_edit_valid = false;
static int  s_time_field = 0;      /* 0=年 1=月 2=日 3=时 4=分 5=秒 */

#define TIME_FIELD_N 6
#define WHEEL_W       350
#define WHEEL_H       250   /* 与普通列表弹窗尺寸 (350×250) 一致 */
#define WHEEL_STEP_H  30   /* 相邻值行距(加大→上下值不重叠、不触边框) */
#define WHEEL_SIDE    2    /* 上下各显示的相邻值个数 */
#define WHEEL_COL_MAX 3
static int s_fx[TIME_FIELD_N];   /* 字段列起始 x (渲染/触摸共用, 每帧刷新) */
static int s_fw[TIME_FIELD_N];   /* 字段列宽 (数值+单位) */
static int s_time_mode = 0;      /* 0=日期(年/月/日) 1=时间(时/分/秒) */
static bool s_time_combo = false; /* ★ 2026-12-15: 合并「调整时间」: 日期确认→时间确认→一次保存 */

/* 单列滚轮: 服务「壁纸时间」(NVS os_wp/min) 与「关机时间」(NVS os_wp/wp_shut) */
#define SLEEP_NS "os_wp"
static int s_sleep_idx = 0;      /* 滚轮当前档位下标 */
static int s_wheel_sleep = 0;    /* 当前滚轮是否单列模式 (时间=0) */
static int s_wheel_kind  = 0;    /* 单列数据源: 0=壁纸时间(os_wp/min) 1=关机时间(os_wp/wp_shut) */
static int s_wheel_y0 = 0;       /* 滚轮当前值行顶 y (渲染时刷新, 触摸点击选档用) */
/* ★ 2026-11-24 linit: 「壁纸时间」恢复为可见可调项 —— 无操作多久进壁纸。
 *   0 = 不自动进入; 其余为分钟。档位与历史一致(老 NVS 值都能命中)。 */
static const int s_sleep_mins[] = { 0, 1, 2, 3, 5, 10, 15, 20, 30 };
#define SLEEP_MINS_N (int)(sizeof(s_sleep_mins)/sizeof(s_sleep_mins[0]))
/* ★ 2026-11-24(终版): 关机时间档位 = 不关机 / 1 / 3 / 5 / 10 / 20 / 30 分 /
 *   1 / 2 / 3 / 6 / 12 小时。**用户选什么就以什么为准**。
 *   表必须与 wallpapers.c 的 k_shut_mins[] 一一对应(显示与生效同源);
 *   老 NVS 里的 15、1440 之类由 wp_shut_mins_norm() 折到"不超过它的最大档"。 */
static const int s_shutgrp_mins[] = { 0, 1, 3, 5, 10, 20, 30, 60, 120, 180, 360, 720 };
#define SHUTGRP_MINS_N (int)(sizeof(s_shutgrp_mins)/sizeof(s_shutgrp_mins[0]))
/* 单列滚轮的档位表 (渲染/夹紧/确认共用一份, 按 s_wheel_kind 选) */
static const int *wheel_kind_tab(void) { return (s_wheel_kind == 1) ? s_shutgrp_mins : s_sleep_mins; }
static int wheel_kind_n(void) { return (s_wheel_kind == 1) ? SHUTGRP_MINS_N : SLEEP_MINS_N; }
/* 时长文本: 60 的整数倍且 ≥60 用"小时"(表里 60/120/180/360/720 都是整小时), 其余用"分"。
 * 0 不在这里处理 —— 调用方按语境写"不关机 / 不进入"。 */
void settings_time_fmt_span(int mins, char *out, size_t n) {
    if (mins >= 60 && (mins % 60) == 0)
        snprintf(out, n, "%d\xe5\xb0\x8f\xe6\x97\xb6", mins / 60);   /* N小时 */
    else
        snprintf(out, n, "%d\xe5\x88\x86", mins);                      /* N分 */
}

void settings_time_open_datetime(ui_ctx_t *ctx, int mode);
void settings_menu_open_sleepgrp(ui_ctx_t *ctx, int sel);   /* 滚轮确认后按新值重建(见 wheel_confirm) */
/* 当前模式字段起点 (时间=时 3, 日期=年 0) */
static int tm_first(void) { return s_time_mode ? 3 : 0; }   /* 3=时 */

static int time_field_val(int f) {
    switch (f) {
        case 0: return s_edit_tm.tm_year + 1900;
        case 1: return s_edit_tm.tm_mon + 1;
        case 2: return s_edit_tm.tm_mday;
        case 3: return s_edit_tm.tm_hour;
        case 4: return s_edit_tm.tm_min;
        default: return s_edit_tm.tm_sec;
    }
}
static void time_field_str(int f, int v, char *out, size_t n) {
    if (f == 0)      snprintf(out, n, "%d", v);      /* 年 */
    else if (f < 3)  snprintf(out, n, "%d", v);      /* 月/日 不补零 */
    else             snprintf(out, n, "%02d", v);    /* 时/分/秒 补零 */
}
/* 单位后缀: 年/月/日/小时/分钟/秒 (不用冒号, 状态栏格式保持不变) */
static const char *time_suffix(int f) {
    static const char *s[TIME_FIELD_N] = { "\xe5\xb9\xb4", "\xe6\x9c\x88", "\xe6\x97\xa5",
        "\xe5\xb0\x8f\xe6\x97\xb6", "\xe5\x88\x86\xe9\x92\x9f", "\xe7\xa7\x92" }; /* 年/月/日/小时/分钟/秒 */
    return s[f];
}
static void time_adjust(int f, int delta) {
    static const int dim[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    switch (f) {
    case 0: {
        int y = s_edit_tm.tm_year + 1900 + delta;
        if (y < 2020) y = 2020;
        if (y > 2099) y = 2099;
        s_edit_tm.tm_year = y - 1900;
        break;
    }
    case 1: {
        int m = s_edit_tm.tm_mon + delta;
        while (m < 0) m += 12;
        while (m > 11) m -= 12;
        s_edit_tm.tm_mon = m;
        break;
    }
    case 2: {
        int m = s_edit_tm.tm_mon, yy = s_edit_tm.tm_year + 1900;
        int bd = dim[m];
        if (m == 1) {
            bool leap = ((yy % 4 == 0) && (yy % 100 != 0)) || (yy % 400 == 0);
            if (leap) bd = 29;
        }
        int dd = s_edit_tm.tm_mday + delta;
        if (dd < 1) dd = bd;
        if (dd > bd) dd = 1;
        s_edit_tm.tm_mday = dd;
        break;
    }
    case 3: {
        int h = s_edit_tm.tm_hour + delta;
        if (h < 0) h = 23;
        if (h > 23) h = 0;
        s_edit_tm.tm_hour = h;
        break;
    }
    case 4: {
        int mi = s_edit_tm.tm_min + delta;
        if (mi < 0) mi = 59;
        if (mi > 59) mi = 0;
        s_edit_tm.tm_min = mi;
        break;
    }
    case 5: {
        int s = s_edit_tm.tm_sec + delta;
        if (s < 0) s = 59;
        if (s > 59) s = 0;
        s_edit_tm.tm_sec = s;
        break;
    }
    default:
        break;
    }
}
/* 取 field 偏移 steps 步后的值 (沿调整方向连续走 steps 步, 不改动当前草稿) */
static int time_field_steps(int f, int steps) {
    struct tm save = s_edit_tm;
    int dir = (steps < 0) ? -1 : 1, n = (steps < 0) ? -steps : steps;
    for (int i = 0; i < n; i++) time_adjust(f, dir);
    int v = time_field_val(f);
    s_edit_tm = save;
    return v;
}
/* 保存当前草稿到系统时钟 + 时间芯片 */
static void time_save_rtc(void) {
    struct tm t = s_edit_tm; t.tm_isdst = -1;
    time_t ts = mktime(&t);
    if (ts == (time_t)-1) return;
    /* ★ 2026-11-24 linit「收口时间修改入口」: 原来这里直接 settimeofday,
     *   绕过了 svc_time ⇒ 系统时间变了但时间状态 / 上次校准记录 / NVS 还是旧的:
     *   下一次开机可能被判"时间倒退"落到 INVALID, 周期校准还会拿 RTC 旧值把它覆盖回来。
     *   现在统一走服务: 设时间 + 置状态 + 落盘一次做完。
     *   （svc_time_set_manual 内部就是唯一那处 settimeofday。） */
    if (!svc_time_set_manual((int64_t)ts)) return;
    /* 手动设的时间必须落到 DS3231 上，否则断电就白设了
     * （svc_rtc_save_now 内部判断"有没有芯片"，没有就什么也不做） */
    svc_rtc_save_now();
}

/* ---- 滚轮渲染 (时间/休眠共用): 上下列各 WHEEL_SIDE 个相邻值, 当前值高亮下托 ---- */
static int  wheel_col_count(void);
static int  wheel_active(void);
static void wheel_col_text(int col, int steps, char *out, size_t n);
static const char *wheel_col_unit(int col);
static bool wheel_render(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)d; (void)ud;
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return true;
    if (!s_edit_valid) {
        time_t t = time(NULL); struct tm *ct = localtime(&t);
        if (ct) s_edit_tm = *ct;
        s_edit_valid = true;
    }
    const int W = WHEEL_W, H = WHEEL_H;
    int bx = (UI_SCREEN_W - W) / 2, by = (UI_SCREEN_H - H) / 2;
    const int bbt = by + H - 2 - 44;   /* 底部确认/取消按钮区顶 */
    fill_rect(lcd, bx, by, bx + W - 1, by + H - 1, ST7305_COLOR_WHITE);
    for (int k = 0; k < 2; k++) {
        draw_hline(lcd, bx + k, bx + W - 1 - k, by + k, ST7305_COLOR_BLACK);
        draw_hline(lcd, bx + k, bx + W - 1 - k, by + H - 1 - k, ST7305_COLOR_BLACK);
        draw_vline(lcd, bx + k, by + k, by + H - 1 - k, ST7305_COLOR_BLACK);
        draw_vline(lcd, bx + W - 1 - k, by + k, by + H - 1 - k, ST7305_COLOR_BLACK);
    }
    const int ncol = wheel_col_count();
    /* 每列宽 = max(所有显示行 数值+单位 宽度) */
    int colw[WHEEL_COL_MAX], total = 0;
    for (int c = 0; c < ncol; c++) {
        const char *unit = wheel_col_unit(c);
        int uw = unit[0] ? text_width(unit) : 0;
        int mw = 0;
        for (int k = -WHEEL_SIDE; k <= WHEEL_SIDE; k++) {
            char vs[24]; wheel_col_text(c, k, vs, sizeof(vs));
            if (!vs[0]) continue;
            int w = text_width(vs) + uw;
            if (w > mw) mw = w;
        }
        colw[c] = mw; total += mw;
    }
    const int gap = 18;
    total += gap * (ncol - 1);
    /* 内容区垂直居中 (按钮区上方) */
    const int cy = by + 2 + (bbt - (by + 2)) / 2;
    const int y0 = cy - 13;   /* 当前值文字顶 (字形约 26px) */
    s_wheel_y0 = y0;          /* 供 wheel_touch 点击选档换算档位 */
    int x = bx + (W - total) / 2;
    const int ac = wheel_active();
    for (int c = 0; c < ncol; c++) {
        const char *unit = wheel_col_unit(c);
        int ccx = x + colw[c] / 2;   /* 列中心 */
        s_fx[c] = x; s_fw[c] = colw[c];   /* 触摸热区 */
        char vs[24]; wheel_col_text(c, 0, vs, sizeof(vs));
        int vw = text_width(vs);
        int vcx = ccx - vw / 2;      /* 数字左缘 (数字水平居中于列) */
        bool act = (c == ac);
        if (act) {
            /* 活动列: 上下相邻值 */
            for (int k = -WHEEL_SIDE; k <= WHEEL_SIDE; k++) {
                if (k == 0) continue;
                char ns[24]; wheel_col_text(c, k, ns, sizeof(ns));
                if (!ns[0]) continue;
                draw_text(lcd, ccx - text_width(ns) / 2, y0 + k * WHEEL_STEP_H, ns, false);
            }
            /* 黑框只包数字 (不包单位), 数字在框内水平垂直都居中; 单位保持黑字非反色 */
            fill_rect(lcd, vcx - 4, y0 - 3, vcx + vw + 3, y0 + 25, ST7305_COLOR_BLACK);
            draw_text(lcd, vcx, y0, vs, true);
            if (unit[0]) draw_text(lcd, vcx + vw + 5, y0, unit, false);
        } else {
            draw_text(lcd, vcx, y0, vs, false);
            if (unit[0]) draw_text(lcd, vcx + vw + 5, y0, unit, false);
        }
        x += colw[c] + gap;
    }
    /* 底部 确认/取消 */
    draw_hline(lcd, bx + 2, bx + W - 1 - 2, bbt, ST7305_COLOR_BLACK);
    int mid = bx + W / 2;
    draw_vline(lcd, mid, bbt, by + H - 1 - 2, ST7305_COLOR_BLACK);
    int ty = bbt + 10;
    draw_text(lcd, bx + W / 4 - text_width("\xe7\xa1\xae\xe8\xae\xa4") / 2, ty, "\xe7\xa1\xae\xe8\xae\xa4", false);   /* 确认 */
    draw_text(lcd, bx + W * 3 / 4 - text_width("\xe5\x8f\x96\xe6\xb6\x88") / 2, ty, "\xe5\x8f\x96\xe6\xb6\x88", false);  /* 取消 */
    return true;
}

/* 滚动列信息: 休眠=单列; 时间=当前模式的前 3 字段 */
static int  wheel_col_count(void) { return s_wheel_sleep ? 1 : 3; }
static int  wheel_active(void)    { return s_wheel_sleep ? 0 : (s_time_field - tm_first()); }
static void wheel_set_active(int col) { if (!s_wheel_sleep) s_time_field = tm_first() + col; }
/* 单列模式数据源: 只有「关机时间」(os_wp/wp_shut) */
/* 单列确认: 按 s_wheel_kind 写对应的 NVS 键(os_wp/min 或 os_wp/wp_shut)。
 * ★ 2026-11-24(终版) linit: **以用户手动设置为准**。
 *   省电模式只在"打开的那一刻"把两档快速写成 1 分 / 3 分(一次性), 之后不再持续强制;
 *   所以这里只存值 + 重载, **不动省电模式开关** —— 用户改完时间, 省电的无线电闲置
 *   关闭照样生效, 不会出现"改了个时间把省电也关了"的连带副作用。
 *   ⛔ 不要用 wp_screensaver_set_shutdown_ms()/set_delay_ms(): 那是"现场诊断覆盖"语义。 */
static void wheel_confirm_save(ui_ctx_t *ctx) {
    (void)ctx;
    const bool is_shut = (s_wheel_kind == 1);
    int m = wheel_kind_tab()[s_sleep_idx];
    svc_cfg_set_i32(SLEEP_NS, is_shut ? "wp_shut" : "min", m);
    wp_screensaver_reload();   /* 让缓存与 NVS 同源 ⇒ 立即按新档生效 */
}
/* 某列 current+steps 档显示文本 (到首尾返回空串=不画越界值) */
static void wheel_col_text(int col, int steps, char *out, size_t n) {
    if (s_wheel_sleep) {
        const int *tab = wheel_kind_tab();
        int idx = s_sleep_idx + steps;
        if (idx < 0 || idx >= wheel_kind_n()) { out[0] = '\0'; return; }
        int m = tab[idx];
        if (m <= 0) {
            snprintf(out, n, (s_wheel_kind == 1)
                ? "\xe4\xb8\x8d\xe5\x85\xb3\xe6\x9c\xba"      /* 不关机 */
                : "\xe4\xb8\x8d\xe8\xbf\x9b\xe5\x85\xa5");    /* 不进入 */
        } else {
            settings_time_fmt_span(m, out, n);          /* X分 / N小时 */
        }
    } else {
        int f = tm_first() + col;
        time_field_str(f, time_field_steps(f, steps), out, n);
    }
}
/* 某列单位: 时间=年/月/日/小时/分钟/秒; 休眠文本已含单位 */
static const char *wheel_col_unit(int col) {
    if (s_wheel_sleep) return "";
    return time_suffix(tm_first() + col);
}
/* 调值: 单列=翻档(夹紧首尾), 时间=调对应字段
 * ★★★ 2026-11-24 linit「滚动调整壁纸时间/关机时间/日期/时间都没有轻震动」:
 *   原来只有"拨到头"才 vibrator_sem(VIB_SEM_BOUNDARY), 正常翻一档**完全不震** ——
 *   用户按住拖动滚轮时没有任何格子感, 分不清滚了几格、甚至怀疑没反应。
 *   现在每**真的**翻一档就 VIB_SEM_STEP (12ms/80, 项目既有的"调值一格"语义,
 *   与 os_dialog 的档位滚轮同一手感), 到头仍旧走 BOUNDARY, 两者不重复。
 *   时间/日期字段同理, 但只在**值真的变了**才震: 年 2020~2099 夹紧、大月调日被夹到 28
 *   这类"到头"不该假装有反馈。 */
static void wheel_adjust(int col, int delta) {
    if (s_wheel_sleep) {
        int nb = s_sleep_idx + delta;
        if (nb < 0) nb = 0;
        if (nb >= wheel_kind_n()) nb = wheel_kind_n() - 1;
        /* ★ 2026-11-24: 已经到头再拨 ⇒ "越界"语义(轻双击)。滚轮/音量到 0 或满都有反馈,
         *   不至于"按了没反应, 分不清是到头还是丢键"。 */
        if (nb == s_sleep_idx) { vibrator_sem(VIB_SEM_BOUNDARY); return; }
        s_sleep_idx = nb;
        vibrator_sem(VIB_SEM_STEP);          /* 翻档一格: 轻震一下 */
    } else {
        int f = tm_first() + col;
        int before = time_field_val(f);
        time_adjust(f, delta);
        if (time_field_val(f) != before) vibrator_sem(VIB_SEM_STEP);
    }
}
/* 确认: 单列→NVS+对应延时; 时间→RTC */
static void wheel_confirm(ui_ctx_t *ctx) {
    /* ★ 2026-12-15 合并「调整时间」: 第一段(日期)确认 → 切到时间滚轮; 第二段确认才写 RTC */
    if (!s_wheel_sleep && s_time_combo && s_time_mode == 0) {
        s_time_mode = 1;
        s_time_field = tm_first();
        ctx->needs_redraw = true;
        return;
    }
    if (s_wheel_sleep) {
        const int kind = s_wheel_kind;        /* 0=壁纸时间 1=关机时间 */
        wheel_confirm_save(ctx);
        /* ★ 2026-11-24: 父列表的条目文本是**打开弹窗时**拼好的字符串, 只 pop 滚轮的话
         *   父列表仍显示旧值("改成 3 分钟, 列表还写 1 分钟")。这里按省电开关同一条路径:
         *   关滚轮 → 关旧父列表 → 用新值重建 → 再弹提示。 */
        os_dialog_mark_handled(ctx);   /* 自己接管弹栈, 阻止框架再自动 pop 一层 */
        os_dialog_pop(ctx);
        os_dialog_pop(ctx);
        settings_menu_open_sleepgrp(ctx, kind);
        os_dialog_toast(ctx, kind
            ? "\xe5\x85\xb3\xe6\x9c\xba\xe6\x97\xb6\xe9\x97\xb4\xe5\xb7\xb2\xe8\xae\xbe\xe7\xbd\xae"   /* 关机时间已设置 */
            : "\xe5\xa3\x81\xe7\xba\xb8\xe6\x97\xb6\xe9\x97\xb4\xe5\xb7\xb2\xe8\xae\xbe\xe7\xbd\xae");  /* 壁纸时间已设置 */
        return;
    }
    time_save_rtc();
    os_dialog_toast(ctx, "\xe6\x97\xb6\xe9\x97\xb4\xe5\xb7\xb2\xe4\xbf\x9d\xe5\xad\x98"); /* 时间已保存 */
    os_dialog_pop(ctx);
}

static bool wheel_key(ui_ctx_t *ctx, os_dlg_stack_t *d, os_action_t a, void *ud) {
    (void)d; (void)ud;
    const int ncol = wheel_col_count();
    switch (a) {
    case OS_ACTION_LEFT:  wheel_set_active((wheel_active() + ncol - 1) % ncol); ctx->needs_redraw = true; return true;
    case OS_ACTION_RIGHT: wheel_set_active((wheel_active() + 1) % ncol); ctx->needs_redraw = true; return true;
    case OS_ACTION_UP:    wheel_adjust(wheel_active(), +1); ctx->needs_redraw = true; return true;
    case OS_ACTION_DOWN:  wheel_adjust(wheel_active(), -1); ctx->needs_redraw = true; return true;
    case OS_ACTION_CONFIRM: wheel_confirm(ctx); return true;
    case OS_ACTION_BACK:
        if (!s_wheel_sleep) s_time_field = tm_first();   /* 取消: 复位字段选中 (不改状态) */
        return false;   /* 走默认关闭 */
    default: return false;   /* BACK → 默认取消 */
    }
}

static void wheel_poll(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)d; (void)ud;
    int tx, ty;
    /* 上下拖动: 累积余差, 每满一行调一级 (跟手; 休眠边界由 wheel_adjust 夹紧, 不越界) */
    static int s_t_last = -1, s_t_acc = 0;
    if (input_get_touch_pos(&tx, &ty)) {
        if (s_t_last < 0) {
            s_t_last = ty; s_t_acc = 0;
            /* 按下即把手指所在列设为活动列, 随后拖动只改该列 (修复"无论拖到哪都改年").
             * V1.3.x: 仅内容区 (y < 按钮区顶) 才切列 — 点底部"确认/取消"按钮时
             * 若 x 恰好落在某列热区 (如时间滚轮第3列=秒) 不再误选中该列. */
            const int H = WHEEL_H;
            const int by = (UI_SCREEN_H - H) / 2;
            const int bbt = by + H - 2 - 44;   /* 与 wheel_touch/wheel_render 同一按钮区顶 */
            if (!s_wheel_sleep && ty < bbt) {
                int ncol = wheel_col_count();
                for (int c = 0; c < ncol; c++) {
                    if (tx >= s_fx[c] - 4 && tx <= s_fx[c] + s_fw[c] - 1 + 4) {
                        if (wheel_active() != c) {
                            wheel_set_active(c);
                            if (ctx) ctx->needs_redraw = true;
                        }
                        break;
                    }
                }
            }
        } else {
            s_t_acc += ty - s_t_last;
            s_t_last = ty;
            bool changed = false;
            while (s_t_acc <= -WHEEL_STEP_H) { wheel_adjust(wheel_active(), +1); s_t_acc += WHEEL_STEP_H; changed = true; }
            while (s_t_acc >= +WHEEL_STEP_H) { wheel_adjust(wheel_active(), -1); s_t_acc -= WHEEL_STEP_H; changed = true; }
            if (changed) ctx->needs_redraw = true;
        }
    } else {
        s_t_last = -1; s_t_acc = 0;
    }
}

/* 自定义触摸: 底部=确认/取消, 内容=点列切焦点 (弹窗框内才响应) */
static bool wheel_touch(ui_ctx_t *ctx, os_dlg_stack_t *d, int x, int y, void *ud) {
    (void)d; (void)ud;
    const int W = WHEEL_W, H = WHEEL_H;
    int bx = (UI_SCREEN_W - W) / 2, by = (UI_SCREEN_H - H) / 2;
    if (x < bx || x > bx + W - 1 || y < by || y > by + H - 1) return false;
    const int bbt = by + H - 2 - 44;
    if (y >= bbt) {
        int mid = bx + W / 2;
        if (x < mid) wheel_confirm(ctx);   /* 确认 */
        else {
            /* 取消: 复位字段选中 (回到打开时状态, 不残留) */
            if (!s_wheel_sleep) s_time_field = tm_first();
            os_dialog_pop(ctx);
        }
        return true;
    }
    const int ncol = wheel_col_count();
    for (int c = 0; c < ncol; c++) {
        if (x >= s_fx[c] - 4 && x <= s_fx[c] + s_fw[c] - 1 + 4) {
            if (s_wheel_sleep) {
                /* V1.3.x: 休眠滚轮支持"点击选档" — 点哪行选中哪档 (拖动调档保留).
                 * 行距 WHEEL_STEP_H, 当前值行顶 s_wheel_y0, 相邻行 = y0 ± k*STEP. */
                int k = (y - s_wheel_y0 + WHEEL_STEP_H / 2) / WHEEL_STEP_H;
                if (k < -WHEEL_SIDE) k = -WHEEL_SIDE;
                if (k > +WHEEL_SIDE) k = +WHEEL_SIDE;
                int nb = s_sleep_idx + k;
                if (nb < 0) nb = 0;
                /* ⛔ 必须用当前表长度: 壁纸时间 9 档 / 关机时间 12 档。
                 *   原来写死 SHUTGRP_MINS_N ⇒ 壁纸时间点选会越界读到表外(显示错档)。 */
                if (nb >= wheel_kind_n()) nb = wheel_kind_n() - 1;
                if (nb != s_sleep_idx) {
                    s_sleep_idx = nb;
                    vibrator_sem(VIB_SEM_STEP);   /* 点击选档: 与拖动翻档同一手感 */
                    if (ctx) ctx->needs_redraw = true;
                }
            } else if (wheel_active() != c) {
                wheel_set_active(c);
                if (ctx) ctx->needs_redraw = true;
            }
            return true;
        }
    }
    return true;   /* 弹窗内其他区域吞掉, 不外泄到下层 */
}

/* 日期/时间 选择回调 */

/* 时间设置入口: 先选「日期」/「时间」 */

/* 滚轮设置弹窗 (时间/休眠共用; on_touch 处理点列+按钮) */
void settings_time_open_datetime(ui_ctx_t *ctx, int mode) {
    /* 首次进入时从系统时间取一份"编辑副本"，之后保留用户尚未确认的修改 */
    if (!s_edit_valid) {
        time_t t = time(NULL);
        struct tm *ct = localtime(&t);
        if (ct) s_edit_tm = *ct;
        s_edit_valid = true;
    }
    s_time_combo = (mode == 2);           /* ★ 合并模式: 先调日期, 确认后再调时间 */
    s_time_mode  = (mode == 1) ? 1 : 0;   /* 0=日期 1=时间 (合并模式从日期开始) */
    s_time_field = tm_first();
    s_wheel_sleep = 0;
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    dlg.no_footer = true;
    dlg.on_render = wheel_render;
    dlg.on_key    = wheel_key;
    dlg.on_poll   = wheel_poll;
    dlg.on_touch  = wheel_touch;
    os_dialog_push(ctx, &dlg);
}

/* ★ 2026-11-24 linit: 「壁纸时间」入口**恢复**(见 settings_time_open_wp_min)。
 *   之前的做法是把它删掉、由省电模式固定 1 分钟 —— 但那样等于把手动设置藏起来:
 *   用户既看不到当前值, 也没法调。现在改为"省电模式=一键快速设置(强制写 1分/3分),
 *   壁纸时间本身仍是可调的正式设置项, 手动改就退出省电模式", 不再有假设置。 */

/* ---- 壁纸时间 (NVS os_wp/min): 单列滚轮数据源；睡眠策略弹窗也用它显示当前值 ---- */
int settings_time_wp_min(void) {
    return (int)svc_cfg_get_i32(SLEEP_NS, "min", 1);
}
static int wp_min_index_of(int min) {
    for (int i = 0; i < SLEEP_MINS_N; i++) if (s_sleep_mins[i] == min) return i;
    return 1;   /* 未知值 → 1 分钟(安全默认, 不是"不进入") */
}
void settings_time_open_wp_min(ui_ctx_t *ctx) {
    /* 复用时间滚轮的单列模式: 同视觉/拖动手势/点击选档 */
    s_wheel_sleep = 1;
    s_wheel_kind  = 0;                        /* 壁纸时间 */
    s_sleep_idx = wp_min_index_of(settings_time_wp_min());
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    dlg.no_footer = true;
    dlg.on_render = wheel_render;
    dlg.on_key    = wheel_key;
    dlg.on_poll   = wheel_poll;
    dlg.on_touch  = wheel_touch;
    os_dialog_push(ctx, &dlg);
}
/* 关机时间 (os_wp/wp_shut): 屏保播满该时长 → 自动关机
 * ★ 2026-11-24: 档位收敛为 1/3/5, **出厂默认 3 分钟**。
 *   老 NVS 里的 10/30/60/1440… 由 wp_shut_mins_norm() 就地折算(不清 NVS),
 *   所以这里读出来也要过一遍归一 —— 否则老用户会看到界面选中"不关机"。 */
int settings_time_shut_min(void) {
    /* ⚠ 必须与 wallpapers.c:wp_ss_prime() 同一口径(那里也调 wp_shut_mins_norm)。 */
    return wp_shut_mins_norm((int)svc_cfg_get_i32(SLEEP_NS, "wp_shut", 3));
}
static int shutgrp_index_of(int min) {
    for (int i = 0; i < SHUTGRP_MINS_N; i++) if (s_shutgrp_mins[i] == min) return i;
    /* 归一后必命中; 万一没命中, 落到"3 分钟"这个默认档(绝不落到 0=不关机) */
    for (int i = 0; i < SHUTGRP_MINS_N; i++) if (s_shutgrp_mins[i] == 3) return i;
    return 0;
}
void settings_time_open_shut_min(ui_ctx_t *ctx) {
    /* 复用时间滚轮的单列模式: 同视觉/拖动手势/点击选档 */
    s_wheel_sleep = 1;
    s_wheel_kind  = 1;                        /* 关机时间 */
    s_sleep_idx = shutgrp_index_of(settings_time_shut_min());
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    dlg.no_footer = true;
    dlg.on_render = wheel_render;
    dlg.on_key    = wheel_key;
    dlg.on_poll   = wheel_poll;
    dlg.on_touch  = wheel_touch;
    os_dialog_push(ctx, &dlg);
}
