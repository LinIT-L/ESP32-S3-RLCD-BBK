/**
 * page_select_game.c — 游戏 页面模块 (3.3 游戏菜单样式复刻).
 *
 * 双栏统一模板 os_pane:
 *   左栏: [引擎优化] [全部?] [子文件夹...]  (引擎优化在列表最上方, 非单独按钮)
 *   右栏: 引擎优化 → 内联设置项 (直接切换值连 API, 不弹窗); 其余 → 游戏列表
 * 全屏 (不显示状态栏); 启动游戏走 gam4980 引擎 (阻塞运行).
 * 私有 state 一律 static 留在本文件.
 */
#include "os.h"
#include "sd_scan.h"
#include "os_pane.h"
#include "ui_common.h"
#include "gam4980_emu.h"
#include "engine_manager.h"
#include "input.h"
#include "favorites.h"
#include "esp_log.h"
#include "esp_attr.h"

#include "nv.h"
#include "svc_cfg.h"
#include "os_hw.h"        /* ★ 2026-10-30 按需蓝牙: os_hw_lease_acquire/release */
#include "bt_manager.h"   /* bt_manager_has_saved_pad (只读 NVS, 不初始化蓝牙) */
#include <string.h>
#include <stdio.h>
#include <dirent.h>

#define TAG "PGAME"

#define GAM_ROOT "/sdcard/roms/gam"

/* ==== 引擎优化设置 (3.3 游戏设置: 状态栏设置/显示模式/虚拟按键/抗锯齿) ====
 * 用 NVS 持久化 (namespace os_gset), 启动游戏时应用到 gam4980. */
typedef struct {
    uint8_t display_mode;   /* 0=点对点 1=全屏 2=拉伸 */
    uint8_t pic_opt;        /* 0=关 1=EPX 抗锯齿 */
    uint8_t vkey;           /* 0=关 1=开 2=自动 */
    uint8_t statusbar;      /* 0=隐藏 1=显示 */
    uint8_t key_sound;      /* 0=关 1=开  按键声音 (2026-09-29 新增) */
    uint8_t key_vib;        /* 0=关 1=开  触摸震动 (2026-09-29 新增) */
} gs_t;
static gs_t s_gs;

/* ★ 2026-10-30 按需蓝牙的租约 (幂等位图); 没配对过手柄时永远为空 → 不占内存 */
static os_hw_lease_t s_bt_lease;

/* ★ 2026-11-25: 系统级关机确认 (电源键长按 2s) — gam4980 自驱动引擎注入.
 * gam4980 不依赖 os, 由本页注入回调; ctx 静态保存(同时只有一个 BBK 实例). */
static ui_ctx_t *s_gam4980_ctx = NULL;
static void bbk_power_shutdown_cb(st7305_handle_t *lcd)
{
    (void)lcd;
    if (s_gam4980_ctx) os_power_shutdown_confirm(s_gam4980_ctx);
}

static bool is_gam(const char *name) {
    size_t len = strlen(name);
    return (len > 4) && (strcasecmp(name + len - 4, ".gam") == 0);
}

/* ==== 步步高: 某些分类(如"益智休闲")里的游戏放在子文件夹内, 需把"含 .gam 的文件夹"也当作一项 ==== */
static bool gam_ends_gam(const char *s) {
    size_t len = strlen(s);
    return (len > 4) && (strcasecmp(s + len - 4, ".gam") == 0);
}
/* 在 dir 及其两层子目录内查找第一个 .gam, 找到写入 out 返回 true */
static bool gam_find_in(const char *dir, char *out, size_t osz, int depth) {
    DIR *d = opendir(dir);
    if (!d) return false;
    struct dirent *e;
    bool found = false;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        if (gam_ends_gam(e->d_name)) { snprintf(out, osz, "%s/%s", dir, e->d_name); found = true; break; }
    }
    if (!found && depth < 2) {
        rewinddir(d);
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            if (e->d_type == DT_DIR) {
                char sub[256];
                /* 目录+名放不下就跳过: 不用被截断的路径去找游戏 */
                if (strlen(dir) + 1 + strlen(e->d_name) >= sizeof(sub)) continue;
                snprintf(sub, sizeof(sub), "%.*s/%.*s",
                         (int)sizeof(sub) / 2 - 1, dir, (int)sizeof(sub) / 2 - 1, e->d_name);
                if (gam_find_in(sub, out, osz, depth + 1)) { found = true; break; }
            }
        }
    }
    closedir(d);
    return found;
}
/* 带路径过滤: 直接 .gam 文件, 或内含 .gam 的文件夹 (含子目录) */
static bool gam_is_game_dir(const char *path, const char *name) {
    if (gam_ends_gam(name)) return true;
    if (name[0] == '.') return false;
    char full[256], tmp[256];
    snprintf(full, sizeof(full), "%s/%s", path, name);
    return gam_find_in(full, tmp, sizeof(tmp), 0);
}

