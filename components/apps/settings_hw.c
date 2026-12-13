/**
 * settings_hw.c — 设置页「电池信息」与「硬件自检 / 硬件配置」（2026-12-13 抽出）
 *
 * 两块都是"读硬件状态"的只读/开关弹窗，与页面其他设置没有共享状态：
 *   · 电池信息：电压波形图（board_battery_wave）+ 实时刷新
 *   · 硬件自检/配置：hw_cfg 检测位、GPS 三态、可开关项
 * 对 page_settings 只暴露 settings_hw_open_battery()；
 * 硬件自检仍用 settings_menu_open_hw_selfcheck()，因为 WiFi 菜单也要调它。
 */
#include "settings_hw.h"
#include "settings_menu.h"

#include "os.h"
#include "ui_common.h"
#include "board_battery.h"
#include "hw_cfg.h"
#include "board_pins.h"   /* ★ 板型能力位: 无触摸/无 GPS 的板如实显示"本板无此功能" */
#include "gps.h"
#include "str_trunc.h"
#include "esp_log.h"

#include <stdio.h>
#include <string.h>

#define TAG "SETHW"

/* ============ 电池信息 (休眠与电源 → 电池信息) ============
 * 自绘整层弹窗 (on_render 全接管): 上方当前电压, 主体是**横向电压波形图**。
 *   数据 = board_battery_wave() 的真实采样点 (60s 一条, 存储 7 天, **显示窗口最长 24 小时**,
 *          24h=1440 点 > 720 上限 ⇒ 自动抽稀成 2 分钟一点),
 *   纵轴固定 3.3V(空) ~ 4.2V(满), 与电量换算同口径。
 * ★ 尺寸/底栏必须与 os_dialog 标准列表弹窗**完全一致** (linit 要求):
 *   350×250 (屏 400×300 − DLG_MARGIN 25×2) · 边框 2px ·
 *   底栏 = 40px 行高, 顶 = y + h − 4 − 40, 分隔线在其上一行且左右各内缩 6px, 文字居中。 */
#define BI_W       350                 /* = DLG_W: ui_screen_w() - 25*2 */
#define BI_H       250                 /* = DLG_H: ui_screen_h() - 25*2 */
#define BI_PAD     4                   /* = os_dialog 的 inner_pad */
#define BI_LINE_H  40                  /* = DLG_LINE_H (底栏行高) */
#define BI_V_MIN   3300u               /* 纵轴下限 mV */
#define BI_V_MAX   4200u               /* 纵轴上限 mV */
#define BI_FOOT_Y  (BI_H - BI_PAD - BI_LINE_H)   /* 底栏行顶 (相对弹窗): 206 */

static uint32_t s_bi_last_s;

/* 电压 → 图内 y (纵轴 3.3~4.2V 线性映射, 夹在画框内) */
static int bi_v_to_y(uint32_t mv, int gy0, int gy1) {
    if (mv < BI_V_MIN) mv = BI_V_MIN;
    if (mv > BI_V_MAX) mv = BI_V_MAX;
    int ih = gy1 - gy0 - 1;
    int y = gy1 - 1 - (int)((mv - BI_V_MIN) * (uint32_t)ih / (BI_V_MAX - BI_V_MIN));
    if (y < gy0 + 1) y = gy0 + 1;
    if (y > gy1 - 1) y = gy1 - 1;
    return y;
}

