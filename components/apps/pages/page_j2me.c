/*
 * page_j2me.c — Java (nano_j2me) 引擎: JAR 库 + 引擎优化 + 运行.
 *
 * ★ 2026-11-30 linit: 本页不再自己写一套 UI。
 *   以前这里抄了一份 page_engine 的设置渲染/点选 (还多出「导入JAR / 删除JAR」),
 *   同一份界面维护两处。现在与 GB/GBC/NES/MD/SMS/文曲星/暴龙机 一样走 engine_ui:
 *     · 双栏骨架  eng_pane_setup / _render / _action / _touch / _poll
 *     · 引擎优化  eng_ui_settings_render / _select (7 个标准行, 存 os_gset 命名空间)
 *     · 本页自己的 2 行 (画面旋转 / 数字键盘) 用 eng_ui_set_extra() 追加;
 *       原「显示方式」与共享「显示模式」重复, 已删, 缩放统一由显示模式三档控制
 *   左栏与其它引擎完全一致: [引擎优化] [收藏栏] [全部] [子目录…]
 *   右栏: J2ME_ROM_ROOT 下的 .jar (子目录按左栏分类显示, 与其它引擎相同).
 *
 * 运行: 复用共享退出流程 os_confirm_exit_blocking + virtual_keys.
 */
#include "os.h"
#include "os_pane.h"
#include "apps_pages.h"
#include "engine_ui.h"    /* 双栏骨架 + 引擎优化设置 (与其他引擎同一份实现) */
#include "j2me_emu.h"
#include "input.h"
#include "virtual_keys.h"
#include "bt_manager.h"   /* bt_manager_is_connected: 虚拟手柄"自动"档 */
#include "favorites.h"    /* 收藏栏: os_pane 的 fav_* 通路 */
#include "os_fs.h"        /* os_fs_mkdirs: 走 SD 卡闸门建库目录 */
#include "ui_common.h"
#include "esp_log.h"
#include "esp_attr.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>
#include <stdio.h>

#define TAG "PGJ2ME"

static os_pane_t   s_pane;
static j2me_cfg_t  s_cfg;
static bool        s_loaded = false;
static bool        s_home_hard = false;
static ui_ctx_t   *s_ctx = NULL;

/* ---------------- J2ME 自己的 2 行 (追加在 7 个标准行之后) ----------------
 * ★ 2026-11-30: 删掉原来的「显示方式(填充/适应)」——它与共享「显示模式」重复,
 *   且那行只改 s_cfg.scale, 渲染层已不再消费。缩放统一由共享显示模式三档控制。 */
#define JS_EXTRA_ROT      0
#define JS_EXTRA_NUMPAD   1
#define JS_EXTRA_COUNT    2
#define JS_SET_COUNT      (ENG_SET_COUNT + JS_EXTRA_COUNT)

static const char *rot_name(uint8_t r)
{
    switch (r) {
    case J2ME_ROT_0:   return "0";
    case J2ME_ROT_90:  return "90";
    case J2ME_ROT_180: return "180";
    default:           return "270";
    }
}

/* 名字补到 5 字宽 → 冒号与标准行对齐 */
static void js_extra_render(ui_ctx_t *ctx, int idx, char *buf, size_t n)
{
    (void)ctx;
    switch (idx) {
    case JS_EXTRA_ROT:    eng_ui_pad_label(buf, n, 5, "画面旋转", rot_name(s_cfg.rot)); break;
    case JS_EXTRA_NUMPAD: eng_ui_pad_label(buf, n, 5, "数字键盘", s_cfg.numpad ? "开" : "关"); break;
    default: break;
    }
}

static void js_extra_select(ui_ctx_t *ctx, int idx)
{
    (void)ctx;
    switch (idx) {
    case JS_EXTRA_ROT:    s_cfg.rot = (uint8_t)((s_cfg.rot + 1) % 4); break;
    case JS_EXTRA_NUMPAD: s_cfg.numpad ^= 1; break;
    default: return;
    }
    j2me_cfg_save(&s_cfg);
    j2me_emu_apply_cfg(&s_cfg);
}

/* ---------------- file filter / pane ---------------- */
static bool is_jar(const char *name) { return j2me_is_jar(name); }

static void js_select(ui_ctx_t *ctx, os_pane_t *p, const char *path, const char *name);

static void js_pane_setup(ui_ctx_t *ctx)
{
    (void)ctx;
    /* 收藏栏要在 os_pane_reset 之前设好 (reset 里按 fav_enabled 算左栏索引) */
    s_pane.fav_enabled = true;
    s_pane.fav_engine = (int)FAV_ENGINE_J2ME;
    eng_pane_setup(&s_pane, J2ME_ROM_ROOT, is_jar, js_select,
                   "引擎优化", JS_SET_COUNT,
                   eng_ui_settings_render, eng_ui_settings_select);
}