/* ★ 2026-11-29: 退出确认包装 —— 把"框内长按到 3 秒"的逃生转成"退出 + 回桌面"。
 *   框里收到 HOME(无触摸机型 BOOT 长按 3s) 时, os_confirm_exit_blocking 返回 false
 *   并置一次性标志; 对游戏来说这不是"取消继续玩", 而是"强制回桌面"。
 *   所以这里返回 true(让引擎按确认退出收尾), 并记下 home 意图, 由 bbk_run 在
 *   引擎彻底 stop 之后调 os_request_home (与 page_engine 的 home_hard 同一时序)。 */
static bool s_bbk_home_after_exit = false;
static uint32_t s_last_exit_ms = 0;   /* 诊断: 退出时刻 (见 on_game_select 的"残留动作"日志) */
static bool bbk_exit_confirm(st7305_handle_t *lcd)
{
    bool ok = os_confirm_exit_blocking(lcd);
    if (os_confirm_home_take()) {
        s_bbk_home_after_exit = true;
        return true;
    }
    return ok;
}

/* 启动 BBK 引擎并阻塞运行 (对齐旧版 3.3 模板: init → load → run).
 *   gam_path != NULL : 装载该 .gam 后运行 —— 正常"选游戏"路径
 *   gam_path == NULL : 不装游戏, 冷启动系统 ROM → 电子词典自己的主界面
 *                      (「引擎优化 → 进入模拟界面」用) */
