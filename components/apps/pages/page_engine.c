/**
 * page_engine.c — 五个模拟器引擎各自的"游戏选择菜单页"整合.
 *
 * GB / GBC / NES / 文曲星 复用双栏模板 os_pane (同 page_select_game):
 *   左栏: 子文件夹 (分类), 右栏: 该目录下的游戏文件列表, 选中确认后运行 (阻塞).
 * ArduBoy: 内置游戏列表 (不扫文件), 简单全屏列表页.
 *
 * 统一生命周期 (2026-11-21 linit 定):
 *   · 进入本页 (二级菜单) 且**有 TF 卡**时, 才后台加载本页引擎 (无卡不加载);
 *   · 退出本页 on_exit 立刻卸载**这一个**引擎 (engine_manager_unload);
 *   · 回主菜单/低内存时 os_mgr 的 unload_all 仍作兜底.
 * fullscreen=false 显示状态栏.
 * 私有 state 一律 static 留本文件.
 */
#include "os.h"
#include "os_pane.h"
#include "engine_ui.h"     /* ★ 2026-11-30: 「引擎优化」设置块 + 双栏骨架 (与 J2ME 页共用同一份实现) */
#include "sd_scan.h"
#include "ui_common.h"
#include "engine_manager.h"
#include "input.h"
#include "esp_timer.h"
#include "wallpapers.h"   /* 屏保状态 + wp_program_render(星空): 游戏内锁屏暂停 */
#include "gb_emu.h"
#include "gbc_emu.h"
#include "nes_emu.h"
#if LINTOS_ENABLE_MD   /* ★ 2026-07-13: MD 默认停用(省 715KB), 见 os.h */
#include "md_emu.h"
#endif
#include "sms_emu.h"
#include "lavax_emu.h"
#include "vpet_emu.h"
#include "arduboy_avr.h"
#include "favorites.h"
#include "virtual_keys.h"
#include "board_rlcd.h"
#include "vid_tune.h"   /* 画面优化器 */          /* board_shim_set_gb_gray 抗锯齿 */
#include "audio_player.h"        /* 统一音量档位与 volume 接口 */
#include "nv.h"
#include "svc_cfg.h"
#include "os_hw.h"        /* ★ 2026-10-30 按需蓝牙: os_hw_lease_acquire/release */
#include "bt_manager.h"   /* bt_manager_has_saved_pad (只读 NVS, 不初始化蓝牙) */
#include "esp_log.h"
#include "esp_attr.h"
#include <dirent.h>
#include <string.h>
#include <stdio.h>

#define TAG "PHENG"

/* ==== 启动游戏 0-100 进度条 (参考 3.3 loading_screen) ==== */
/* GB/GBC/NES 引擎启动时经 set_progress_cb 回调, 全屏绘制加载画面:
 * 文件名 y=105 居中 / 进度条 300x16 @(50,140) / 百分比 y=165 居中. */
static int             s_load_pct = -1;
static char            s_load_text[64];
static st7305_handle_t *s_load_lcd = NULL;

static void eng_loading_draw(int percent, const char *text) {
    st7305_handle_t *lcd = s_load_lcd;
    if (!lcd) return;
    const int bar_x = 50, bar_y = 140, bar_w = 300, bar_h = 16;
    if (s_load_pct < 0) {
        st7305_clear(lcd, ST7305_COLOR_WHITE);
        for (int y = 0; y < bar_h; y++) {
            st7305_draw_pixel(lcd, bar_x, bar_y + y, ST7305_COLOR_BLACK);
            st7305_draw_pixel(lcd, bar_x + bar_w - 1, bar_y + y, ST7305_COLOR_BLACK);
        }
        for (int x = 0; x < bar_w; x++) {
            st7305_draw_pixel(lcd, bar_x + x, bar_y, ST7305_COLOR_BLACK);
            st7305_draw_pixel(lcd, bar_x + x, bar_y + bar_h - 1, ST7305_COLOR_BLACK);
        }
        if (text && text[0]) draw_text_centered(lcd, 105, text, false);
        s_load_pct = 0;
    }
    /* 以 percent 为目标, 逐分平滑渐进到目标值 (引擎加载瞬时完成会直接给 100,
     * 平滑爬升让进度条更像真实加载, 全程约 0.5s, 不影响秒开). */
    while (s_load_pct < percent) {
        int step = (s_load_pct >= 85) ? 1 : (s_load_pct >= 60 ? 2 : 3);
        int target = s_load_pct + step;
        if (target > percent) target = percent;
        int old_fill = (bar_w - 4) * s_load_pct / 100;
        int new_fill = (bar_w - 4) * target / 100;
        for (int y = 2; y < bar_h - 2; y++)
            for (int x = old_fill; x < new_fill; x++)
                st7305_draw_pixel(lcd, bar_x + 2 + x, bar_y + y, ST7305_COLOR_BLACK);
        s_load_pct = target;
        for (int dy = 0; dy < 14; dy++)
            for (int dx = 0; dx < 40; dx++)
                st7305_draw_pixel(lcd, 180 + dx, 165 + dy, ST7305_COLOR_WHITE);
        char pct[16];
        snprintf(pct, sizeof(pct), "%d%%", target);
        draw_text_centered(lcd, 165, pct, false);
        st7305_flush(lcd);
        vTaskDelay(pdMS_TO_TICKS(12));
    }
}
static void eng_load_progress_cb(int percent) { eng_loading_draw(percent, s_load_text); }
/* 从完整路径提取文件名 (不含目录), 用于加载画面显示 */
static void eng_load_basename(const char *path) {
    const char *base = strrchr(path, '/');
    snprintf(s_load_text, sizeof(s_load_text), "%s", base ? base + 1 : path);
}
/* 准备加载画面: 保存屏句柄 + 待显示文件名; 返回后可挂 set_progress_cb */
static void eng_loading_start(ui_ctx_t *ctx, const char *path) {
    s_load_lcd = ctx->lcd;
    s_load_pct = -1;
    eng_load_basename(path);
}

/* ==== 各引擎文件过滤 / 根目录 ==== */
#define GB_ROOT    "/sdcard/roms/gb"
#define GBC_ROOT   "/sdcard/roms/gbc"
#define NES_ROOT   "/sdcard/roms/nes"
#define MD_ROOT    "/sdcard/roms/md"
#define SMS_ROOT   "/sdcard/roms/sms"
#define LAVAX_ROOT "/sdcard/roms/lava"
#define VPET_ROOT  "/sdcard/roms/vpet"
#define AB_ROOT    "/sdcard/roms/ab"

static bool is_ab(const char *name) {
    size_t len = strlen(name);
    return (len > 4) && (strcasecmp(name + len - 4, ".hex") == 0);
}