/* ---------------- run loop ----------------
 * The VM task paints the game; this task pumps input and handles exit.
 * It follows the same shape as page_engine's eng_task_run_loop. */
static void js_run(const char *path)
{
    ui_ctx_t *ctx = s_ctx;
    if (!ctx) return;
    j2me_cfg_load(&s_cfg);
    /* ★ 2026-11-30: 「引擎优化」的显示类设置每次开游戏都从全局 os_gset 读一次,
     *   不在 j2me 自己的 NVS 存副本 —— 与其他引擎一致, 改完立即生效、不会两边不同步。 */
    s_cfg.vk         = eng_ui_evk();
    s_cfg.disp_mode  = eng_ui_edm();          /* 0点对点 / 1全屏 / 2拉伸 */
    s_cfg.aa         = eng_ui_aa()  ? 1 : 0;
    s_cfg.gray       = eng_ui_gray() ? 1 : 0;
    /* ★ 2026-11-30 (第二轮): 不再把 Java 的灰度设置写给 GBC 全局 (board_shim_set_gb_gray)
     *   —— Java 已改为自己的 8bit 亮度 + 8x8 Bayer 链路, 那条调用只会顺手改掉
     *   GB/GBC 引擎的观感, 属于跨引擎串味。 */
    /* ★ 2026-11-30 核对修正: 虚拟手柄/数字键盘的旋转变换必须在 VM 启动**之前**
     *   设好 —— j2me_emu_start 会立刻拉起 VM 任务并可能首帧就 present,
     *   若 rotation 还停在上一局的值, 头几帧数字键盘/手柄会画错位置。
     *   A/B 斜向关系由刚体旋转保持不变。 */
    virtual_keys_set_layout(VK_LAYOUT_STANDARD);
    virtual_keys_set_rotation(s_cfg.rot);
    if (j2me_emu_start(path, ctx->lcd, &s_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "failed to start %s", path);
        return;
    }
    s_home_hard = false;
    input_mark_activity();
    input_set_gamepad_nav_enabled(false);
    input_set_gamepad_gamemode(true);
    virtual_keys_set_hide_selsta(false);
    virtual_keys_set_pill_labels(NULL, NULL);
    virtual_keys_set_enabled(s_cfg.vk == 1 ||
                             (s_cfg.vk == 2 && !bt_manager_any_connected()));

    bool exit_req = false;
    bool paused_for_ss = false;    /* 与 page_engine 一致: 屏保期间暂停引擎, 消除抢屏 */
    while (j2me_emu_is_running()) {
        j2me_emu_poll();
        eng_ui_auto_follow();       /* 自动档: 手柄连上即收起虚拟按键 */
        os_action_t a = (os_action_t)input_get_action();

        /* ★ 2026-11-30 修「屏保/动态壁纸与 Java 游戏互相抢画面」:
         *   J2ME 的 VM 在独立任务里持续 st7305_flush, 屏保监视任务也在画壁纸 ⇒
         *   两边双写同屏闪烁。这里照 page_engine 的做法: 屏保激活即暂停引擎
         *   (j2me_set_paused 让 present 直接 return、poll 不再喂输入), 唤醒后恢复。 */
        bool ss = os_screensaver_active();
        if (ss && !paused_for_ss) { j2me_set_paused(true); paused_for_ss = true; }
        else if (!ss && paused_for_ss) { j2me_set_paused(false); paused_for_ss = false; }

        if (ss) {
            a = OS_ACTION_NONE;    /* 屏保接管期间不响应退出/操作 */
        } else if (a == OS_ACTION_POWER_LOCK) {
            os_screensaver_force_enter();
            a = OS_ACTION_NONE;
        } else if (a == OS_ACTION_POWER_SHUTDOWN) {
            j2me_set_paused(true);
            os_power_shutdown_confirm(ctx);   /* 取消则继续游戏; 确认则不返回 */
            /* 恢复时按屏保状态决定: 若确认框期间屏保已激活, 必须继续保持暂停,
             * 否则引擎恢复刷屏会与动态壁纸双写抢画面。 */
            j2me_set_paused(os_screensaver_active());
            st7305_invalidate_frame();
            ctx->needs_redraw = true;
            a = OS_ACTION_NONE;
        }

        if (a == OS_ACTION_HOME) { s_home_hard = true; exit_req = true; }
        else if (a == OS_ACTION_BACK) exit_req = true;

        if (exit_req) {
            if (s_home_hard) break;
            j2me_set_paused(true);          /* freeze game frame behind dialog */
            input_consume_tap(NULL, NULL);
            bool ok = os_confirm_exit_blocking(ctx->lcd);
            /* 同关机框: 弹框阻塞期间屏保可能已激活, 恢复要以实际 ss 状态为准 */
            j2me_set_paused(os_screensaver_active());
            if (ok) { j2me_emu_request_quit(); break; }
            if (os_confirm_home_take()) { s_home_hard = true; break; }
            exit_req = false;
        }
        vTaskDelay(pdMS_TO_TICKS(16));
    }
    /* Clean teardown waits for the VM task and frees PSRAM buffers. */
    j2me_emu_request_quit();
    j2me_emu_wait();
    virtual_keys_set_enabled(false);
    input_set_gamepad_nav_enabled(true);
    input_set_gamepad_gamemode(false);
    input_mark_activity();
    input_arm_release_guard();
    st7305_clear(ctx->lcd, ST7305_COLOR_WHITE);
    ctx->needs_redraw = true;
    if (s_home_hard) os_request_home(ctx);
}