static bool batinfo_render(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)d; (void)ud;
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return true;

    const int bx = (UI_SCREEN_W - BI_W) / 2, by = (UI_SCREEN_H - BI_H) / 2;
    const int fty = by + BI_FOOT_Y;                 /* 底栏行顶 (绝对) */

    /* 白底 + 2px 边框. ⛔ 上方不要标题「电池信息」和横杠;
     *    波形**直接画在这个弹窗边框里**, 不再自画图框 (linit 2026-10-14)。 */
    fill_rect(lcd, bx, by, bx + BI_W - 1, by + BI_H - 1, ST7305_COLOR_WHITE);
    for (int k = 0; k < 2; k++) {
        draw_hline(lcd, bx + k, bx + BI_W - 1 - k, by + k, ST7305_COLOR_BLACK);
        draw_hline(lcd, bx + k, bx + BI_W - 1 - k, by + BI_H - 1 - k, ST7305_COLOR_BLACK);
        draw_vline(lcd, bx + k, by + k, by + BI_H - 1 - k, ST7305_COLOR_BLACK);
        draw_vline(lcd, bx + BI_W - 1 - k, by + k, by + BI_H - 1 - k, ST7305_COLOR_BLACK);
    }

    /* ---- 历史样本: 1 字节/分钟, 存储保留 7 天 (PSRAM + 按天 NVS), 绘制时按窗口抽稀 ---- */
    static EXT_RAM_BSS_ATTR bat_sample_t smp[BOARD_BATTERY_WAVE_MAX];
    /* 窗口 = 实际已有数据跨度, **最长只显示最近 24 小时** (linit 2026-10-26);
     * 不满 24h 时有几条就撑满整宽 ("实时填满"); 满 24h 后固定滚动看最近一天。 */
    uint32_t win = board_battery_hist_span_s();
    if (win > BOARD_BATTERY_SPAN_MAX) win = BOARD_BATTERY_SPAN_MAX;
    if (win < 600u) win = 600u;
    int n = board_battery_wave(smp, BOARD_BATTERY_WAVE_MAX, win);
    uint32_t now = board_battery_clock_s();
    uint32_t t0  = (now > win) ? (now - win) : 0;

    /* ---- 顶行: 电压靠左 / 百分比靠右 (linit: 贴两侧; 中间不显示时间) ---- */
    board_battery_status_t bat;
    uint32_t mv = 0, pct = 0;
    if (board_battery_read_cached(&bat) == ESP_OK) { mv = bat.voltage_mv; pct = bat.percent; }
    char vtxt[24];
    if (mv) snprintf(vtxt, sizeof(vtxt), "%u.%02uV", (unsigned)(mv / 1000), (unsigned)((mv % 1000) / 10));
    else    snprintf(vtxt, sizeof(vtxt), "无电池数据");
    const int ty = by + 8;
    draw_text(lcd, bx + 10, ty, vtxt, false);                       /* 左 */
    if (mv) {
        char ptxt[12];
        snprintf(ptxt, sizeof(ptxt), "%u%%", (unsigned)pct);
        draw_text(lcd, bx + BI_W - 10 - text_width(ptxt), ty, ptxt, false);   /* 右 */
    }

    /* ---- 电压波形: 直接铺在弹窗内框里 (横轴=时间) ---- */
    const int gx0 = bx + 6, gx1 = bx + BI_W - 7;
    const int gy0 = by + 36, gy1 = fty - 6;
    const int iw = gx1 - gx0 - 1;
    if (n >= 1 && win) {
        /* 相邻样本**直接连线** —— 曲线按真实时间铺在窗口里, 所以**深睡那段也被连起来**
         * (linit: "休眠的时候唤醒波形图, 中间也连接起来 这样就方便判断") */
        int px = -1, py = 0;
        for (int i = 0; i < n; i++) {
            if (smp[i].t < t0) continue;                       /* 窗口外的样本不画 */
            int x = gx0 + (int)((uint64_t)(smp[i].t - t0) * (uint32_t)iw / win);
            if (x > gx1) x = gx1;
            if (x < gx0) x = gx0;
            int y = bi_v_to_y(smp[i].mv, gy0, gy1);
            if (px < 0) { ui_draw_pixel(lcd, x, y, ST7305_COLOR_BLACK); px = x; py = y; continue; }
            int lasty = -1;
            for (int X = px; X <= x; X++) {
                int yy = (x == px) ? y : (py + (int)((int32_t)(y - py) * (X - px) / (x - px)));
                if (lasty < 0) ui_draw_pixel(lcd, X, yy, ST7305_COLOR_BLACK);
                else draw_vline(lcd, X, (lasty < yy) ? lasty : yy,
                                         (lasty < yy) ? yy : lasty, ST7305_COLOR_BLACK);
                lasty = yy;
            }
            px = x; py = y;
        }
    } else if (n == 0) {
        const char *ph = "采样中...";
        draw_text(lcd, gx0 + (gx1 - gx0 - text_width(ph)) / 2, gy0 + (gy1 - gy0) / 2 - 12, ph, false);
    }

    /* ---- 底栏 (与标准列表弹窗同几何: 分隔线在行上一行, 左右内缩 6px; 文字 40px 行内居中) ---- */
    draw_hline(lcd, bx + 6, bx + BI_W - 7, fty - 1, ST7305_COLOR_BLACK);
    const char *ok = "退出";
    draw_text(lcd, bx + BI_W / 2 - text_width(ok) / 2, fty + (BI_LINE_H - 24) / 2, ok, false);
    return true;
}