static void bbk_run(ui_ctx_t *ctx, const char *gam_path)
{
    esp_err_t r = gam4980_emu_init(ctx->lcd);
    if (r != ESP_OK) {
        ESP_LOGD(TAG, "emu 初始化失败: %s", esp_err_to_name(r));
        return;
    }
    if (gam_path) {
        ESP_LOGI(TAG, "启动: %s", gam_path);
        if (gam4980_emu_load(gam_path) != 0) {
            ESP_LOGD(TAG, "游戏加载失败: %s", gam_path);
            return;
        }
    } else if (gam4980_emu_boot_system() != 0) {
        ESP_LOGD(TAG, "系统启动失败 (引擎未就绪?)");
        return;
    }
    /* 引擎优化应用到引擎 (显示模式/虚拟按键/游戏内状态栏/抗锯齿) */
    gam4980_set_fullscreen((int)s_gs.display_mode);
    gam4980_set_vkey((int)s_gs.vkey);
    gam4980_set_status_bar(s_gs.statusbar != 0);
    gam4980_set_pic_opt((int)s_gs.pic_opt);   /* 抗锯齿 (0=关 1=EPX) */
    /* 按键声音 / 触摸震动 (2026-09-29 新增引擎优化项; BBK 由引擎自己发声音与震动) */
    gam4980_set_key_sound(s_gs.key_sound != 0);
    gam4980_set_key_vib(s_gs.key_vib != 0);
    /* V1.2 模块化: 注入引擎回调 — 破 os ⇄ gam4980 循环依赖 (引擎不再 include os.h) */
    gam4980_set_exit_confirm_cb(bbk_exit_confirm);
    /* ★ 2026-11-25: 系统级关机确认 (电源键长按 2s)。gam4980 是自驱动阻塞引擎,
     *   主循环分发跑不到, 必须走引擎内回调。ctx 用静态保存(同时只有一个 BBK 实例)。 */
    s_gam4980_ctx = ctx;
    gam4980_set_power_shutdown_cb(bbk_power_shutdown_cb);
    gam4980_set_statusbar_cb(svc_statusbar_draw_game);
    input_set_gamepad_nav_enabled(false);
    input_set_gamepad_gamemode(true);   /* V1.3.x: 步步高也是"游戏" — 暗黑UI模式(除游戏外反色)进入时恢复不反色 */
    /* ★ 2026-10-30 linit「蓝牙没启用就不要占内存」: 步步高是自驱动阻塞运行
     *   (gam4980_emu_run), 不走 eng_task_run_loop, 故在这里单独按需申请蓝牙。
     *   只读 NVS 预检: 从没配对过手柄 → 不申请, 全程 0 占用; 退出即 release 真拆栈。 */
    if (bt_manager_has_saved_pad()) os_hw_lease_acquire(&s_bt_lease, OS_HW_BT);
    s_bbk_home_after_exit = false;
    game_exit_result_t er = gam4980_emu_run();
    os_hw_lease_release(&s_bt_lease, OS_HW_BT);   /* 退出游戏即还蓝牙内存 (~71KB) */
    input_set_gamepad_gamemode(false);  /* V1.3.x: 退出步步高, 结束游戏模式标志 (暗黑UI恢复反色) */
    input_set_gamepad_nav_enabled(true);
    input_mark_activity();   /* V1.5.x: 同 eng_task_run_loop — 刷新主循环输入时钟, 防退出即进壁纸 */
    s_last_exit_ms = os_millis();   /* 诊断: 记录退出时刻 */
    if (er == GAME_EXIT_HOME || s_bbk_home_after_exit) {
        /* 长按退出键 3s: 不留在游戏列表, 直接回桌面 (os_tick 在引擎彻底 stop 后消费) */
        ESP_LOGI(TAG, "长按退出键 3s → 回桌面");
        os_request_home(ctx);
    } else {
        ctx->needs_redraw = true;   /* 游戏退出后重绘列表 */
    }
}

/* 右栏确认: 启动游戏 (对齐旧版 3.3 模板: init → load → run). */
/* ★ 2026-11-29 诊断: 用户报"按确认退出后游戏自己又打开"。
 *   退出/确认是同一次按压, 若按键抖动或收尾较慢, 残留的 CONFIRM 会在引擎返回后
 *   才被列表页取到 ⇒ 看起来就是"又进了一次游戏"。这里只记"距上次退出多久",
 *   不改行为; 复现时看间隔即可确认是不是残留动作 (而非用户连点)。 */
static void on_game_select(ui_ctx_t *ctx, os_pane_t *p,
                           const char *path, const char *name) {
    (void)p; (void)name;
    if (s_last_exit_ms) {
        uint32_t dt = (os_millis()) - s_last_exit_ms;
        if (dt < 1000)
            ESP_LOGW(TAG, "退出游戏后 %u ms 又收到启动请求 (疑似残留动作): %s",
                     (unsigned)dt, path);
    }
    /* 步步高: 若选中项是"含 .gam 的文件夹", 先解析出内部的 .gam 再运行 */
    char resolved[256];
    const char *run = path;
    if (!gam_ends_gam(path)) {
        if (gam_find_in(path, resolved, sizeof(resolved), 0)) run = resolved;
        else { ESP_LOGD(TAG, "未找到 .gam: %s", path); return; }
    }
    bbk_run(ctx, run);
}

/* ==== 引擎优化: NVS 持久化 ==== */
#define GSET_NS "os_gset"