static void js_select(ui_ctx_t *ctx, os_pane_t *p, const char *path, const char *name)
{
    (void)p; (void)name;
    if (!path) return;
    js_run(path);
}

/* ---------------- lifecycle ---------------- */
static void js_on_enter(ui_ctx_t *ctx)
{
    s_ctx = ctx;
    j2me_cfg_load(&s_cfg);
    /* ★ 2026-11-30: 进入页面即确保库目录 /sdcard/roms/java 存在 (逐级创建, 幂等),
     *   并把旧的 roms/j2me 内容并进来 —— 应用显示名是「Java」, 用户会把游戏放进
     *   roms/java; 老固件用的是 roms/j2me, 两条路径都要能读到, 不能各看一半。
     *   卡未挂载时返回 ESP_ERR_NOT_FOUND, 略过即可 (右栏显示空列表)。 */
    (void)os_fs_mkdirs(J2ME_ROM_ROOT);   /* 走 os_fs 卡闸门建目录 */
    (void)j2me_lib_ensure();             /* 再把旧的 roms/j2me 并进来 */
    /* J2ME 合成器没接 vid_tune —— 「画面优化器」按了没反应, 整行隐藏
     * (只在本页生效; on_exit 复位, 不影响其他引擎)。 */
    eng_ui_set_std_mask(1u << 6);
    eng_ui_set_extra(JS_EXTRA_COUNT, js_extra_render, js_extra_select);
    js_pane_setup(ctx);
    s_loaded = true;
}

static void js_on_exit(ui_ctx_t *ctx)
{
    (void)ctx;
    s_loaded = false;
    s_ctx = NULL;
    eng_ui_set_std_mask(0);              /* 复位掩码, 其他引擎仍显示全部 7 行 */
    eng_ui_set_extra(0, NULL, NULL);
    virtual_keys_set_enabled(false);
    virtual_keys_set_rotation(0);        /* 复位, 其他引擎不受旋转影响 */
    virtual_keys_set_layout(VK_LAYOUT_STANDARD);
    virtual_keys_set_pill_labels(NULL, NULL);
}

static void js_render(ui_ctx_t *ctx)
{
    if (!ctx->lcd) return;
    if (!s_loaded) { st7305_clear(ctx->lcd, ST7305_COLOR_WHITE); return; }
    eng_pane_render(ctx, &s_pane);
}

static void js_action(ui_ctx_t *ctx, os_action_t a)
{
    /* 长按 = 收藏/取消收藏 (os_pane 统一语义, 与其他引擎完全一致) */
    eng_pane_action(ctx, &s_pane, a);
}

static bool js_touch(ui_ctx_t *ctx, int x, int y)
{
    return eng_pane_touch(ctx, &s_pane, x, y);
}

static void js_poll(ui_ctx_t *ctx)
{
    eng_pane_poll(ctx, &s_pane);
}

static const os_module_t s_mod_j2me = {
    .name = "j2me",
    .page_id = OS_PAGE_J2ME,
    .on_enter = js_on_enter,
    .on_exit = js_on_exit,
    .render = js_render,
    .action = js_action,
    .touch = js_touch,
    .poll = js_poll,
    .modal = false,
    .fullscreen = false,
    .exit_confirm = false,   /* engine-style: confirm happens inside js_run */
};

void os_page_j2me_register(void)
{
    os_register(&s_mod_j2me);
}