static bool batinfo_touch(ui_ctx_t *ctx, os_dlg_stack_t *d, int x, int y, void *ud) {
    (void)d; (void)ud;
    const int bx = (UI_SCREEN_W - BI_W) / 2, by = (UI_SCREEN_H - BI_H) / 2;
    const int fty = by + BI_FOOT_Y;
    if (x < bx || x > bx + BI_W - 1 || y < by || y > by + BI_H - 1) return false;
    if (y >= fty) os_dialog_pop(ctx);   /* 底部"退出"行 → 关掉本弹窗 */
    return true;                        /* 窗内点击一律消费, 不穿透到下层 */
}

static void batinfo_poll(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)d; (void)ud;
    /* 每秒刷一帧: 三个时长是秒级更新的; 电压本身 60s 才来一个新采样点 */
    uint32_t s = (uint32_t)(esp_timer_get_time() / 1000000);
    if (s != s_bi_last_s) { s_bi_last_s = s; ctx->needs_redraw = true; }
}

void settings_hw_open_battery(ui_ctx_t *ctx) {
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    dlg.no_footer = true;              /* 整层自绘 (含底部"退出") */
    dlg.on_render = batinfo_render;
    dlg.on_poll   = batinfo_poll;
    dlg.on_touch  = batinfo_touch;
    os_dialog_push(ctx, &dlg);
}

/* 电源与休眠子菜单 → 选中项
 * ★ 2026-11-22 linit: 移除顶部「硬件关机」开关（改由时钟芯片自动判定）。
 * ★ 2026-11-24 linit「省电模式」: 「壁纸时间」**恢复**为可调项(省电模式只是快速设置,
 *   打开时把它强制写成 1 分; 手动改即退出省电模式); 底部「省电模式」开关 (默认开)。
 * ★ 2026-11-24 linit: 「触摸唤醒」迁到「触摸与反馈」(它是触摸行为, 不是休眠策略)。
 *   索引: 0 壁纸时间 / 1 关机时间 / 2 电池信息 / 3 省电模式。 */
/* ============ ★ 硬件自检 / 硬件配置 (2026-10-16 linit 要求) ============ */
/* ★ 2026-11-20: 新增第 7 项「时钟」(HW_RTC, DS3231MZ+ 0x68)。
 *   名字取两字: 列表行 "时钟:未检测到(关)" = 24 字节, 仍在 items[30] 内不截断
 *   (叫"时间芯片"会到 30 字节被砍掉右括号)。 */
static const char *HWCFG_NAMES[7] = { "触摸", "SD卡", "音频", "电池", "GPS", "震动", "时钟" };