static bool is_gb(const char *name) {
    size_t len = strlen(name);
    return (len > 3) && (strcasecmp(name + len - 3, ".gb") == 0);
}
static bool is_gbc(const char *name) {
    size_t len = strlen(name);
    return (len > 4) && (strcasecmp(name + len - 4, ".gbc") == 0);
}
static bool is_nes(const char *name) {
    size_t len = strlen(name);
    return (len > 4) && (strcasecmp(name + len - 4, ".nes") == 0);
}
__attribute__((unused)) static bool is_md(const char *name) {
    size_t len = strlen(name);
    return (len > 3 && strcasecmp(name + len - 3, ".md") == 0) ||
           (len > 4 && strcasecmp(name + len - 4, ".gen") == 0) ||
           (len > 4 && strcasecmp(name + len - 4, ".bin") == 0);
}
static bool is_sms(const char *name) {
    size_t len = strlen(name);
    return (len > 4 && strcasecmp(name + len - 4, ".sms") == 0) ||
           (len > 3 && strcasecmp(name + len - 3, ".gg") == 0);
}
static bool is_lav(const char *name) {
    size_t len = strlen(name);
    return (len > 4) && (strcasecmp(name + len - 4, ".lav") == 0);
}
static bool is_bin(const char *name) {
    size_t len = strlen(name);
    return (len > 4) && (strcasecmp(name + len - 4, ".bin") == 0);
}

/* ==== 文曲星文件夹优化: 游戏是目录 (内含 Lava 子目录与 LavaData 数据), 非单文件 ==== */
static bool wqx_ends_lav(const char *s) {
    size_t len = strlen(s);
    return (len > 4) && (strcasecmp(s + len - 4, ".lav") == 0);
}
/* 把 "dir/name" 安全拼接到 out (避免 -Wformat-truncation 把警告当错误) */
static void wqx_join(char *out, size_t out_size, const char *dir, const char *name) {
    snprintf(out, out_size, "%s", dir);
    size_t l = strlen(out);
    size_t avail = out_size - l - 1;
    if (avail == 0) return;
    size_t nlen = strlen(name);
    if (nlen > avail) nlen = avail;
    out[l] = '/';
    memcpy(out + l + 1, name, nlen);
    out[l + 1 + nlen] = '\0';
}
/* 在游戏目录内解析第一个 .lav 文件: 优先 gdir/Lava 子目录, 其次 gdir 根.
 * 返回 0=成功并写入 out, 负值=未找到. */
static int wqx_resolve_lav(const char *gdir, char *out, size_t out_size) {
    if (!gdir || !out || out_size < 160) return -1;
    char sub[160];
    snprintf(sub, sizeof(sub), "%s/Lava", gdir);
    DIR *d = opendir(sub);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            if (wqx_ends_lav(e->d_name)) {
                wqx_join(out, out_size, sub, e->d_name);
                closedir(d);
                return 0;
            }
        }
        closedir(d);
    }
    d = opendir(gdir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            if (wqx_ends_lav(e->d_name)) {
                wqx_join(out, out_size, gdir, e->d_name);
                closedir(d);
                return 0;
            }
        }
        closedir(d);
    }
    return -1;
}
/* 带路径过滤: 文曲星右栏把"含 .lav 的游戏文件夹"当作一项 (也接受直接 .lav 文件) */
static bool wqx_is_res_dir(const char *name);   /* 定义在后: 引擎资源目录判定 */
static bool wqx_is_game_dir(const char *path, const char *name) {
    if (wqx_ends_lav(name)) return true;   /* 直接 .lav 文件 */
    if (name[0] == '.') return false;
    /* 引擎资源目录 (Lava / LavaData): 不是游戏, 右栏也不显示 */
    if (wqx_is_res_dir(name)) return false;
    char full[160];
    snprintf(full, sizeof(full), "%s/%.63s", path, name);
    char lav[160];
    return (wqx_resolve_lav(full, lav, sizeof(lav)) == 0);
}

/* ==== 引擎优化 (通用设置块) 已抽到 engine_ui.c ====
 * 2026-11-30 linit: 「显示模式/虚拟按键/抗锯齿/灰度/按键声音/触摸震动/画面优化器」
 * 与本页双栏骨架现在只有 engine_ui.c 一份实现, J2ME 页也直接调它 —— 原来本文件
 * 这套 static (egs_load / egs_save / eng_settings_render / eng_settings_select /
 * evk_auto_follow) 已删除.
 * 取值改用 eng_ui_edm/eng_ui_evk/eng_ui_aa/eng_ui_gray, 每帧跟随用 eng_ui_auto_follow(). */

/* 文曲星引擎资源目录: 精确名单, **不做 contains 匹配** ——
 * 避免把名字里恰好含 "lava" 的合法游戏 (如 "LavaBattle") 一起屏蔽掉。
 *   Lava     : 游戏内/根目录的 .lav 程序目录 (wqx_resolve_lav 会进去找)
 *   LavaData : 游戏存档/资源目录
 * 大小写不敏感 (strcasecmp): 实机上出现过 lava/Lava 混用。 */
static bool wqx_is_res_dir(const char *name) {
    if (!name) return false;
    return (strcasecmp(name, "Lava") == 0) ||
           (strcasecmp(name, "LavaData") == 0);
}

/* 文曲星: 根目录下的 "Lava" 是数据存放目录 (不是游戏分类), 左栏不显示为类别.
 * (注意: 游戏目录/自身内部也有 Lava 子目录, 由 wqx_resolve_lav 处理, 与这里无关.) */
static bool wqx_exclude_lava(const char *name) {
    return wqx_is_res_dir(name);
}

/* ==== 双栏页面通用辅助 (薄封装: 实现在 engine_ui.c, 与 J2ME 页同一份) ==== */
static void pane_setup(os_pane_t *p, ui_ctx_t *ctx, const char *root,
                       bool (*is_item)(const char *),
                       os_pane_select_cb on_select) {
    (void)ctx;
    /* eng_pane_setup 内部每次都会 eng_ui_load() 重读 NVS —— 理由见其实现注释:
     * "引擎优化"的 NVS 键(dm/vk/aa...)与 BBK 列表页共用, 只在首次进入时读会导致
     * 别的页面改了这里不跟。 */
    eng_pane_setup(p, root, is_item, on_select,
                   "\xe5\xbc\x95\xe6\x93\x8e\xe4\xbc\x98\xe5\x8c\x96",   /* 引擎优化 */
                   ENG_SET_COUNT,
                   eng_ui_settings_render, eng_ui_settings_select);
}

static void pane_render(ui_ctx_t *ctx, os_pane_t *p) {
    eng_pane_render(ctx, p);
}

static void pane_action(ui_ctx_t *ctx, os_pane_t *p, os_action_t a) {
    eng_pane_action(ctx, p, a);
}

static bool pane_touch(ui_ctx_t *ctx, os_pane_t *p, int x, int y) {
    return eng_pane_touch(ctx, p, x, y);
}

