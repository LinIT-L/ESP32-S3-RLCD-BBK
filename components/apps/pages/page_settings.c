/**
 * page_settings.c — 设置 页面模块.
 *
 * 用 os_dialog 弹窗栈呈现: 主菜单 4 项 (显示配置/声音调整/无线连接/系统信息).
 *   - 显示与声音: 声音开关 / 字体 / 屏幕倒置 / 调整时间 / 黑暗模式
 *     (★ 2026-11-24: 「字体修改」二级入口与宋/黑体切换已删除, 字号直接在主菜单)
 *   - 声音调整: 声音开关 / 音量设置 / 震动开关
 *   - 无线连接: 蓝牙开关 / WiFi 开关 (开后显示"连接WiFi") / 连接WiFi → WiFi 键盘页
 *   - 系统信息: CPU/Flash/RAM/电池等
 * 设置经 NVS 持久化 (namespace os_settings).
 */
#include "os.h"
#include "apps_pages.h"       /* sponsor_qr_open: 请作者喝饮料全屏二维码 (os_dialog 整层) */
#include "lintos_version.h"   /* ★ 版本管理: 固件版本/构建信息唯一来源 */
#include "os_hw.h"
#include "settings_wifi.h"   /* 系统与连接 / 连接WiFi 流程 (2026-12-13 抽出) */
#include "settings_menu.h"
#include "settings_time.h"
#include "settings_hw.h"   /* 电池信息 / 硬件自检 (2026-12-13 抽出) */   /* 日期/时间 + 壁纸/关机时间 (2026-12-13 抽出) */   /* 跨文件回调: 系统信息 / 硬件自检 / 只读列表 noop */
#include "st7305.h"       /* st7305_set_inversion: 暗黑模式(面板反色) */
#include "ui_common.h"
#include "wallpapers.h" /* 屏保/省电: wp_screensaver_touch_wake_enabled / wp_eco_* / wp_shut_mins_norm */
#include "power_stat.h"  /* 电池信息页: 运行/睡眠/上次充电至今 三个时长 */
#include "input.h"       /* input_consume_tap / input_get_touch_pos (时间滚轮), esp_util.h */
#include "esp_attr.h"
#include "font_zh.h"
#include "glyph.h"       /* 统一字形入口 (2026-11-24: 字号 16/24 各取原生宋体) */
#include "audio_player.h"
#include "vibrator.h"
#include "haptic.h"      /* ★ 2026-11-24: 「丰富震动」开关 (效果库唯一归属, 含 NVS 持久化) */
#include "gps.h"          /* gps_power_state(): 硬件管理里 GPS 显示"休眠"而非"未检测到" */
#include "svc_rtc.h"      /* 手动设完时间立刻写回 DS3231 时间芯片 */
#include "svc_time.h"     /* ★ 2026-11-24: 手动设时统一走 svc_time（唯一写时间入口） */
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "board_battery.h"
#include "hw_cfg.h"
#include "nv.h"
#include "svc_cfg.h"
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <sys/time.h>
#include "str_trunc.h"   /* str_trunc(): 短字段的有意截断拷贝 */

/* 性能监视: 2026-11-03 起**只从「应用中心→应用→系统」进**(独立应用页)。
 * 本页的「性能监视」菜单项已删除, 不再需要 perfmon_open()。
 * (page_perfmon.c 里那个 350×250 弹窗实现仍在, 只是没有 UI 入口了。) */

#define TAG "PSET"
#define SET_NS "os_settings"

/* 主菜单 5 项 (2026-10-29 按 linit 目标结构调整):
 *   显示与声音 / 触摸与反馈 / 电源与休眠 / 系统与连接 / 请作者喝杯饮料
 * 变化: 原「显示与时间」「声音与反馈」合并为「显示与声音」;
 *       震动两项从声音里独立出来, 与新增的「触摸校正」组成「触摸与反馈」;
 *       「休眠与电源」改名「电源与休眠」（功能不变）; 「网络与系统」改名「系统与连接」。 */
static const char *const s_set_items[5] = {
    "\xe6\x98\xbe\xe7\xa4\xba\xe4\xb8\x8e\xe5\xa3\xb0\xe9\x9f\xb3",              /* 显示与声音 */
    "\xe8\xa7\xa6\xe6\x91\xb8\xe4\xb8\x8e\xe5\x8f\x8d\xe9\xa6\x88",              /* 触摸与反馈 */
    "\xe7\x94\xb5\xe6\xba\x90\xe4\xb8\x8e\xe4\xbc\x91\xe7\x9c\xa0",              /* 电源与休眠 */
    "\xe7\xb3\xbb\xe7\xbb\x9f\xe4\xb8\x8e\xe8\xbf\x9e\xe6\x8e\xa5",              /* 系统与连接 */
    "\xe8\xaf\xb7\xe4\xbd\x9c\xe8\x80\x85\xe5\x96\x9d\xe6\x9d\xaf\xe9\xa5\xae\xe6\x96\x99",  /* 请作者喝杯饮料 */
};