static void gs_load(void) {
    /* 默认值 (用户要求): 状态栏设置=显示, 显示模式=全屏, 虚拟按键=自动, 抗锯齿=关,
     * 触摸震动=开, 按键声音=**关** (2026-11-23 linit「所有按键声音默认全部关闭」;
     * BBK 用独立 NVS 键 bks, 不与通用引擎的 esd 共用, 见下) */
    s_gs.display_mode = 1; s_gs.pic_opt = 0; s_gs.vkey = 2; s_gs.statusbar = 1;
    s_gs.key_sound = 0; s_gs.key_vib = 1;
    nvs_handle_t h;
    if (nv_open(GSET_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        if (nv_get_u8(h, "dm", &v) == ESP_OK && v <= 2) s_gs.display_mode = v;
        if (nv_get_u8(h, "aa", &v) == ESP_OK && v <= 1) s_gs.pic_opt = v;
        if (nv_get_u8(h, "vk", &v) == ESP_OK && v <= 2) s_gs.vkey = v;
        if (nv_get_u8(h, "sb", &v) == ESP_OK && v <= 1) s_gs.statusbar = v;
        /* ⚠ 2026-09-29: BBK 用**独立的 NVS 键** (bks/bkv), 不与通用引擎 (esd/evb) 共用 ——
         * 共用会导致"在别的引擎里关一次触摸震动, BBK 也跟着永久关掉"(用户实测踩到). */
        if (nv_get_u8(h, "bks", &v) == ESP_OK && v <= 1) s_gs.key_sound = v;
        if (nv_get_u8(h, "bkv", &v) == ESP_OK && v <= 1) s_gs.key_vib = v;
        nv_close(h);
    }
    /* ★ 2026-11-23 linit「所有按键声音默认全部关闭」: 一次性迁移。
     *   老固件的默认值是"开", 存量 NVS 里已写死 bks=1 —— 只改编译期初值无效。
     *   标记键 bks0 不存在 ⇒ 强制关并置标记; 已存在 ⇒ 尊重用户在设置里的选择。 */
    if (svc_cfg_get_u8(GSET_NS, "bks0", 0) != 1) {
        s_gs.key_sound = 0;
        svc_cfg_set_u8(GSET_NS, "bks", 0);
        svc_cfg_set_u8(GSET_NS, "bks0", 1);
    }
    /* 只应用到 BBK 引擎自身 —— **不动** input 层的全局开关 (那是通用引擎的, 各引擎独立) */
    gam4980_set_key_sound(s_gs.key_sound != 0);
    gam4980_set_key_vib(s_gs.key_vib != 0);
}
static void gs_save(void) {
    /* ★ 2026-11-29 NVS 规范化: 6 个键一次批量事务（原来 6 次 open+commit+close）。 */
    svc_cfg_txn_t t;
    if (svc_cfg_begin(&t, GSET_NS) != ESP_OK) return;
    svc_cfg_put_u8(&t, "dm", s_gs.display_mode);
    svc_cfg_put_u8(&t, "aa", s_gs.pic_opt);
    svc_cfg_put_u8(&t, "vk", s_gs.vkey);
    svc_cfg_put_u8(&t, "sb", s_gs.statusbar);
    svc_cfg_put_u8(&t, "bks", s_gs.key_sound);   /* BBK 专属键 (不与通用引擎共用) */
    svc_cfg_put_u8(&t, "bkv", s_gs.key_vib);
    svc_cfg_commit(&t);
}

/* 3.3: 全角空格补齐到 5 字宽, 使所有冒号竖直对齐 */
#define GS_FULL_SPACE "\xe3\x80\x80"
static void gs_pad_label(char *buf, size_t len, int target, const char *name, const char *val) {
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if ((*p & 0xC0) != 0x80) n++;
    int pad = (n < target) ? target - n : 0;
    int pos = 0;
    for (int i = 0; i < pad && pos < (int)len; i++)
        pos += snprintf(buf + pos, len - (size_t)pos, "%s", GS_FULL_SPACE);
    snprintf(buf + pos, len - (size_t)pos, "%s: %s", name, val);
}

static const char *gs_sb_name(void) { return s_gs.statusbar ? "\xe6\x98\xbe\xe7\xa4\xba" : "\xe9\x9a\x90\xe8\x97\x8f"; } /* 显示/隐藏 */
static const char *gs_dm_name(void) {
    switch (s_gs.display_mode) { case 0: return "\xe7\x82\xb9\xe5\xaf\xb9\xe7\x82\xb9"; /*点对点*/
        case 2: return "\xe6\x8b\x89\xe4\xbc\xb8"; /*拉伸*/ default: return "\xe5\x85\xa8\xe5\xb1\x8f"; /*全屏*/ }
}
static const char *gs_vk_name(void) {
    switch (s_gs.vkey) { case 1: return "\xe5\xbc\x80"; /*开*/ case 2: return "\xe8\x87\xaa\xe5\x8a\xa8"; /*自动*/
        default: return "\xe5\x85\xb3"; /*关*/ }
}
static const char *gs_aa_name(void) { return s_gs.pic_opt ? "EPX" : "\xe5\x85\xb3"; } /*关*/
static const char *gs_ks_name(void) { return s_gs.key_sound ? "\xe5\xbc\x80" : "\xe5\x85\xb3"; } /* 按键声音 开/关 */
static const char *gs_kv_name(void) { return s_gs.key_vib   ? "\xe5\xbc\x80" : "\xe5\x85\xb3"; } /* 触摸震动 开/关 */

/* ==== 「进入模拟界面」= 底部居中药丸按钮 (2026-11-29 linit: 居中 + 靠下 + 加药丸框) ====
 * 它是动作项, 不是开关: 混在设置行里当第 7 行既不像按钮、也不好按 —— 单独画成
 * 右栏底部居中的药丸框。渲染时把矩形记下来, 触摸命中复用同一份几何,
 * 不在这里和触摸处理各算一遍(两处各算必然对不上)。 */
#define BBK_ITEM_ENTER   6
#define BBK_PILL_PAD_X   56     /* 文字两侧留白 (总宽 = 文字宽 + 此值) */
#define BBK_PILL_H       30
#define BBK_PILL_BOT     8      /* 距右栏底缘 */
#define BBK_ENTER_LABEL  "\xe8\xbf\x9b\xe5\x85\xa5\xe6\xa8\xa1\xe6\x8b\x9f\xe7\x95\x8c\xe9\x9d\xa2" /* 进入模拟界面 */

static int  s_pill_x0, s_pill_y0, s_pill_x1, s_pill_y1;
static bool s_pill_valid = false;

/* 横向药丸填充 (两端半圆): 中间矩形 + 左右两个整圆 —— 与 MP3 进度条同一种画法 */
static void bbk_pill_fill(st7305_handle_t *lcd, int x0, int x1, int y0, int y1,
                          st7305_color_t c)
{
    int r = (y1 - y0 + 1) / 2;
    int cy = (y0 + y1) / 2;
    if (r <= 0 || x1 - x0 < 2 * r) { fill_rect(lcd, x0, y0, x1, y1, c); return; }
    fill_rect(lcd, x0 + r, y0, x1 - r, y1, c);
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++)
            if (dx * dx + dy * dy <= r * r) {
                st7305_draw_pixel(lcd, x0 + r + dx, cy + dy, c);
                st7305_draw_pixel(lcd, x1 - r + dx, cy + dy, c);
            }
}