static void pane_poll(ui_ctx_t *ctx, os_pane_t *p) {
    os_pane_poll(ctx, p);
}

/* ==== 引擎运行循环 (task 型引擎 GB/GBC/NES): 每帧喂 joypad + 检测返回 → 确认退出 ==== */
typedef struct {
    void (*set_joypad)(uint8_t);
    void (*pause)(void);
    void (*resume)(void);
} eng_loop_ops_t;
extern uint8_t input_get_held_gb_joypad(void);

static bool eng_exit_confirm(ui_ctx_t *ctx, eng_loop_ops_t *ops) {
    if (ops->pause) ops->pause();
    /* 丢弃触发退出的那一次残留触摸 tap, 防止弹窗一弹出就被当作"确定"自动退出.
     * 统一确认框 (os_confirm_exit_blocking) 直绘在冻结的游戏帧上, 手柄/物理/触摸
     * 交互内置, 与步步高/文曲星完全一致; 确认=true 才强行退出, 取消则恢复游戏. */
    input_consume_tap(NULL, NULL);
    bool confirm = os_confirm_exit_blocking(ctx->lcd);
    if (ops->resume) ops->resume();
    return confirm;
}
/* 引擎前台运行: 阻塞循环喂 joypad, BACK/退出键 → 确认退出; 返回后需 stop().
 * 游戏运行阻塞主循环, 但"进入屏保/渲染/软关机"统一由独立监视任务
 * (wp_screensaver_supervisor_start) 负责, 不受本阻塞循环影响: 空闲超时
 * 监视任务强制进入壁纸并冻结画面(board_rlcd 独占), 壁纸恒在最上层. */
/* ★ 2026-10-30 按需蓝牙的租约 (位图, 幂等):
 *   只在游戏运行期持有; 没配对过手柄时永远为空 → 不占任何内存。 */
static os_hw_lease_t s_bt_lease;

static void eng_task_run_loop(ui_ctx_t *ctx, eng_loop_ops_t *ops) {
    input_mark_activity();   /* V1.5.x: 进入游戏即刷新主循环输入时钟 → 任何操作重置壁纸计时 */
    /* ★★★ 2026-10-30 linit「蓝牙没启用就不要占内存」—— 游戏运行期才占用蓝牙 ★★★
     *   这里就是"真正在玩游戏"的唯一入口 (GB/GBC/NES/MD/SMS/暴龙机/ArduBoy 全走本函数)。
     *   · 只读 NVS 预检是否配对过手柄; 从没配对过 → 根本不申请, 开机/游戏全程 0 占用;
     *   · 配对过 → os_hw_lease_acquire 走引用计数拉起 (约 1~2s, 此时加载屏还在);
     *   · 原本就已开 (用户在手柄页开着) → lease 不重复计数, 退出也不误关;
     *   · 退出游戏 → release, 引用计数归零由 os_hw 调 bt_manager_disable_release() 真拆栈,
     *     把 controller/Bluedroid/esp_hidh 的约 71KB 内部 RAM 还回来
     *     (旧实现只关射频, 内存永不回收, 这就是"内存不足"的主因之一)。
     *   ⛔ 不要改成无条件 os_hw_request: 没配对过的手柄用户会白付 71KB。 */
    if (bt_manager_has_saved_pad()) os_hw_lease_acquire(&s_bt_lease, OS_HW_BT);
    input_set_gamepad_nav_enabled(false);
    input_set_gamepad_gamemode(true);   /* V1.2.x: 标记真正进入游戏, 允许手柄返回/退出键退出 */
    /* 屏幕虚拟按键: 引擎优化"虚拟按键"设置 0=关 1=开 2=自动。
     * ★ 2026-11-24 linit「开了自动隐藏, 用手柄时虚拟手柄还显示」: 原来这里只判
     *   `s_evk != 0`, **自动档等于永远显示**(根本没看手柄) —— 自动形同虚设。
     *   自动 = 没有实体手柄连接时才显示; 手柄连/断由下面循环里每帧跟随。 */
    virtual_keys_set_enabled(eng_ui_evk() == 1 || (eng_ui_evk() == 2 && !bt_manager_any_connected()));
    /* 应用引擎优化: 灰度总开关 + 抗锯齿档位.
     * 灰度开 → 按抗锯齿选 4档(aa=0)/5档(aa=1)点聚灰度; 灰度关 → 纯黑白.
     * GB/GBC/NES 共用 board_shim 灰度. */
    board_shim_set_gb_gray(eng_ui_gray() ? (eng_ui_aa() ? 2 : 1) : 0);
    /* GB/GBC/NES/VPET 必须显示底部的 SEL/STA 两键 (步步高也显示, 但改叫上翻/下翻).
     * 这里显式复位隐藏标志, 防止别的引擎上次运行遗留的 true 影响本引擎. */
    virtual_keys_set_hide_selsta(false);
    bool exit_req = false;
    bool home_hard = false;      /* HOME(长按返回3s): 不弹确认, 退出后回桌面 */
    bool paused_for_ss = false;   /* 屏保激活时暂停引擎, 消除与壁纸双写闪烁 */
    while (1) {
        /* 输入采样即刷新输入层统一时钟(input_last_any_ms):
         *   - joypad: input_get_held_gb_joypad 内部 j!=FF → input_mark_activity
         *   - 物理键/手柄动作: input_get_action 有动作 → 刷新
         *   - 触摸: input_get_touch_pos 有按下 → 刷新
         * 故"正在操作"会自动把时钟拉到 now, 空闲(无输入)时时钟停摆 →
         * 独立监视任务据此强制进壁纸. 本循环不再自己判定空闲, 也不渲染屏保. */
        uint8_t j = input_get_held_gb_joypad();
        ops->set_joypad(j);
        eng_ui_auto_follow();   /* 自动档: 手柄连上即收起虚拟按键, 断开即恢复 */
        os_action_t a = (os_action_t)input_get_action();
        { int tx, ty; if (input_get_touch_pos(&tx, &ty)) {} }

        /* 屏保被独立监视任务激活 → 暂停引擎(彻底停止往屏画帧), 消除与壁纸互闪;
         * 唤醒后恢复引擎继续运行. */
        bool ss = os_screensaver_active();
        if (ss && !paused_for_ss) { if (ops->pause) ops->pause(); paused_for_ss = true; }
        else if (!ss && paused_for_ss) { if (ops->resume) ops->resume(); paused_for_ss = false; }

        /* 屏保接管期间不响应退出/操作, 唤醒由监视任务负责 */
        if (ss) {
            a = OS_ACTION_NONE;
        } else if (a == OS_ACTION_POWER_LOCK) {
            /* 锁屏键点按 → 交给独立监视任务渲染, 本循环不自己画壁纸 */
            os_screensaver_force_enter();
            a = OS_ACTION_NONE;
        } else if (a == OS_ACTION_POWER_SHUTDOWN) {
            /* ★ 2026-11-25 系统级关机确认 (与"返回键退出程序框"同一条 action 通道):
             *   引擎前台阻塞主循环, os_core 的分发跑不到, 必须在本循环消费。
             *   上面已 pause 引擎 → 画面冻结, 直绘系统框; 取消则 resume 继续游戏,
             *   确认则真断电(不返回)。这条正是用户验证过"游戏里有效"的那条路径。 */
            os_power_shutdown_confirm(ctx);
            if (ops->resume) ops->resume();
            st7305_invalidate_frame();        /* 作废帧指纹, 下一帧整屏重画回游戏 */
            ctx->needs_redraw = true;
            vTaskDelay(pdMS_TO_TICKS(50));    /* 给恢复一帧稳定时间 */
            a = OS_ACTION_NONE;
        }
        /* ★ 2026-11-22 linit「长按返回 3s 强制退出所有、回桌面」:
         *   原来 HOME 与 BACK 一视同仁 ⇒ 游戏里长按返回 3s 仍然弹「退出程序?」,
         *   而且退完只回到游戏列表, 与 os_core 里"HOME = 强制回桌面"的语义不符
         *   (os_core 的注释还以为引擎页自己会处理, 实际这里只当 BACK 用)。
         *   现在: HOME 不询问、直接结束循环, 并请求"收尾完成后回桌面";
         *   短按 BACK 仍然弹确认框, 防误退的正常保护没有丢。 */
        if (a == OS_ACTION_HOME) {
            home_hard = true;
            exit_req  = true;
        } else if (a == OS_ACTION_BACK) {
            exit_req = true;
        }
        if (exit_req) {
            if (home_hard) break;                      /* 逃生口: 不询问 */
            if (eng_exit_confirm(ctx, ops)) break;
            /* ★ 2026-11-29: 框里把 BOOT 继续按到 3s ⇒ 输入层投 HOME, 框按"逃生"关掉并
             *   置标志。这里不能再当"取消"恢复游戏 —— 直接按 HOME 语义收尾回桌面。 */
            if (os_confirm_home_take()) { home_hard = true; break; }
            exit_req = false;
        }
        vTaskDelay(pdMS_TO_TICKS(16));
    }
    virtual_keys_set_enabled(false);
    input_set_gamepad_nav_enabled(true);
    input_set_gamepad_gamemode(false);  /* V1.2.x: 退出关卡, 结束游戏模式标志 */
    /* V1.5.x: 退出游戏刷新主循环输入时钟 — 引擎阻塞运行期间 main.c 的 last_input_ms
     * 停留在进游戏前旧值, 不回写则主循环恢复后 wp_screensaver_poll 立即判定空闲超时,
     * "退出游戏直接进壁纸" (且壁纸重新计时, 10 分钟软关机看似失效). 置活动标志后
     * 下一帧 input_consume_activity() 刷新 last_input_ms = now, 正常回到桌面. */
    input_mark_activity();
    st7305_clear(ctx->lcd, ST7305_COLOR_WHITE);
    ctx->needs_redraw = true;
    /* ★ 2026-10-30: 退出游戏 → 归还蓝牙 (引用计数归零则真拆栈, 还 ~71KB 内部 RAM)。
     *   放在最后: 此时引擎任务已停, 不会再有人读手柄。 */
    os_hw_lease_release(&s_bt_lease, OS_HW_BT);
    /* 长按返回 3s 退出: 本函数只负责"停引擎", 回桌面必须等调用方 xx_select()
     * 把 ROM/模拟任务真正 stop+unload 之后再做 —— 所以只投递请求, 由 os_tick 消费。 */
    if (home_hard) os_request_home(ctx);
}