/* 自检页: 板型 + 6 项"检测到/未检测到(开/关)" + 最后一行"重新自检" */
static int hwsc_build(char lines[][28]) {
    int k = 0;
    /* ★ 2026-10-20: 板型挪到弹窗标题, 列表只剩 6 项硬件 + 重新自检 = 7 行。
     *   原来 8 行超出一屏, 要滚一屏才看到 GPS, 而滚动会回弹 ⇒ 点不到 GPS。 */
    for (int i = 0; i < HW_COUNT; i++) {
        /* ★ 2026-12-13: 先看能力位 —— 本板设计上没有的功能直接写明, 不显示"未检测到(关)"
         *   那种像是"没焊好/坏了"的误导状态。 */
        const board_pins_t *bp = board_pins_get();
        if ((hw_id_t)i == HW_GPS && !bp->cap_gps) {
            snprintf(lines[k++], 28, "%s:本板无接口", HWCFG_NAMES[i]);
            continue;
        }
        if ((hw_id_t)i == HW_TOUCH && !bp->cap_touch) {
            snprintf(lines[k++], 28, "%s:本板无触摸", HWCFG_NAMES[i]);
            continue;
        }
        /* ★★★ 2026-11-23 linit: GPS 必须分**三态**, 而且三态都要能一眼看懂:
         *   ① 休眠   = 已确认装了 + 当前处于软件待机(46µA) —— 不是"没检测到";
         *   ② 未检测到 = 已确认**没装**(探过一次没有, 之后不再碰) —— 用户可能需要焊;
         *   ③ 待识别 = 新固件第一次开机 / 刚点过"重新识别", 后台正在探。
         *   前两态靠 NVS (gps_probed + det 位) 持久区分, 所以重启后仍然准:
         *   不会出现"明明没装, 每次开机都显示检测了一会儿"。
         *   gps_power_state() 在 park 末尾会按实测还原成 SLEEP, 拆 UART 后照样读得到。 */
        const char *st;
        if ((hw_id_t)i == HW_GPS) {
            if (!hw_cfg_gps_probed()) {
                st = "待识别";
            } else if (!hw_cfg_detected(HW_GPS)) {
                st = "未检测到";
            } else {
                st = (gps_power_state() == GPS_POWER_SLEEP) ? "休眠" : "检测到";
            }
        } else {
            st = hw_cfg_detected((hw_id_t)i) ? "检测到" : "未检测到";
        }
        snprintf(lines[k++], 28, "%s:%s%s", HWCFG_NAMES[i], st,
                 hw_cfg_enabled((hw_id_t)i) ? "(开)" : "(关)");
    }
    snprintf(lines[k++], 28, "重新自检");
    return k;
}
static void hwsc_poll(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)ud;
    static uint32_t last = 0;
    uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (now - last < 1000) return;
    last = now;
    char L[8][28]; int n = hwsc_build(L);
    for (int i = 0; i < n; i++) str_trunc(d->items[i], sizeof(d->items[i]), L[i]);
    d->count = n; ctx->needs_redraw = true;
}
/* ★ 只有 音频/GPS/震动/时钟 可点击开关; 触摸/SD卡/电池 只显示不可点(linit 2026-10-16)
 * ★ 2026-11-20: 时钟(RTC) 可关 —— 关掉就不跑自动校时, 断电后时间归零。 */
static bool hwmg_clickable(int id) {
    return (id == HW_AUDIO || id == HW_GPS || id == HW_VIB || id == HW_RTC);
}
static int s_hwmg_id = -1;
static void hwmg_confirm_cb(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    if (result == 0 && s_hwmg_id >= 0) {          /* 0=确定 1=取消 */
        hw_id_t id = (hw_id_t)s_hwmg_id;
        hw_cfg_set_enabled(id, !hw_cfg_enabled(id));
    }
    s_hwmg_id = -1;
    os_dialog_pop(ctx);
    settings_menu_open_hw_selfcheck(ctx);                   /* 重开刷新状态 */
}
/* ★ 2026-10-20: GPS 是选装件 —— 没识别到也可以点它"重新识别一遍"
 *   (焊上模块后不用刷固件, 在这里点一次就行)。 */