/* 药丸几何: 右栏内水平居中, 贴右栏底缘 */
static void bbk_pill_rect(int rx0, int rx1, int list_bottom,
                          int *x0, int *y0, int *x1, int *y1)
{
    int tw = text_width(BBK_ENTER_LABEL) * ui_menu_font_size() / 24;
    int w  = tw + BBK_PILL_PAD_X;
    int cx = (rx0 + rx1) / 2;
    *x0 = cx - w / 2;
    *x1 = *x0 + w;
    *y1 = list_bottom - BBK_PILL_BOT;
    *y0 = *y1 - BBK_PILL_H + 1;
}

/* 引擎优化右栏渲染 (3.3: 左对齐, 全角空格对齐冒号, 选中行反色) */
static void p_game_settings_render(ui_ctx_t *ctx, os_pane_t *p,
                                   int rx0, int rx1,
                                   int list_y, int list_bottom, int top_row, int off_mod) {
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return;
    char buf[64];
    for (int i = 0; i < p->settings_count; i++) {
        int idx = top_row + i;
        if (idx >= p->settings_count) break;
        if (idx == BBK_ITEM_ENTER) continue;   /* 动作项: 画成底部药丸, 不占设置行 */
        switch (idx) {
        case 0: gs_pad_label(buf, sizeof(buf), 5, "\xe7\x8a\xb6\xe6\x80\x81\xe6\xa0\x8f\xe8\xae\xbe\xe7\xbd\xae", gs_sb_name()); break; /*状态栏设置*/
        case 1: gs_pad_label(buf, sizeof(buf), 5, "\xe6\x98\xbe\xe7\xa4\xba\xe6\xa8\xa1\xe5\xbc\x8f", gs_dm_name()); break; /*显示模式*/
        case 2: gs_pad_label(buf, sizeof(buf), 5, "\xe8\x99\x9a\xe6\x8b\x9f\xe6\x8c\x89\xe9\x94\xae", gs_vk_name()); break; /*虚拟按键*/
        case 3: gs_pad_label(buf, sizeof(buf), 5, "\xe6\x8a\x97\xe9\x94\xaf\xe9\xbd\xbf", gs_aa_name()); break; /*抗锯齿*/
        case 4: gs_pad_label(buf, sizeof(buf), 5, "\xe6\x8c\x89\xe9\x94\xae\xe5\xa3\xb0\xe9\x9f\xb3", gs_ks_name()); break; /*按键声音*/
        case 5: gs_pad_label(buf, sizeof(buf), 5, "\xe8\xa7\xa6\xe6\x91\xb8\xe9\x9c\x87\xe5\x8a\xa8", gs_kv_name()); break; /*触摸震动*/
        default: buf[0] = 0; break;
        }
        int row_y = list_y + i * 32 - off_mod;
        bool sel = (p->focus == 1 && idx == p->sel_item);
        if (sel) fill_rect(lcd, rx0, row_y, rx1, row_y + 30, ST7305_COLOR_BLACK);
        draw_text(lcd, rx0 + 8, row_y + 4, buf, sel);   /* 文字垂直居中 */
    }

    /* 「进入模拟界面」: 右栏底部居中药丸 (选中时整颗反色 = 黑底白字) */
    int px0, py0, px1, py1;
    bbk_pill_rect(rx0, rx1, list_bottom, &px0, &py0, &px1, &py1);
    bool psel = (p->focus == 1 && p->sel_item == BBK_ITEM_ENTER);
    bbk_pill_fill(lcd, px0, py0, px1, py1, ST7305_COLOR_BLACK);          /* 药丸外框 */
    if (!psel)
        bbk_pill_fill(lcd, px0 + 2, py0 + 2, px1 - 2, py1 - 2, ST7305_COLOR_WHITE); /* 内芯 */
    int sz = ui_menu_font_size();
    draw_text_centered_in(lcd, px0, px1, py0 + (BBK_PILL_H - sz) / 2,
                          BBK_ENTER_LABEL, psel);
    s_pill_x0 = px0; s_pill_y0 = py0; s_pill_x1 = px1; s_pill_y1 = py1;
    s_pill_valid = true;
}