/* ==== 右栏确认: 各引擎运行 (阻塞) ==== */
static void gb_select(ui_ctx_t *ctx, os_pane_t *p, const char *path, const char *name) {
    (void)p; (void)name;
    ESP_LOGI(TAG, "启动GB: %s", path);
    gb_emu_set_save_dir("/sdcard/data/saves/GB");
    eng_loading_start(ctx, path);               /* 0-100 加载进度 */
    gb_emu_set_progress_cb(eng_load_progress_cb);
    gb_emu_rom_t rom;
    if (gb_emu_load_rom(path, &rom) != ESP_OK) {
        gb_emu_set_progress_cb(NULL);
        ESP_LOGD(TAG, "GB ROM 加载失败: %s", path);
        return;
    }
    eng_loading_draw(100, s_load_text);         /* 读取完成 → 100% */
    gb_emu_set_progress_cb(NULL);
    input_set_gamepad_nav_enabled(false);
    esp_err_t st = gb_emu_start(&rom);   /* 启动模拟任务 (非阻塞) */
    if (st != ESP_OK) {
        ESP_LOGD(TAG, "GB 启动失败: %s", esp_err_to_name(st));
    } else {
        gb_emu_set_fullscreen((int)eng_ui_edm());   /* 显示模式 */
        eng_loop_ops_t ops = { gb_emu_set_joypad, gb_emu_pause, gb_emu_resume };
        eng_task_run_loop(ctx, &ops);     /* 前台运行, 直到确认退出 */
        gb_emu_stop();
        gb_emu_unload();
    }
    gb_emu_free_rom(&rom);
    input_set_gamepad_nav_enabled(true);
    ctx->needs_redraw = true;
}

static void gbc_select(ui_ctx_t *ctx, os_pane_t *p, const char *path, const char *name) {
    (void)p; (void)name;
    ESP_LOGI(TAG, "启动GBC: %s", path);
    gbc_emu_set_save_dir("/sdcard/data/saves/GBC");
    eng_loading_start(ctx, path);               /* 0-100 加载进度 */
    gbc_emu_set_progress_cb(eng_load_progress_cb);
    input_set_gamepad_nav_enabled(false);
    esp_err_t st = gbc_emu_start(path);   /* 启动模拟任务 (非阻塞, 加载期回调进度) */
    gbc_emu_set_progress_cb(NULL);              /* 加载完成, 移除回调 */
    eng_loading_draw(100, s_load_text);         /* 补齐到 100% 再进游戏, 避免 70% 就开局 */
    if (st != ESP_OK) {
        ESP_LOGD(TAG, "GBC 启动失败: %s", esp_err_to_name(st));
    } else {
        gbc_emu_set_fullscreen((int)eng_ui_edm());   /* 显示模式 */
        eng_loop_ops_t ops = { gbc_emu_set_joypad, gbc_emu_pause, gbc_emu_resume };
        eng_task_run_loop(ctx, &ops);
        gbc_emu_stop();
    }
    input_set_gamepad_nav_enabled(true);
    ctx->needs_redraw = true;
}