static void hwsc_gps_reprobe_cb(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    if (result == 0) {
        extern void app_board_gps_probe_async(void);
        hw_cfg_gps_invalidate();          /* 清掉"未识别"的记录 ⇒ 允许重探 */
        app_board_gps_probe_async();      /* 后台探 (~1.5s), 完事列表自己刷新 */
        os_dialog_toast(ctx, "正在识别 GPS…");
    }
    s_hwmg_id = -1;
    os_dialog_pop(ctx);
    settings_menu_open_hw_selfcheck(ctx);
}
static void hwsc_select(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    char L[8][28]; int n = hwsc_build(L);
    if (result == n - 1) {                 /* 最后一行 = 重新自检 */
        hw_cfg_rescan();
        os_dialog_pop(ctx);
        settings_menu_open_hw_selfcheck(ctx);
        /* 重新自检会换引脚表，但外设已按旧表初始化 ⇒ 必须重启才真正生效 */
        os_dialog_toast(ctx, "已重新自检，重启后生效");
        return;
    }
    /* 第 0..HW_COUNT-1 行 = 硬件项 (板型已挪到标题) */
    if (result >= 0 && result < HW_COUNT) {
        int id = result;
        if (!hwmg_clickable(id)) return;                 /* 触摸/SD/电池: 点击无反应 */
        /* ★ 无 GPS 接口的板: 不接受"重新识别"(连确认框都不弹) */
        if (id == HW_GPS && !board_pins_get()->cap_gps) return;
        if (!hw_cfg_detected((hw_id_t)id)) {
            /* 未检测到的只有 GPS 允许"重新识别"(选装件, 用户可能刚焊上) */
            if (id == HW_GPS) {
                s_hwmg_id = id;
                os_dialog_confirm_ex(ctx, "重新识别 GPS?", 0, -1, hwsc_gps_reprobe_cb, NULL);
            }
            return;
        }
        s_hwmg_id = id;
        char msg[48];
        snprintf(msg, sizeof(msg), "%s%s?", hw_cfg_enabled((hw_id_t)id) ? "禁用" : "启用",
                 HWCFG_NAMES[id]);
        os_dialog_confirm_ex(ctx, msg, 0, -1, hwmg_confirm_cb, NULL);   /* 左确定/右取消 */
    }
}
void settings_menu_open_hw_selfcheck(ui_ctx_t *ctx) {
    os_dlg_stack_t dlg; memset(&dlg, 0, sizeof(dlg));
    char L[8][28]; int n = hwsc_build(L);
    for (int i = 0; i < n; i++) str_trunc(dlg.items[i], sizeof(dlg.items[i]), L[i]);
    dlg.count = n; dlg.sel = -1; dlg.on_poll = hwsc_poll; dlg.cb = hwsc_select;
    snprintf(dlg.title, sizeof(dlg.title), "%s", hw_cfg_board_name());   /* 板型显示在标题 */
    os_dialog_push(ctx, &dlg);
}

/* 配置页(2026-10-16 linit 定): 只列"已检测到"的硬件; 没检测到的不显示;
 * 已识别的无论当前开/关都列出, 点一下即切换并立即存 NVS */
static int s_hwcfg_list[HW_COUNT];       /* 行号 → hw_id 映射(只含检测到的) */
static void open_hw_cfg_dlg(ui_ctx_t *ctx);
static void hwcfg_pass1(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    if (result < 0) return;
    int n = 0;
    for (int i = 0; i < HW_COUNT; i++) if (hw_cfg_detected((hw_id_t)i)) n++;
    if (result >= n) return;
    hw_id_t id = (hw_id_t)s_hwcfg_list[result];
    hw_cfg_set_enabled(id, !hw_cfg_enabled(id));
    os_dialog_pop(ctx);
    open_hw_cfg_dlg(ctx);                 /* 重开以刷新开关状态 */
}
static void open_hw_cfg_dlg(ui_ctx_t *ctx) {
    os_dlg_stack_t dlg; memset(&dlg, 0, sizeof(dlg));
    int n = 0;
    for (int i = 0; i < HW_COUNT; i++) {
        if (!hw_cfg_detected((hw_id_t)i)) continue;      /* ★没检测到的不显示 */
        s_hwcfg_list[n] = i;
        snprintf(dlg.items[n], sizeof(dlg.items[n]), "%s:%s", HWCFG_NAMES[i],
                 hw_cfg_enabled((hw_id_t)i) ? "开" : "关");
        n++;
    }
    if (n == 0) { os_dialog_toast(ctx, "没有检测到可配置的硬件"); return; }
    dlg.count = n; dlg.sel = 0; dlg.cb = hwcfg_pass1;
    os_dialog_push(ctx, &dlg);
}