/* 震动开关状态 (vibrator 无 get, 自行跟踪 + NVS). V1.2.x: 拆为 UI / 游戏 两个独立通道 */
/* ★ 2026-12-13: 本文件不再保存震动开关副本 —— 状态与 NVS 持久化都归 vibrator
 *   (vibrator_ui_enabled / vibrator_game_enabled + setter)。副本会和底层漂移。 */
/* 暗黑模式三态 (V1.3.x): 0=关闭 1=暗黑UI模式(除游戏外全反色) 2=全部暗黑模式(含游戏全反色).
 * 面板反色 (黑↔白) 由 st7305_set_inversion 实现; "暗黑UI"在进入游戏时自动恢复正常,
 * 退出游戏恢复反色 — 由 service tick 监听 input_is_game_mode() 驱动. */
static int s_dark = 0;   /* 0/1/2 */
static bool s_scr_inv = false;   /* ★ 2026-12-15: 屏幕倒置 (180°, NVS "scrinv") */
/* V1.3.x: 保存 lcd 供 gamemode 回调同步反色 (游戏阻塞主循环, service tick 不生效,
 * 需在进出游戏瞬间由 input_set_gamemode_cb 即时调用 settings_dark_apply_lcd) */
static st7305_handle_t *s_dark_lcd = NULL;

/* ============ NVS 持久化 ============ */
static void settings_save_u8(const char *k, uint8_t v) {
    svc_cfg_set_u8(SET_NS, k, v);
}
/* 按当前暗黑模式 + 游戏态应用反色 (0=关 1=UI反色 2=全部反色).
 * 供 开机(main) / 设置页切换 / service tick(进出游戏) 三处调用. */
static void settings_dark_apply_lcd(st7305_handle_t *lcd) {
    if (!lcd) return;
    /* 反色判定: 模式2=全部反色(含游戏); 模式1=除游戏外反色; 模式0=不反色.
     * game mode 由 input_is_game_mode() 提供 (引擎进 eng_task_run_loop 时为 true). */
    bool inv = (s_dark == 2) || (s_dark == 1 && !input_is_game_mode());
    st7305_set_inversion(lcd, inv);
}
/* 开机应用暗黑模式 (读 NVS → 面板反色). main 在 LCD 初始化后调用.
 * V1.3.x 三态化: 新 key "darkm" 存 0/1/2; 旧 key "dark"(0/1) 仅作首次迁移 (旧 1=全局反色 → 2 全部暗黑). */
void settings_apply_dark(st7305_handle_t *lcd) {
    s_dark = 0;
    s_dark_lcd = lcd;   /* V1.3.x: 保存供 gamemode 回调同步反色 (游戏阻塞主循环, service 不生效) */
    nvs_handle_t h;
    if (nv_open(SET_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nv_get_u8(h, "darkm", &v) == ESP_OK) {
            s_dark = (v <= 2) ? (int)v : 2;
        } else if (nv_get_u8(h, "dark", &v) == ESP_OK) {
            s_dark = (v != 0) ? 2 : 0;   /* 旧 1 → 全部暗黑, 行为不变 */
        }
        nv_close(h);
    }
    settings_dark_apply_lcd(lcd);
}
/* 保存暗黑模式 (写新 key "darkm", 不污染旧 key) */
static void settings_save_dark(void) { settings_save_u8("darkm", (uint8_t)s_dark); }
/* ★ 2026-12-15: 开机应用「屏幕倒置」(读 NVS "scrinv" → 恢复显示方向; main 在 LCD 就绪后调用,
 *   与 settings_apply_dark 同级: 早于 Logo 绘制, 开机第一帧就是用户要的方向). */
void settings_apply_screen_invert(st7305_handle_t *lcd) {
    s_scr_inv = false;
    nvs_handle_t h;
    if (nv_open(SET_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nv_get_u8(h, "scrinv", &v) == ESP_OK) s_scr_inv = (v != 0);
        nv_close(h);
    }
    ui_screen_invert_set(s_scr_inv);
    input_set_screen_rotation(ui_screen_invert_restore(lcd));
}
static void settings_load(void) {
    nvs_handle_t h;
    if (nv_open(SET_NS, NVS_READONLY, &h) != ESP_OK) return;
    /* ⚠ 音量 "vol" / 声音开关 "snd_on" 由 audio_player_init() 恢复;
     *   震动 "vib_ui"/"vib_game" 由 vibrator_init() 恢复 —— 本页不再重复读/写,
     *   保证每项设置只有一个归属 (页面只做 setter/getter)。
     * ★ 2026-10-24: "触摸反馈"已并入 UI 震动, 旧键 vib_key 不再读取。 */
    nv_close(h);
}