static void nes_select(ui_ctx_t *ctx, os_pane_t *p, const char *path, const char *name) {
    (void)p; (void)name;
    ESP_LOGI(TAG, "启动NES: %s", path);
    eng_loading_start(ctx, path);               /* 0-100 加载进度 */
    nes_emu_set_progress_cb(eng_load_progress_cb);
    input_set_gamepad_nav_enabled(false);
    esp_err_t st = nes_emu_start(path);   /* 启动模拟任务 (非阻塞, 加载期回调进度) */
    nes_emu_set_progress_cb(NULL);              /* 加载完成, 移除回调 */
    eng_loading_draw(100, s_load_text);         /* 补齐到 100% 再进游戏 */
    if (st != ESP_OK) {
        ESP_LOGD(TAG, "NES 启动失败: %s", esp_err_to_name(st));
    } else {
        nes_emu_set_fullscreen((int)eng_ui_edm());   /* 显示模式 */
        eng_loop_ops_t ops = { nes_emu_set_joypad, nes_emu_pause, nes_emu_resume };
        eng_task_run_loop(ctx, &ops);
        nes_emu_stop();
    }
    input_set_gamepad_nav_enabled(true);
    ctx->needs_redraw = true;
}


/* ===== 文曲星(LAVAX) 宿主接口: 该引擎自驱动运行(阻塞在 lavax_emu_load_and_run),
 * os 主循环不介入其循环, 故退出检测由宿主回调在 lavax poll 上下文中触发.
 * 确认浮层视觉沿用 os_dialog confirm 规范(见 svc_statusbar / os_dialog). */
static bool s_wqx_exit_asked = false;
bool menu_wqx_confirm_asked(void) { return s_wqx_exit_asked; }  /* 保留历史符号: lavax_platform_poll 查询浮层激活 */

/* 文曲星运行画面由自身绘制, 不能走 os 弹窗管道. 这里缓存当前 lcd, 在宿主退出检测回调里
 * 直接冻结帧直绘统一退出确认框 (os_confirm_exit_blocking). 确认=true 才真正请求退出. */
static st7305_handle_t *s_wqx_lcd = NULL;
static bool s_wqx_home = false;   /* ★ 2026-11-29: 本次退出是"长按 3s 回桌面", 收尾后调 os_request_home */

static bool lavax_host_exit_check(void) {
    /* ★ 2026-11-24: 文曲星自驱动阻塞运行(不走 eng_task_run_loop), 这里由
     *   lavax_platform_poll 每帧调用一次 ⇒ 借用这个"每帧钩子"做虚拟按键自动档跟随,
     *   否则自动隐藏对文曲星完全不生效 (lavax 内部 start 时无条件 set_enabled(true))。 */
    eng_ui_auto_follow();
    /* ★★ 2026-11-22 修「同一个动作被取两次」: 原来写成
     *      (input_get_action()==BACK) || (input_get_action()==HOME)
     *   本函数由 lavax_platform_poll **每帧**调用, 于是每帧至少消耗 1 个、最多 2 个
     *   排队动作:
     *     · 取到 BACK 才正确; 取到 CONFIRM/方向等 ⇒ want=false, 动作被直接丢弃;
     *     · 取到 HOME ⇒ 左边为假, 右边**再取一次**(此时队列多半已空) ⇒ want=false,
     *       这一次"返回/退出"就这么没了 —— 主观就是返回键偶发按不动。
     *   改成只取一次再比较, 语义不变, 但不再吞掉后续动作。 */
    menu_action_t a = input_get_action();
    bool want = ((os_action_t)a == OS_ACTION_BACK) || ((os_action_t)a == OS_ACTION_HOME);
    if (!want) return false;
    /* 已弹出确认框期间 (等待用户决定): 只认确认框自身交互, 不再每次触发 */
    if (s_wqx_exit_asked) return false;
    /* ★ 2026-11-29: HOME(长按退出键 3s) = 逃生口, 与 os_core / page_engine 一致,
     *   不弹"退出程序?"直接退出, 并记下"退出后回桌面"。 */
    if ((os_action_t)a == OS_ACTION_HOME) {
        s_wqx_home = true;
        return true;
    }
    s_wqx_exit_asked = true;
    bool confirm = os_confirm_exit_blocking(s_wqx_lcd);
    s_wqx_exit_asked = false;
    /* 框内把键继续按到 3s ⇒ 框以"逃生"关闭(返回 false 并置标志), 同样按 HOME 处理 */
    if (!confirm && os_confirm_home_take()) {
        s_wqx_home = true;
        return true;
    }
    return confirm;
}

static void lavax_select(ui_ctx_t *ctx, os_pane_t *p, const char *path, const char *name) {
    (void)p; (void)name;
    ESP_LOGI(TAG, "启动文曲星: %s", path);
    s_wqx_lcd = ctx->lcd;   /* 缓存屏句柄, 供退出确认直绘用 */
    input_set_gamepad_nav_enabled(false);
    input_set_gamepad_gamemode(true);   /* V1.2.x: 文曲星自驱动阻塞运行, 标记游戏模式 */
    /* path 可能是游戏文件夹 (内含 Lava 子目录), 解析出 .lav 文件再运行 */
    char lav[160];
    const char *run = path;
    if (!wqx_ends_lav(path)) {
        if (wqx_resolve_lav(path, lav, sizeof(lav)) != 0) {
            ESP_LOGD(TAG, "文曲星: %s 内未找到 .lav", path);
            input_set_gamepad_nav_enabled(true);
            input_set_gamepad_gamemode(false);
            os_dialog_toast(ctx, "\xe6\x9c\xaa\xe6\x89\xbe\xe5\x88\xb0\xe6\xb8\xb8\xe6\x88\x8f"); /* 未找到游戏 */
            return;
        }
        run = lav;
        ESP_LOGI(TAG, "文曲星已定位 .lav: %s", run);
    }
    lavax_set_display_mode((int)eng_ui_edm());      /* 显示模式: 0点对点/1全屏/2拉伸 */
    lavax_set_exit_check(lavax_host_exit_check);   /* 返回键 -> 请求退出(确认浮层后续按 os_dialog 标准接入) */
    /* ★ 2026-10-30: 文曲星是自驱动阻塞运行(不走 eng_task_run_loop), 这里单独按需申请蓝牙 */
    if (bt_manager_has_saved_pad()) os_hw_lease_acquire(&s_bt_lease, OS_HW_BT);
    lavax_emu_load_and_run(run);   /* 阻塞直到退出 */
    os_hw_lease_release(&s_bt_lease, OS_HW_BT);   /* 退出即还蓝牙内存 */
    input_set_gamepad_nav_enabled(true);
    input_set_gamepad_gamemode(false);  /* V1.2.x: 文曲星退出, 结束游戏模式标志 */
    input_mark_activity();   /* V1.5.x: 同 eng_task_run_loop — 刷新主循环输入时钟, 防退出即进壁纸 */
    if (s_wqx_home) {
        s_wqx_home = false;
        os_request_home(ctx);   /* 长按 3s: 退出后直接回桌面 (os_tick 消费) */
    } else {
        ctx->needs_redraw = true;
    }
}