/* 引擎优化右栏选中: 直接切换该设置 (连 API), 不弹窗 */
static void p_game_settings_select(ui_ctx_t *ctx, os_pane_t *p, int item) {
    (void)p;
    switch (item) {
    case 0: s_gs.statusbar ^= 1; break;                       /* 状态栏设置 显示/隐藏 */
    case 1: s_gs.display_mode = (uint8_t)((s_gs.display_mode + 1) % 3); break;  /* 显示模式 循环 */
    case 2: s_gs.vkey = (uint8_t)((s_gs.vkey + 1) % 3); break;                  /* 虚拟按键 循环 */
    case 3: s_gs.pic_opt ^= 1; break;                          /* 抗锯齿 关/EPX */
    case 4:                                                    /* 按键声音 开/关 (BBK 专属) */
        s_gs.key_sound ^= 1;
        gam4980_set_key_sound(s_gs.key_sound != 0);
        break;
    case 5:                                                    /* 触摸震动 开/关 (BBK 专属) */
        s_gs.key_vib ^= 1;
        gam4980_set_key_vib(s_gs.key_vib != 0);
        break;
    case 6:                                                    /* 进入模拟界面: 不装游戏, 冷启动系统 */
        ESP_LOGI(TAG, "引擎优化 → 进入模拟界面");
        bbk_run(ctx, NULL);          /* 阻塞运行, 退出后自行置 needs_redraw */
        return;                      /* 动作项不落盘、不写日志, 直接返回 */
    default:
        break;
    }
    gs_save();
    ctx->needs_redraw = true;
    ESP_LOGI(TAG, "引擎优化: item=%d dm=%d aa=%d vk=%d sb=%d ks=%d kv=%d",
             item, s_gs.display_mode, s_gs.pic_opt, s_gs.vkey, s_gs.statusbar,
             s_gs.key_sound, s_gs.key_vib);
}