/* 系统信息弹窗内容 */
static char s_info_lines[8][32];
static int  s_info_n;
static void build_sysinfo(void) {
    /* 直接 snprintf 进固定缓冲(32B x 8), 免中间缓冲+strcpy, 天然边界安全.
     * ★ 2026-10-02 版本管理整合: 版本号/构建信息一律取自 lintos_version.h 的接口,
     *   **不再硬编码**（旧代码这里写死 "1.3", 而代码已到 V1.7.x → 显示的版本是错的）。
     *   中文 3 字节/字符, 故用 %.*s 显式限长, 避免 -Wformat-truncation。 */
    /* ★ 2026-10-16: 行号紧凑排列(0..4) —— 删掉"内部版本"后必须连续编号, 否则中间空行 */
    snprintf(s_info_lines[0], sizeof(s_info_lines[0]),
             "\xe7\x89\x88\xe6\x9c\xac\xe5\x8f\xb7:%.18s", os_version_public());   /* 版本号:1.4 */
    /* ★★★ 2026-10-18 linit: 核心内存用**英文标签 + KB 单位**显示, 只显示空闲量。
     *   RAM = 内核内部 RAM(最紧张的资源), PSRAM = 外部 8MB。 */
    snprintf(s_info_lines[1], sizeof(s_info_lines[1]),
             "RAM:%uKB",                  /* 核心内部 RAM 空闲 KB */
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    snprintf(s_info_lines[2], sizeof(s_info_lines[2]),
             "PSRAM:%uKB",                /* 外部 PSRAM 空闲 KB */
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    snprintf(s_info_lines[3], sizeof(s_info_lines[3]),
             "\xe4\xbd\x9c\xe8\x80\x85\xe4\xbf\xa1\xe6\x81\xaf:LinIT"); /* 作者信息:LinIT */
    snprintf(s_info_lines[4], sizeof(s_info_lines[4]),
             "\xe6\x9e\x84\xe5\xbb\xba:%.24s", os_build_stamp());       /* 构建:2026-10-02 11:00 */
    /* ★ 2026-10-18 linit: 删掉"提交:xxx" 那一行 —— 内容是 git 描述(v1.4.0-3-g88140ce)，
     *   英文+哈希对用户没意义，需要看版本时看"版本号/构建"两行就够。 */
    s_info_n = 5;
}

/* 日期/时间滚轮、壁纸/关机时间已迁到 settings_time.c（2026-12-13）。
 * 本文件只保留显示/声音、触摸反馈、锁屏策略、系统信息与硬件自检。 */
/* 字号档位缓存: draw_text 每帧都会问字号, 不能每次都开 NVS */
static int s_font_size = -1;   /* -1 = 未加载 */
static int font_size_get(void) {
    if (s_font_size >= 0) return s_font_size;
    int v = 4;                                   /* 默认 24px = 原生字模 */
    nvs_handle_t h;
    if (nv_open(SET_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t x = 0;
        if (nv_get_u8(h, "font_size", &x) == ESP_OK) v = (x == 0) ? 0 : 4;  /* 只认两档 */
        nv_close(h);
    }
    s_font_size = v;
    return v;
}
void settings_font_size_set(int v) {
    if (v != 0 && v != 4) v = 4;
    if (s_font_size == v) return;
    s_font_size = v;
    settings_save_u8("font_size", (uint8_t)v);
}
int settings_font_size(void) { return font_size_get(); }   /* 档位 0..4 供主菜单标签调字号 */

/* 字体族开机恢复 —— 必须在**第一次绘制之前**调用。
 * ★ 2026-11-24: 族已不参与选源 (glyph 现在按目标字号取原生宋体), 这里保留只为
 *   兼容 NVS 里可能存着的 font_fam 值; 调不调都不再影响任何字形。
 * 字体族本身存在 glyph 模块内存里, NVS 读写留在本文件 (apps 层), 保持分层单向。 */
void settings_font_apply(void) {
    uint8_t v = GLYPH_FAM_HEI;
    nvs_handle_t h;
    if (nv_open(SET_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nv_get_u8(h, "font_fam", &v) != ESP_OK) v = GLYPH_FAM_HEI;
        nv_close(h);
    }
    glyph_set_family((v < GLYPH_FAM_MAX) ? (glyph_fam_t)v : GLYPH_FAM_HEI);
}

/* ---- 暗黑模式滚轮: 关闭 / 暗黑UI模式(除游戏外反色) / 全部暗黑模式(含游戏) ---- */
static void on_dark_wheel(ui_ctx_t *ctx, int sel, void *ud) {
    (void)ud;
    if (sel < 0) return;   /* 取消: 不修改 */
    s_dark = sel;          /* 0/1/2 */
    settings_save_dark();
    settings_dark_apply_lcd(ctx ? ctx->lcd : NULL);
    if (sel == 0)      os_dialog_toast(ctx, "\xe6\x9a\x97\xe9\xbb\x91\xe6\xa8\xa1\xe5\xbc\x8f\xe5\x85\xb3");   /* 暗黑模式关 */
    else if (sel == 1) os_dialog_toast(ctx, "\xe6\x9a\x97\xe9\xbb\x91UI\xe6\xa8\xa1\xe5\xbc\x8f");          /* 暗黑UI模式 */
    else               os_dialog_toast(ctx, "\xe5\x85\xa8\xe9\x83\xa8\xe6\x9a\x97\xe9\xbb\x91\xe6\xa8\xa1\xe5\xbc\x8f"); /* 全部暗黑模式 */
}
static void open_dark_dlg(ui_ctx_t *ctx) {
    static const char *ptrs[3] = {
        "\xe5\x85\xb3\xe9\x97\xad",          /* 关闭 */
        "\xe6\x9a\x97\xe9\xbb\x91UI\xe6\xa8\xa1\xe5\xbc\x8f",       /* 暗黑UI模式 */
        "\xe5\x85\xa8\xe9\x83\xa8\xe6\x9a\x97\xe9\xbb\x91\xe6\xa8\xa1\xe5\xbc\x8f", /* 全部暗黑模式 */
    };
    /* 2026-10-29 linit: 只有 3 个选项, 用滚轮会觉得上下留白不均;
     * 改成列表弹窗 —— 三项平铺、弹窗高度随项数收紧, 视觉上自然居中。 */
    os_dialog_list(ctx, "", ptrs, 3, s_dark, on_dark_wheel, NULL);
}

/* 电源与休眠子菜单: 壁纸时间 / 关机时间 / 电池信息 / 省电模式 (开关类在最下面) */
/* 壁纸时间 (os_wp/min): 无操作多久 → 进壁纸/屏保。0 = 不自动进入。
 * ★ 2026-11-24 linit: 从"被省电模式固定 1 分钟"恢复为用户可调项。
 *   省电模式只是**一键快速设置**(打开时把这里强制写成 1 分), 手动改即退出省电模式。 */
/* 电池信息与硬件自检/配置已迁到 settings_hw.c（2026-12-13）。 */
/* ==== 电源与休眠: 行 = 动态列表 ====
 * 2026-12-13 (linit): 「硬件关机」「插USB保活」两项**不再显示**
 *   （硬件关机: 有 LTC2954 的板始终启用; 插USB保活: 仅带插电检测硬件的板启用）。
 *   从列表里移除，避免用户误关导致关不了机 / 插电脑仍到点休眠。 */
enum { SG_WP, SG_SHUT, SG_BAT, SG_ECO, SG_MAX };

static int sg_rows(int ids[SG_MAX]) {
    int n = 0;
    ids[n++] = SG_WP;
    ids[n++] = SG_SHUT;
    ids[n++] = SG_BAT;
    ids[n++] = SG_ECO;
    return n;
}

static void sg_label(int id, char *b, size_t cap) {
    char span[12];
    switch (id) {
    case SG_WP: {
        int wm = settings_time_wp_min();
        if (wm <= 0) snprintf(b, cap, "壁纸时间:不进入");
        else { settings_time_fmt_span(wm, span, sizeof(span)); snprintf(b, cap, "壁纸时间:%s", span); }
        break;
    }
    case SG_SHUT: {
        int sm = settings_time_shut_min();
        if (sm <= 0) snprintf(b, cap, "关机时间:不关机");
        else { settings_time_fmt_span(sm, span, sizeof(span)); snprintf(b, cap, "关机时间:%s", span); }
        break;
    }
    case SG_BAT:     snprintf(b, cap, "电池信息"); break;
    case SG_ECO:     snprintf(b, cap, "省电模式:%s", wp_eco_enabled() ? "开" : "关"); break;
    default:         b[0] = 0; break;
    }
}

static void on_sleepgrp_select(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    int ids[SG_MAX];
    int n = sg_rows(ids);
    if (result < 0 || result >= n) return;
    int id = ids[result];

    switch (id) {
    case SG_WP:      settings_time_open_wp_min(ctx);   return;
    case SG_SHUT:    settings_time_open_shut_min(ctx); return;
    case SG_BAT:     settings_hw_open_battery(ctx);    return;
    case SG_ECO: {
        bool on = !wp_eco_enabled();
        /* 打开省电模式 = 一键快速设置: 壁纸时间 1 分、关机时间 3 分 + 闲置关无线电。
         * 两项设置仍显示在列表里，用户看到的就是当前实际生效值。 */
        wp_eco_set_enabled(on);
        os_dialog_pop(ctx);
        settings_menu_open_sleepgrp(ctx, result);
        os_dialog_toast(ctx, on ? "省电模式已开" : "省电模式已关");
        return;
    }
    default: return;
    }
}

void settings_menu_open_sleepgrp(ui_ctx_t *ctx, int sel) {
    char items[SG_MAX][40];
    const char *ptrs[SG_MAX];
    int ids[SG_MAX];
    int n = sg_rows(ids);
    for (int i = 0; i < n; i++) {
        sg_label(ids[i], items[i], sizeof(items[i]));
        ptrs[i] = items[i];
    }
    sel = (sel < 0) ? 0 : (sel >= n ? n - 1 : sel);
    os_dialog_list(ctx, "电源与休眠", ptrs, n, sel, on_sleepgrp_select, NULL);
}

/* ---- 声音调整弹窗: 声音开关/音量/震动 (动态显示状态) ---- */
static void open_snd_dlg(ui_ctx_t *ctx, int sel);
/* 音量滚轮: 0-9 档; 完成后刷新声音弹窗音量显示 */
static void on_vol_wheel(ui_ctx_t *ctx, int sel, void *ud) {
    (void)ud;
    if (sel >= 0 && sel < AUDIO_VOL_STEPS) {
        /* ★ 音量统一入口: 只调它, 持久化由 audio_player 自己负责 (存百分比)。
         *   ⛔ 不要再在这里 settings_save_u8("vol", sel) —— 两处存档会不一致。 */
        audio_player_set_volume(audio_player_vol_to_percent(sel));
    }
    os_dialog_mark_handled(ctx);   /* 阻止自动弹栈, 由下面自行替换刷新 */
    os_dialog_pop(ctx);            /* 滚轮 */
    os_dialog_pop(ctx);            /* 声音弹窗 */
    open_snd_dlg(ctx, 1);
}
static void open_vol_dlg(ui_ctx_t *ctx) {
    static const char *ptrs[10] = { "0", "1", "2", "3", "4", "5", "6", "7", "8", "9" };
    int cur = audio_player_vol_to_step(audio_player_get_volume());
    os_dialog_wheel(ctx, ptrs, AUDIO_VOL_STEPS, cur, on_vol_wheel);
}
static void on_snd_select(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    if (result == 0) {   /* 声音开关 */
        bool m = !audio_player_is_muted();
        audio_player_set_muted(m);
        /* ★ 2026-11-22: 这里原来还有一行 settings_save_u8("snd_on", ...) —— 已删。
         *   静音持久化归 audio_player_set_muted() 自己负责(唯一真相源),
         *   页面再存一份会和 Lua app.mute / 快捷栏改的值互相覆盖。 */
    } else if (result == 1) {   /* 音量 → 滚轮选档 0-9 */
        open_vol_dlg(ctx);
        return;
    } else if (result == 2) {   /* UI 震动开关 */
        /* ★ 持久化与状态都在 vibrator 内部 (单一归属) */
        vibrator_set_ui_enabled(!vibrator_ui_enabled());
    } else if (result == 3) {   /* 游戏震动开关 */
        vibrator_set_game_enabled(!vibrator_game_enabled());
    } else {
        return;   /* 返回/其它: 不刷新 */
    }
    /* 原地替换刷新 (先弹当前层再压回, 层级不加深; 返回直接回设置主菜单).
     * V1.3.x: 高亮刚操作的行 (sel=result), 触摸/按键选择对应选项即时变黑反馈 */
    os_dialog_pop(ctx);
    open_snd_dlg(ctx, result);
}
static void open_snd_dlg(ui_ctx_t *ctx, int sel) {
    char items[4][30];
    const char *ptrs[4];
    snprintf(items[0], sizeof(items[0]), "\xe5\xa3\xb0\xe9\x9f\xb3:%s", audio_player_is_muted() ? "\xe5\x85\xb3" : "\xe5\xbc\x80");  /* 声音:关/开 */
    snprintf(items[1], sizeof(items[1]), "\xe9\x9f\xb3\xe9\x87\x8f:%d", /* 音量:N */
             audio_player_vol_to_step(audio_player_get_volume()));
    snprintf(items[2], sizeof(items[2]), "UI\xe9\x9c\x87\xe5\x8a\xa8:%s", vibrator_ui_enabled() ? "\xe5\xbc\x80" : "\xe5\x85\xb3");  /* UI震动:开/关 */
    snprintf(items[3], sizeof(items[3]), "\xe6\xb8\xb8\xe6\x88\x8f\xe9\x9c\x87\xe5\x8a\xa8:%s", vibrator_game_enabled() ? "\xe5\xbc\x80" : "\xe5\x85\xb3");  /* 游戏震动:开/关 */
    ptrs[0] = items[0]; ptrs[1] = items[1]; ptrs[2] = items[2]; ptrs[3] = items[3];
    sel = (sel < 0) ? 0 : (sel > 3 ? 3 : sel);
    os_dialog_list(ctx, "", ptrs, 4, sel, on_snd_select, NULL);
}

/* ==================== 显示与声音 (2026-10-29) ====================
 * 合并原「显示与时间」与「声音与反馈」：
 *   前 3 项 = 目标结构要求的 黑暗模式 / 声音开关 / 音量;
 *   后 2 项 = 原有的日期更改 / 时间调整（按"暂不删除"要求保留, 只调顺序）。
 * 深色模式仍是三态 (关/暗黑UI/全部), 复用 s_dark + open_dark_dlg, 未改底层。 */
static void open_av_dlg(ui_ctx_t *ctx, int sel);
static void open_touchfb_dlg(ui_ctx_t *ctx, int sel);

/* ===== 「字体修改」二级入口已删除 (2026-11-24 linit) =====
 * 原二级弹窗有两项: ①字体: 宋体 ⇄ 黑体   ②字号: 16px ⇄ 24px。
 * 按要求:
 *   · 宋/黑体切换项整个删掉。而且后续查清: 24px 那套原生点阵(HZK24S)本来就是
 *     **宋体**, 固件里从来没有过黑体字库 —— 那个选项的命名一直是错的;
 *   · 字号保留, 不再套二级弹窗, 直接放在「显示与声音」主菜单点一下切换;
 *     标签直接显示档位:「字体:大」=24px /「字体:小」=16px。两档各自命中自己的原生宋体 (16px=文泉驿点阵宋16, 24px=HZK24S),
 *     全程不缩放 (见 glyph.c 的选源逻辑)。
 * 因此 on_font_select() / open_font_dlg() 两个函数已一并删除。 */

static void on_av_select(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    switch (result) {
    case 0: {                                    /* 声音开关 */
        bool m = !audio_player_is_muted();
        audio_player_set_muted(m);
        /* ★ 2026-11-22: 持久化已由 audio_player 自己负责, 此处不再重复写 snd_on */
        break;
    }
    case 1:                                      /* 字体:大小 —— 点一下 16px ⇄ 24px */
        settings_font_size_set(font_size_get() == 0 ? 4 : 0);
        break;
    case 2: {                                    /* ★ 2026-12-16 屏幕倒置 (180°) */
        s_scr_inv = !s_scr_inv;
        settings_save_u8("scrinv", s_scr_inv ? 1 : 0);
        ui_screen_invert_set(s_scr_inv);
        input_set_screen_rotation(ui_screen_invert_restore(ctx->lcd));
        break;
    }
    case 3:                                      /* ★ 2026-12-16 调整时间: 日期+时间合并流程 */
        settings_time_open_datetime(ctx, 2);
        return;
    case 4: open_dark_dlg(ctx); return;          /* 黑暗模式: 压三级弹窗, 本层保持 */
    default: return;
    }
    os_dialog_pop(ctx);
    open_av_dlg(ctx, result);
}

static void open_av_dlg(ui_ctx_t *ctx, int sel) {
    char items[5][40];
    const char *ptrs[5];
    /* ★ 2026-12-16: 顺序 = 声音 → 字体 → 屏幕倒置 → 调整时间 → 黑暗模式。
     *   ①标签**直接显示当前档位**:「字体:大」=24px /「字体:小」=16px;
     *   ②「屏幕倒置」= 180° 全局显示, 开/关即时生效并持久化;
     *   ③「调整时间」= 原「调整日期」+「修改时间」合并 (先调日期、确认后调时间,
     *     最后确认一次性写 RTC); ④「黑暗模式」= 三态压三级弹窗。 */
    snprintf(items[0], sizeof(items[0]), "\xe5\xa3\xb0\xe9\x9f\xb3:%s",                            /* 声音:%s */
             audio_player_is_muted() ? "\xe5\x85\xb3" : "\xe5\xbc\x80");                           /* 关 / 开 */
    /* 字体:大/小 —— font_size_get() 0=16px, 4=24px (与 settings_font_size 的档位表一致) */
    snprintf(items[1], sizeof(items[1]), "\xe5\xad\x97\xe4\xbd\x93:%s",                            /* 字体:%s */
             font_size_get() == 0 ? "\xe5\xb0\x8f" : "\xe5\xa4\xa7");                              /* 小(16px) / 大(24px) */
    snprintf(items[2], sizeof(items[2]), "\xe5\xb1\x8f\xe5\xb9\x95\xe5\x80\x92\xe7\xbd\xae:%s",    /* 屏幕倒置:%s */
             s_scr_inv ? "\xe5\xbc\x80" : "\xe5\x85\xb3");                                          /* 开 / 关 */
    snprintf(items[3], sizeof(items[3]), "\xe8\xb0\x83\xe6\x95\xb4\xe6\x97\xb6\xe9\x97\xb4");      /* 调整时间 */
    snprintf(items[4], sizeof(items[4]), "\xe9\xbb\x91\xe6\x9a\x97\xe6\xa8\xa1\xe5\xbc\x8f");      /* 黑暗模式 */
    for (int i = 0; i < 5; i++) ptrs[i] = items[i];
    sel = (sel < 0) ? 0 : (sel > 4 ? 4 : sel);
    os_dialog_list(ctx, "", ptrs, 5, sel, on_av_select, NULL);
}


/* ==================== 触摸与反馈 (2026-10-29) ====================
 * 菜单震动 / 游戏震动：状态与持久化都在 vibrator (vibrator_ui_enabled 等),
 * 本页只调 setter/getter —— NVS 键 vib_ui / vib_game 由 vibrator 统一读写。
 * 触摸校正: 2026-10-29 linit 决定不做 —— CST816 电容屏出厂 1:1, 无系统性偏差,
 *   与其加一个没有依据的校正, 不如不做(避免采样误差把坐标搞偏)。 */
static void open_touchfb_dlg(ui_ctx_t *ctx, int sel);

static void on_touchfb_select(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    if (result == 0) {
        vibrator_set_ui_enabled(!vibrator_ui_enabled());
    } else if (result == 1) {
        vibrator_set_game_enabled(!vibrator_game_enabled());
    } else if (result == 2) {
        /* ★ 2026-11-24: 「丰富震动」—— 只改"震得简单还是丰富", 不动上面两个"要不要震"。
         *   持久化与停播都在 haptic_set_rich() 里(单一归属), 关掉会立刻掐掉在播序列。 */
        haptic_set_rich(!haptic_rich_enabled());
    } else if (result == 3) {
        /* 触摸唤醒屏保: 开=触摸长按 1 秒唤醒屏保; 关=只认物理键/手柄。
         * 2026-11-24 从「电源与休眠」迁入 —— 归到"触摸"语义下更好找。 */
        wp_screensaver_set_touch_wake(!wp_screensaver_touch_wake_enabled());
    } else {
        return;
    }
    os_dialog_pop(ctx);
    open_touchfb_dlg(ctx, result);
}

static void open_touchfb_dlg(ui_ctx_t *ctx, int sel) {
    /* ★ 2026-11-24 linit: 「触摸唤醒」从 电源与休眠 移到这里 —— 它本质是**触摸**行为,
     *   不属于休眠策略; 开关类仍放分类末尾。
     *   索引: 0 菜单震动 / 1 游戏震动 / 2 丰富震动 / 3 触摸唤醒。 */
    char items[4][32];
    const char *ptrs[4];
    snprintf(items[0], sizeof(items[0]), "\xe8\x8f\x9c\xe5\x8d\x95\xe9\x9c\x87\xe5\x8a\xa8:%s",
             vibrator_ui_enabled() ? "\xe5\xbc\x80" : "\xe5\x85\xb3");
    snprintf(items[1], sizeof(items[1]), "\xe6\xb8\xb8\xe6\x88\x8f\xe9\x9c\x87\xe5\x8a\xa8:%s",
             vibrator_game_enabled() ? "\xe5\xbc\x80" : "\xe5\x85\xb3");
    snprintf(items[2], sizeof(items[2]), "\xe4\xb8\xb0\xe5\xaf\x8c\xe9\x9c\x87\xe5\x8a\xa8:%s",
             haptic_rich_enabled() ? "\xe5\xbc\x80" : "\xe5\x85\xb3");
    snprintf(items[3], sizeof(items[3]), "\xe8\xa7\xa6\xe6\x91\xb8\xe5\x94\xa4\xe9\x86\x92:%s",
             wp_screensaver_touch_wake_enabled() ? "\xe5\xbc\x80" : "\xe5\x85\xb3");
    for (int i = 0; i < 4; i++) ptrs[i] = items[i];
    sel = (sel < 0) ? 0 : (sel > 3 ? 3 : sel);
    os_dialog_list(ctx, "", ptrs, 4, sel, on_touchfb_select, NULL);
}

/* ---- 系统信息: 只读列表弹窗, 每秒刷新(内存等实时值) ---- */
void settings_menu_noop(ui_ctx_t *ctx, int result, void *ud) {
    (void)ctx; (void)result; (void)ud;   /* 只读, 项无操作; BACK 返回 */
}
static void info_refresh_poll(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)ud;
    static uint32_t last = 0;
    uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (now - last < 500) return;   /* 每 0.5s 重刷 */
    last = now;
    build_sysinfo();
    if (s_info_n > 8) s_info_n = 8;
    for (int i = 0; i < s_info_n; i++)
        snprintf(d->items[i], sizeof(d->items[i]), "%s", s_info_lines[i]);
    d->count = s_info_n;
    ctx->needs_redraw = true;
}

void settings_menu_open_info(ui_ctx_t *ctx) {
    build_sysinfo();
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    if (s_info_n > 8) s_info_n = 8;
    for (int i = 0; i < s_info_n; i++)
        snprintf(dlg.items[i], sizeof(dlg.items[i]), "%s", s_info_lines[i]);
    dlg.count = s_info_n;
    dlg.sel = -1;            /* 只读, 无选中 */
    dlg.on_poll = info_refresh_poll;
    dlg.cb = settings_menu_noop;
    os_dialog_push(ctx, &dlg);
}

/* ---- 主菜单: 弹窗栈嵌套 (选子项不关主菜单, 子弹窗 BACK 逐层返回) ---- */
static void on_settings_select(ui_ctx_t *ctx, int result, void *ud) {
    (void)ud;
    /* ★ 2026-12-13 规范化: 弹窗回调里**禁止直接 os_pop** —— 此刻弹窗还没关,
     *   os_pop 会先弹掉弹窗页、dlg_finish_top 再补一次才退到上一级, 属"双弹栈巧合"。
     *   统一改用 os_request_pop: 等弹窗真正关闭后由 os_tick 在下一帧退页。 */
    if (result < 0) os_request_pop(ctx);   /* 主菜单弹窗返回/取消 → 退出设置页 */
}

static bool settings_main_key(ui_ctx_t *ctx, os_dlg_stack_t *d, os_action_t a, void *ud) {
    (void)ud;
    switch (a) {
    case OS_ACTION_UP:
    case OS_ACTION_DOWN:
        /* 统一导航 API —— 循环含底部退出行, 不再硬编码 4 (曾导致选不到退出). */
        os_dialog_move_sel(ctx, d, (a == OS_ACTION_UP) ? -1 : +1);
        return true;
    case OS_ACTION_CONFIRM:
        if (d->sel >= d->count) return false;   /* 底部"返回"行 → 默认处理 (关闭) */
        switch (d->sel) {
        case 0: open_av_dlg(ctx, 0); break;          /* 显示与声音 (黑暗/声音/音量 + 日期时间) */
        case 1: open_touchfb_dlg(ctx, 0); break;     /* 触摸与反馈 (菜单震动/游戏震动/丰富震动/触摸唤醒) */
        case 2: settings_menu_open_sleepgrp(ctx, 0); break;    /* 电源与休眠 (原休眠与电源, 功能不变) */
        case 3: settings_wifi_open_dlg(ctx, 0); break;        /* 系统与连接 (WiFi/蓝牙/固件信息/存储空间) */
        case 4: sponsor_qr_open(ctx); break; /* 请作者喝杯饮料 → 全屏二维码 (os_dialog 整层, 不再压页面) */
        default: break;
        }
        return true;   /* 不关闭主菜单弹窗, 子弹窗压栈 (BACK 可逐层返回) */
    default:
        return false;   /* BACK/LEFT/RIGHT 走默认 */
    }
}

static void p_settings_enter(ui_ctx_t *ctx) {
    static bool s_loaded = false;
    if (!s_loaded) { settings_load(); s_loaded = true; }
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    dlg.count = 5;   /* 5 项: 显示与时间/声音与反馈/休眠与电源/网络与系统/请作者喝杯饮料 */
    for (int i = 0; i < 5; i++)
        snprintf(dlg.items[i], sizeof(dlg.items[i]), "%s", s_set_items[i]);
    dlg.sel = 0;
    dlg.on_key = settings_main_key;
    dlg.cb = on_settings_select;   /* BACK 关闭主菜单弹窗时 → 退出设置页 */
    os_dialog_push(ctx, &dlg);
}

/* ★ 2026-12-13 规范化: 纯弹窗页统一兜底 —— 弹窗被直清(clear_all/HOME/异常)时
 *   页面不能停在"什么都没有"的空壳上, 这里自动退回上一级 (与 usb_bt/usb_net 同策)。 */
static void p_settings_poll(ui_ctx_t *ctx) {
    if (os_dialog_depth() <= 0 && !os_dialog_toast_active()) os_pop(ctx);
}

static const os_module_t s_mod_settings = {
    .name       = "settings",
    .page_id    = OS_PAGE_SETTINGS,
    .on_enter   = p_settings_enter,
    .poll       = p_settings_poll,
    .fullscreen = false,
    /* 弹窗类页面: BACK 只关弹窗, 不弹"退出程序?" (见 os.h exit_confirm 注释 ②) */
};



/* ---- 暗黑模式游戏态同步 ----
 * 引擎进运行循环时 input_set_gamepad_gamemode(true) (游戏渲染中), 退出后=false.
 * 仅当 s_dark==1 (暗黑UI) 时反色随游戏态切换; ==2 (全部) 恒反色; ==0 (关闭) 恒不反色.
 * 关键: 游戏引擎运行是阻塞主循环的 (eng_task_run_loop while(1) / gam4980_emu_run),
 * 每帧 service tick 在游戏内不会执行 — 必须用 input_set_gamemode_cb 在进出游戏的
 * 瞬间即时同步, 否则"暗黑UI模式"进入游戏不会恢复正常 (画面仍反色). */
static void on_gamemode_changed(bool enabled) {
    (void)enabled;   /* settings_dark_apply_lcd 内部自判 input_is_game_mode() */
    settings_dark_apply_lcd(s_dark_lcd);
}

/* WiFi 连接结果后台轮询: 任意页面期间都能检测连接成功/失败并 toast 提示
 * (连接由"连接WiFi"密码页发起, 但连上可能发生在用户回到桌面之后). */
static const os_service_t s_svc_wifi_conn = {
    .name = "wifi_conn",
    .tick = settings_wifi_conn_poll,
};

void os_page_settings_register(void) {
    os_register(&s_mod_settings);
    os_register_service(&s_svc_wifi_conn);
    input_set_gamemode_cb(on_gamemode_changed);
}