static void vpet_select(ui_ctx_t *ctx, os_pane_t *p, const char *path, const char *name) {
    (void)p; (void)name;
    ESP_LOGI(TAG, "启动暴龙机: %s", path);
    input_set_gamepad_nav_enabled(false);
    esp_err_t st = vpet_emu_start(path);   /* 启动模拟任务 (非阻塞) */
    if (st != ESP_OK) ESP_LOGD(TAG, "VPET 启动失败: %s", esp_err_to_name(st));
    else {
        vpet_emu_set_display((int)eng_ui_edm(), eng_ui_gray());   /* 显示模式 + 灰度 */
        eng_loop_ops_t ops = { vpet_emu_set_joypad, vpet_emu_pause, vpet_emu_resume };
        eng_task_run_loop(ctx, &ops);
        vpet_emu_stop();
        vpet_emu_unload();
    }
    input_set_gamepad_nav_enabled(true);
    ctx->needs_redraw = true;
}

/* ==== 各页面静态双栏 state (PSRAM, 省内部 RAM) ==== */
/* ★★★ 2026-10-25 内存优化 (linit): 引擎列表 pane 每个 59168B, 原来 7 个**静态常驻** 404KB。
 *   现在: **进哪个游戏页才分配那一个**, 退出页面(on_exit)立刻归还 ⇒ 平时 0, 浏览列表时 59KB。
 *   列表内容本来就是进页面时 pane_setup() 重扫目录重建的, 不需要落 TF/Flash 缓存
 *   (写入只增加磨损和延迟, 扫描本身很便宜)。写法 (s_gb_p.x / &s_gb_p) 保持原样。 */
enum { PANE_GB, PANE_GBC, PANE_NES, PANE_MD, PANE_SMS, PANE_LAV, PANE_VPET, PANE_AB, PANE_N };
static os_pane_t *s_panes;
static int        s_pane_idx = -1;
static os_pane_t  s_pane_fallback;   /* 内存全部分配失败时的最后兜底 (不参与释放) */

/* ★ 2026-11-21 linit「取消预加载, 开二级菜单才后台加载, 退出就卸掉」:
 *   s_page_engine = 本页对应的引擎 (ENGINE_COUNT = 无), on_exit 只卸它一个. */
static engine_id_t s_page_engine = ENGINE_COUNT;

/* 进游戏页的公共前置: 有 TF 卡才后台加载引擎.
 * 无卡时加载纯浪费 (gam4980 6.28MB / 其它几百 KB~MB, 还有百毫秒级初始化),
 * 而且列表本身就是空的 —— 直接跳过.
 * sd_wait_ready() 内部有"已确认无卡"门闸 ⇒ 无卡时立即返回, 不重复探测.
 * ★ 2026-11-22: 加载失败要让人看见 —— 原来静默失败, 界面只剩空列表/黑屏. */