/* ★ LINTOS 2026-10-25: 列表 pane(约 59KB) 原来静态常驻 PSRAM, 改为进页面才分配/退出即还 */
static os_pane_t *s_gp__p;
static os_pane_t *s_gp__get(void) {
    if (!s_gp__p) {
        s_gp__p = heap_caps_calloc(1, sizeof(os_pane_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_gp__p) ESP_LOGW("PANE", "列表 pane 分配失败 (%u B)", (unsigned)sizeof(os_pane_t));
    }
    if (!s_gp__p) s_gp__p = heap_caps_calloc(1, sizeof(os_pane_t), MALLOC_CAP_8BIT);   /* 兜底: 内部 RAM */
    return s_gp__p;
}
static inline void s_gp__free(void) { if (s_gp__p) { heap_caps_free(s_gp__p); s_gp__p = NULL; } }
#define s_gp (*s_gp__get())
/* 退出本页: 释放列表 pane + 卸载本页引擎 (2026-11-21 linit: 退出即还内存) */
static void sg_exit(ui_ctx_t *ctx) {
    (void)ctx;
    s_pill_valid = false;   /* 退出本页: 药丸矩形作废, 下次渲染重新记 */
    engine_manager_unload(ENGINE_GAM4980);
    s_gp__free();
}

static void p_select_game_enter(ui_ctx_t *ctx) {
    gs_load();   /* 读取引擎优化设置 */
    /* ★ 2026-10-24: 先等 TF 卡就绪再列游戏 —— 挂载是后台任务, 早一步扫就是空列表
     *   (linit: "换了张卡引擎里一个游戏都没有")。已挂载时立即返回。
     * ★ 2026-11-21: 无卡时 sd_wait_ready 内部已有"已确认无卡"门闸 ⇒ 立即返回, 不再反复探测。 */
    bool sd_ok = sd_wait_ready(600, true);
    if (!s_gp.loaded) {
        s_gp.root = GAM_ROOT;
        s_gp.is_item = is_gam;
        s_gp.on_select = on_game_select;
        s_gp.all_label = NULL;
        /* 步步高收藏栏 (与其它引擎一致: 长按收藏/取消收藏) */
        s_gp.fav_enabled = true;
        s_gp.fav_engine = FAV_ENGINE_BBK;
        /* 引擎优化合并进左栏最上方 (3.3: 选中后右栏内联设置项, 不弹窗) */
        s_gp.settings_label = "\xe5\xbc\x95\xe6\x93\x8e\xe4\xbc\x98\xe5\x8c\x96"; /* 引擎优化 */
        s_gp.settings_count = 7;   /* 状态栏设置/显示模式/虚拟按键/抗锯齿/按键声音/触摸震动/进入模拟界面 */
        s_gp.settings_render = p_game_settings_render;
        s_gp.on_settings_select = p_game_settings_select;
        s_gp.list_y = 30;   /* 3.3: 状态栏(24)下方 */
        os_pane_reset(&s_gp);
    }
    s_gp.is_item_d = gam_is_game_dir;   /* 把含 .gam 的子文件夹也当右栏一项 (益智休闲等) */
    os_pane_build_right(&s_gp);

    /* ★ 2026-11-21 linit「取消预加载, 开二级菜单才后台加载, 退出就卸掉」:
     *   只有"有 TF 卡 + 目录里确实有游戏"才后台加载 gam4980 (6.28MB + 约 250ms)。
     *   无卡 / 空目录 ⇒ 跳过, 列表照常打开 (加载由启动游戏时的 gam4980_emu_init 兜底)。
     *   hide_all=false ⇒ 根目录有 .gam; folder_count>0 ⇒ 有子文件夹分类 */
    if (sd_ok && (s_gp.folder_count > 0 || !s_gp.hide_all)) {
        /* ★ 2026-11-22 (第4回合): 第1回合把 engine_manager_load 改成返回 esp_err_t,
         *   这里漏检了。预加载失败**不该打扰用户**(列表要能正常打开, 启动游戏时
         *   gam4980_emu_init 还会再试一次), 但必须留一条 W 日志 ——
         *   否则"进二级菜单后一点游戏就失败"在现场无从定位。 */
        esp_err_t e = engine_manager_load(ENGINE_GAM4980, ctx->lcd);
        if (e != ESP_OK)
            ESP_LOGW(TAG, "gam4980 预加载失败: %s (启动游戏时会重试)", esp_err_to_name(e));
    } else
        ESP_LOGI(TAG, "跳过引擎加载: sd=%d folders=%d hide_all=%d",
                 (int)sd_ok, s_gp.folder_count, (int)s_gp.hide_all);
}

static void p_select_game_render(ui_ctx_t *ctx) {
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return;
    st7305_clear(lcd, ST7305_COLOR_WHITE);
    os_pane_render(ctx, &s_gp);
}

static void p_select_game_action(ui_ctx_t *ctx, os_action_t a) {
    if (os_pane_action(ctx, &s_gp, a)) return;
    if (a == OS_ACTION_BACK) os_pop(ctx);
}

static bool p_select_game_touch(ui_ctx_t *ctx, int x, int y) {
    /* 「进入模拟界面」药丸贴在设置行下方 (y 已越过列表末行), os_pane 的
     * (y-list_y)/行高 行号映射命中不到它 —— 先按渲染时记下的矩形判定一次。
     * ⚠ 必须带 settings_mode: 切到游戏/收藏栏后同一坐标是列表区,
     *   不加这个判断会在那个位置点一下就莫名进模拟界面。 */
    if (s_gp.settings_mode && s_pill_valid &&
        x >= s_pill_x0 && x <= s_pill_x1 && y >= s_pill_y0 && y <= s_pill_y1) {
        s_gp.sel_item = BBK_ITEM_ENTER;
        s_gp.focus = 1;
        ctx->needs_redraw = true;
        if (s_gp.on_settings_select)
            s_gp.on_settings_select(ctx, &s_gp, BBK_ITEM_ENTER);
        return true;
    }
    return os_pane_touch(ctx, &s_gp, x, y);
}

static void p_select_game_poll(ui_ctx_t *ctx) {
    os_pane_poll(ctx, &s_gp);   /* 右栏触摸拖动滚动 */
}

static const os_module_t s_mod_select_game = {
    .on_exit   = sg_exit,
    .name       = "select_game",
    .page_id    = OS_PAGE_SELECT_GAME,
    .on_enter   = p_select_game_enter,
    .render     = p_select_game_render,
    .action     = p_select_game_action,
    .touch      = p_select_game_touch,
    .poll       = p_select_game_poll,
    .fullscreen = false,   /* 3.3: 游戏菜单显示状态栏 */
    /* 实测退出 100ms (卸载 gam4980 6MB PSRAM 42ms + s_gp__free 58ms) ⇒ 先刷屏再清理 */
    .defer_exit = true,
};

void os_page_select_game_register(void) { os_register(&s_mod_select_game); }
