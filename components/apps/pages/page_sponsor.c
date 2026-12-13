/**
 * page_sponsor.c — 「请作者喝杯饮料」全屏二维码弹窗.
 *
 * 用 os_dialog 自定义整层 (count=0 + touch_full), 不再压独立页面:
 * 旧实现 os_push(OS_PAGE_SPONSOR) 某一次返回会把设置页留在"无弹窗"的空壳状态,
 * 用户看到的就是"按返回先到一个空白界面, 再按一次才回主菜单"。
 *
 * 打开期间隐藏状态栏 —— 二维码 300×300 顶满屏高, 24px 状态条会压掉定位图案;
 * 关闭时恢复。连点 5 下切换"显示隐藏应用"的彩蛋保留。
 */
#include "os.h"
#include "ui_common.h"
#include "sponsor_qr.inc"   /* 收款码位图: QR_W/H + sponsor_icon_qr_300 */
#include "esp_log.h"
#include "esp_timer.h"
#include <string.h>

#define TAG "SPONSOR"

static void sponsor_tap(ui_ctx_t *ctx);   /* fwd: 5 连点切换 */

static bool spr_render(ui_ctx_t *ctx, os_dlg_stack_t *d, void *ud) {
    (void)d; (void)ud;
    st7305_handle_t *lcd = ctx->lcd;
    if (!lcd) return true;
    st7305_clear(lcd, ST7305_COLOR_WHITE);
    /* 全屏 1:1 显示收款码 (400x300 屏, 300x300 居中) */
    st7305_draw_bitmap_1bit(lcd, (UI_SCREEN_W - QR_W) / 2,
                            (UI_SCREEN_H - QR_H) / 2, QR_W, QR_H, sponsor_icon_qr_300);
    return true;
}

static bool spr_key(ui_ctx_t *ctx, os_dlg_stack_t *d, os_action_t a, void *ud) {
    (void)d; (void)ud;
    if (a == OS_ACTION_BACK) {
        os_statusbar_show(true);     /* 恢复设置页状态栏 */
        os_dialog_pop(ctx);
    } else if (a == OS_ACTION_CONFIRM) {
        sponsor_tap(ctx);            /* 实体/手柄确认键也计入 5 连点 */
    }
    return true;                     /* 整层模态: 其他键不落到设置菜单 */
}

static bool spr_touch(ui_ctx_t *ctx, os_dlg_stack_t *d, int x, int y, void *ud) {
    (void)d; (void)x; (void)y; (void)ud;
    sponsor_tap(ctx);
    return true;
}

void sponsor_qr_open(ui_ctx_t *ctx) {
    if (!ctx) return;
    os_statusbar_show(false);        /* 二维码满屏: 不让状态栏盖住定位图案 */
    os_dlg_stack_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    dlg.count = 0;                   /* 自定义整层: 无列表/无按钮 */
    dlg.no_footer = true;
    dlg.touch_full = true;           /* 全屏触摸: 不受弹窗框裁剪 */
    dlg.on_render = spr_render;
    dlg.on_key = spr_key;
    dlg.on_touch = spr_touch;
    os_dialog_push(ctx, &dlg);
}

/* V1.1.1 彩蛋: 收款码页连点 5 下 → 切换"显示隐藏应用" (四个引擎 + 应用管理) */
static void sponsor_tap(ui_ctx_t *ctx) {
    static int s_taps = 0;
    static uint32_t s_last_ms = 0;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (s_last_ms && (int32_t)(now - s_last_ms) > 3000) s_taps = 0;   /* 3s 无连点清零 */
    s_last_ms = now;
    s_taps++;
    if (s_taps >= 5) {
        s_taps = 0;
        os_app_toggle_hidden_visible();
        ESP_LOGI(TAG, "5连点 → 隐藏应用: %s", os_app_hidden_visible() ? "显示" : "隐藏");
        os_dialog_toast(ctx, os_app_hidden_visible()
                        ? "\xe5\xb7\xb2\xe6\x98\xbe\xe7\xa4\xba\xe9\x9a\x90\xe8\x97\x8f\xe6\xa8\xa1\xe5\x9d\x97" /* 已显示隐藏模块 */
                        : "\xe5\xb7\xb2\xe9\x9a\x90\xe8\x97\x8f\xe5\xaf\xb9\xe5\xba\x94\xe6\xa8\xa1\xe5\x9d\x97"); /* 已隐藏对应模块 */
    }
}