static void eng_enter_load(ui_ctx_t *ctx, engine_id_t id) {
    s_page_engine = id;
    if (!sd_wait_ready(600, true)) {
        ESP_LOGI(TAG, "无 TF 卡 ⇒ 跳过引擎 %d 加载 (列表仍可正常打开)", (int)id);
        return;
    }
    if (engine_manager_load(id, ctx ? ctx->lcd : NULL) != ESP_OK && ctx)
        os_dialog_toast(ctx, "引擎加载失败");
}
static os_pane_t *panes_get(int i) {
    if (s_panes && s_pane_idx != i) { heap_caps_free(s_panes); s_panes = NULL; s_pane_idx = -1; }  /* 换页先还旧的 */
    if (!s_panes) {
        s_panes = heap_caps_calloc(1, sizeof(os_pane_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_panes) s_panes = heap_caps_calloc(1, sizeof(os_pane_t), MALLOC_CAP_8BIT);  /* 兜底: 内部 RAM */
        if (!s_panes) {
            /* ★ 2026-11-22: 两条路都失败时原来返回 NULL, 而调用处是 `#define s_gb_p (*panes_get(..))`
             *   ⇒ 立即解引用空指针崩溃。给一块静态兜底, 界面退化为"列表空", 但不会死机。
             *   另外兜底成功也必须记 s_pane_idx, 否则每次取都重新 calloc(列表状态每帧被清零)。 */
            ESP_LOGW("ENGINE", "列表 pane 分配失败 (%u B) ⇒ 用静态兜底", (unsigned)sizeof(os_pane_t));
            return &s_pane_fallback;
        }
        s_pane_idx = i;
    }
    return s_panes;
}
/* 页面退出: 释放该页的列表 pane, 并卸载本页的引擎 (2026-11-21 linit: 退出即还内存) */
static void eng_page_exit(ui_ctx_t *ctx) {
    (void)ctx;
    /* ★ 2026-10-30 兜底: 游戏异常退出/中途返回时也要还蓝牙
     *   (正常路径已在 eng_task_run_loop 末尾 release; lease 幂等, 重复调用安全) */
    os_hw_lease_release(&s_bt_lease, OS_HW_BT);
    /* ★ 2026-11-21: 只卸载"本页打开过的那一个引擎", 不再等回主菜单.
     *   engine_manager 内部有加载标记 ⇒ 没加载过就一个字都不动. */
    if (s_page_engine != ENGINE_COUNT) {
        engine_manager_unload(s_page_engine);
        s_page_engine = ENGINE_COUNT;
    }
    if (s_panes) { heap_caps_free(s_panes); s_panes = NULL; s_pane_idx = -1; }
}
#define s_gb_p   (*panes_get(PANE_GB))
#define s_gbc_p  (*panes_get(PANE_GBC))
#define s_nes_p  (*panes_get(PANE_NES))
#define s_md_p   (*panes_get(PANE_MD))
#define s_sms_p  (*panes_get(PANE_SMS))
#define s_lav_p  (*panes_get(PANE_LAV))
#define s_vpet_p (*panes_get(PANE_VPET))
#define s_ab_p   (*panes_get(PANE_AB))

/* ==== GB 页面 ==== */
static void gb_enter(ui_ctx_t *ctx) {
    eng_enter_load(ctx, ENGINE_GB);
    s_gb_p.fav_enabled = true; s_gb_p.fav_engine = FAV_ENGINE_GB;
    pane_setup(&s_gb_p, ctx, GB_ROOT, is_gb, gb_select);
}
static void gb_render(ui_ctx_t *ctx)   { pane_render(ctx, &s_gb_p); }
static void gb_action(ui_ctx_t *ctx, os_action_t a) { pane_action(ctx, &s_gb_p, a); }
static bool gb_touch(ui_ctx_t *ctx, int x, int y)   { return pane_touch(ctx, &s_gb_p, x, y); }
static void gb_poll(ui_ctx_t *ctx)     { pane_poll(ctx, &s_gb_p); }

static const os_module_t s_mod_gb = {
    .name       = "engine_gb",
    .page_id    = OS_PAGE_GB_GAME,
    .on_exit   = eng_page_exit,
    .on_enter   = gb_enter,
    .render     = gb_render,
    .action     = gb_action,
    .touch      = gb_touch,
    .poll       = gb_poll,
    .fullscreen = false,
};

/* ==== GBC 页面 (复用 ENGINE_GB, 存档目录独立) ==== */
static void gbc_enter(ui_ctx_t *ctx) {
    eng_enter_load(ctx, ENGINE_GB);
    s_gbc_p.fav_enabled = true; s_gbc_p.fav_engine = FAV_ENGINE_GBC;
    pane_setup(&s_gbc_p, ctx, GBC_ROOT, is_gbc, gbc_select);
}
static void gbc_render(ui_ctx_t *ctx)   { pane_render(ctx, &s_gbc_p); }
static void gbc_action(ui_ctx_t *ctx, os_action_t a) { pane_action(ctx, &s_gbc_p, a); }
static bool gbc_touch(ui_ctx_t *ctx, int x, int y)   { return pane_touch(ctx, &s_gbc_p, x, y); }
static void gbc_poll(ui_ctx_t *ctx)     { pane_poll(ctx, &s_gbc_p); }

static const os_module_t s_mod_gbc = {
    .name       = "engine_gbc",
    .page_id    = OS_PAGE_GBC_GAME,
    .on_exit   = eng_page_exit,
    .on_enter   = gbc_enter,
    .render     = gbc_render,
    .action     = gbc_action,
    .touch      = gbc_touch,
    .poll       = gbc_poll,
    .fullscreen = false,
};

/* ==== NES 页面 ==== */
static void nes_enter(ui_ctx_t *ctx) {
    eng_enter_load(ctx, ENGINE_NES);
    s_nes_p.fav_enabled = true; s_nes_p.fav_engine = FAV_ENGINE_FC;   /* NES 合并到 FC */
    pane_setup(&s_nes_p, ctx, NES_ROOT, is_nes, nes_select);
}
static void nes_render(ui_ctx_t *ctx)   { pane_render(ctx, &s_nes_p); }
static void nes_action(ui_ctx_t *ctx, os_action_t a) { pane_action(ctx, &s_nes_p, a); }
static bool nes_touch(ui_ctx_t *ctx, int x, int y)   { return pane_touch(ctx, &s_nes_p, x, y); }
static void nes_poll(ui_ctx_t *ctx)     { pane_poll(ctx, &s_nes_p); }

static const os_module_t s_mod_nes = {
    .name       = "engine_nes",
    .page_id    = OS_PAGE_NES_GAME,
    .on_exit   = eng_page_exit,
    .on_enter   = nes_enter,
    .render     = nes_render,
    .action     = nes_action,
    .touch      = nes_touch,
    .poll       = nes_poll,
    .fullscreen = false,
};

#if LINTOS_ENABLE_MD
/* ==== MD/Genesis 页面 ==== */
static void md_select(ui_ctx_t *ctx, os_pane_t *p, const char *path, const char *name) {
    (void)p; (void)name;
    ESP_LOGI(TAG, "启动MD: %s", path);
    eng_loading_start(ctx, path);
    md_emu_set_progress_cb(eng_load_progress_cb);
    input_set_gamepad_nav_enabled(false);
    esp_err_t st = md_emu_start(path);
    md_emu_set_progress_cb(NULL);
    eng_loading_draw(100, s_load_text);
    if (st != ESP_OK) {
        ESP_LOGD(TAG, "MD 启动失败: %s", esp_err_to_name(st));
    } else {
        md_emu_set_fullscreen((int)eng_ui_edm());
        eng_loop_ops_t ops = { md_emu_set_joypad, md_emu_pause, md_emu_resume };
        eng_task_run_loop(ctx, &ops);
        md_emu_stop();
    }
    input_set_gamepad_nav_enabled(true);
    ctx->needs_redraw = true;
}

static void md_enter(ui_ctx_t *ctx) {
    eng_enter_load(ctx, ENGINE_MD);
    s_md_p.fav_enabled = true; s_md_p.fav_engine = FAV_ENGINE_MD;
    pane_setup(&s_md_p, ctx, MD_ROOT, is_md, md_select);
}
static void md_render(ui_ctx_t *ctx)   { pane_render(ctx, &s_md_p); }
static void md_action(ui_ctx_t *ctx, os_action_t a) { pane_action(ctx, &s_md_p, a); }
static bool md_touch(ui_ctx_t *ctx, int x, int y)   { return pane_touch(ctx, &s_md_p, x, y); }
static void md_poll(ui_ctx_t *ctx)     { pane_poll(ctx, &s_md_p); }

static const os_module_t s_mod_md = {
    .name       = "engine_md",
    .page_id    = OS_PAGE_MD_GAME,
    .on_exit   = eng_page_exit,
    .on_enter   = md_enter,
    .render     = md_render,
    .action     = md_action,
    .touch      = md_touch,
    .poll       = md_poll,
    .fullscreen = false,
};
#endif

/* ==== SMS/GG 页面 ==== */
static void sms_select(ui_ctx_t *ctx, os_pane_t *p, const char *path, const char *name) {
    (void)p; (void)name;
    ESP_LOGI(TAG, "启动SMS: %s", path);
    eng_loading_start(ctx, path);
    sms_emu_set_progress_cb(eng_load_progress_cb);
    input_set_gamepad_nav_enabled(false);
    esp_err_t st = sms_emu_start(path);
    sms_emu_set_progress_cb(NULL);
    eng_loading_draw(100, s_load_text);
    if (st != ESP_OK) {
        ESP_LOGD(TAG, "SMS 启动失败: %s", esp_err_to_name(st));
    } else {
        sms_emu_set_fullscreen((int)eng_ui_edm());
        eng_loop_ops_t ops = { sms_emu_set_joypad, sms_emu_pause, sms_emu_resume };
        eng_task_run_loop(ctx, &ops);
        sms_emu_stop();
    }
    input_set_gamepad_nav_enabled(true);
    ctx->needs_redraw = true;
}

static void sms_enter(ui_ctx_t *ctx) {
    eng_enter_load(ctx, ENGINE_SMS);
    s_sms_p.fav_enabled = true; s_sms_p.fav_engine = FAV_ENGINE_SMS;
    pane_setup(&s_sms_p, ctx, SMS_ROOT, is_sms, sms_select);
}
static void sms_render(ui_ctx_t *ctx)   { pane_render(ctx, &s_sms_p); }
static void sms_action(ui_ctx_t *ctx, os_action_t a) { pane_action(ctx, &s_sms_p, a); }
static bool sms_touch(ui_ctx_t *ctx, int x, int y)   { return pane_touch(ctx, &s_sms_p, x, y); }
static void sms_poll(ui_ctx_t *ctx)     { pane_poll(ctx, &s_sms_p); }

static const os_module_t s_mod_sms = {
    .name       = "engine_sms",
    .page_id    = OS_PAGE_SMS_GAME,
    .on_exit   = eng_page_exit,
    .on_enter   = sms_enter,
    .render     = sms_render,
    .action     = sms_action,
    .touch      = sms_touch,
    .poll       = sms_poll,
    .fullscreen = false,
};

/* ==== 文曲星 (LavaX) 页面 ==== */
static void lavax_enter(ui_ctx_t *ctx) {
    eng_enter_load(ctx, ENGINE_LAVAX);
    s_lav_p.fav_enabled = true; s_lav_p.fav_engine = FAV_ENGINE_WQX;
    /* ★ 2026-10-29 修「Lava 文件夹出现在收藏栏下方」:
     *   s_panes 是**共享单例** (换引擎 heap_caps_free + calloc 重建),
     *   而 pane_setup() 内部就会调 os_pane_build_right() —— 原来 is_item_d
     *   是在 pane_setup **之后**才赋值, 于是 build_right 用的是 is_item (只认 .lav 后缀),
     *   目录过滤形同虚设。必须在 pane_setup 之前全部就位。 */
    s_lav_p.exclude_dir = wqx_exclude_lava;   /* 左栏: 不显示 Lava / LavaData 资源目录 */
    s_lav_p.is_item_d   = wqx_is_game_dir;    /* 右栏: 只认"含 .lav 的游戏文件夹" */
    pane_setup(&s_lav_p, ctx, LAVAX_ROOT, is_lav, lavax_select);
}
static void lavax_render(ui_ctx_t *ctx)   { pane_render(ctx, &s_lav_p); }
static void lavax_action(ui_ctx_t *ctx, os_action_t a) { pane_action(ctx, &s_lav_p, a); }
static bool lavax_touch(ui_ctx_t *ctx, int x, int y)   { return pane_touch(ctx, &s_lav_p, x, y); }
static void lavax_poll(ui_ctx_t *ctx)     { pane_poll(ctx, &s_lav_p); }

static const os_module_t s_mod_lavax = {
    .name       = "engine_lavax",
    .page_id    = OS_PAGE_WQX,
    .on_exit   = eng_page_exit,
    .on_enter   = lavax_enter,
    .render     = lavax_render,
    .action     = lavax_action,
    .touch      = lavax_touch,
    .poll       = lavax_poll,
    .fullscreen = false,
};

/* ==== 暴龙机 (VPET) 页面 ==== */
static void vpet_enter(ui_ctx_t *ctx) {
    eng_enter_load(ctx, ENGINE_VPET);
    s_vpet_p.fav_enabled = true; s_vpet_p.fav_engine = FAV_ENGINE_VPET;
    pane_setup(&s_vpet_p, ctx, VPET_ROOT, is_bin, vpet_select);
}
static void vpet_render(ui_ctx_t *ctx)   { pane_render(ctx, &s_vpet_p); }
static void vpet_action(ui_ctx_t *ctx, os_action_t a) { pane_action(ctx, &s_vpet_p, a); }
static bool vpet_touch(ui_ctx_t *ctx, int x, int y)   { return pane_touch(ctx, &s_vpet_p, x, y); }
static void vpet_poll(ui_ctx_t *ctx)     { pane_poll(ctx, &s_vpet_p); }

static const os_module_t s_mod_vpet = {
    .name       = "engine_vpet",
    .page_id    = OS_PAGE_VPET,
    .on_exit   = eng_page_exit,
    .on_enter   = vpet_enter,
    .render     = vpet_render,
    .action     = vpet_action,
    .touch      = vpet_touch,
    .poll       = vpet_poll,
    .fullscreen = false,
};

/* ==== ArduBoy 页面 (os_pane 双栏: 扫描 /sdcard/AB 下的 .hex, 经 simavr ATmega32u4 运行) ==== */

static void ab_select(ui_ctx_t *ctx, os_pane_t *p, const char *path, const char *name) {
    (void)p; (void)name;
    ESP_LOGI(TAG, "启动ArduBoy: %s", path);
    input_set_gamepad_nav_enabled(false);
    /* ArduBoy 虚拟按键: 十字方向 + A/B (STANDARD) */
    virtual_keys_set_layout(VK_LAYOUT_STANDARD);
    esp_err_t st = arduboy_avr_start(path);   /* 启动模拟任务 (非阻塞) */
    if (st != ESP_OK) ESP_LOGD(TAG, "ArduBoy 启动失败: %s", esp_err_to_name(st));
    else {
        arduboy_avr_set_fullscreen((int)eng_ui_edm());   /* 显示模式 (引擎优化) */
        eng_loop_ops_t ops = { arduboy_avr_set_joypad, arduboy_avr_pause, arduboy_avr_resume };
        eng_task_run_loop(ctx, &ops);
        arduboy_avr_stop();
    }
    input_set_gamepad_nav_enabled(true);
    ctx->needs_redraw = true;
}

static void ab_enter(ui_ctx_t *ctx) {
    eng_enter_load(ctx, ENGINE_ARDUBOY);
    s_ab_p.fav_enabled = true; s_ab_p.fav_engine = FAV_ENGINE_AB;
    pane_setup(&s_ab_p, ctx, AB_ROOT, is_ab, ab_select);
}
static void ab_render(ui_ctx_t *ctx)   { pane_render(ctx, &s_ab_p); }
static void ab_action(ui_ctx_t *ctx, os_action_t a) { pane_action(ctx, &s_ab_p, a); }
static bool ab_touch(ui_ctx_t *ctx, int x, int y)   { return pane_touch(ctx, &s_ab_p, x, y); }
static void ab_poll(ui_ctx_t *ctx)     { pane_poll(ctx, &s_ab_p); }

static const os_module_t s_mod_arduboy = {
    .name       = "engine_arduboy",
    .page_id    = OS_PAGE_ARDUBOY_GAME,
    .on_exit   = eng_page_exit,
    .on_enter   = ab_enter,
    .render     = ab_render,
    .action     = ab_action,
    .touch      = ab_touch,
    .poll       = ab_poll,
    .fullscreen = false,
};



/* ==== 注册全部引擎页面 ==== */
void os_page_engine_register_all(void) {
    os_register(&s_mod_gb);
    os_register(&s_mod_gbc);
    os_register(&s_mod_nes);
#if LINTOS_ENABLE_MD
    os_register(&s_mod_md);
#endif
    os_register(&s_mod_sms);
    os_register(&s_mod_lavax);
    os_register(&s_mod_vpet);
    os_register(&s_mod_arduboy);
}