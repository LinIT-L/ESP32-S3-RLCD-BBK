/* wallpapers.c — 壁纸注册/渲染 + 屏保状态机 + 独立空闲监督任务（配置/电源见 wp_power.c） */
#include "wallpapers.h"
#include "wp_internal.h"

#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ui_common.h"
#include "board_rlcd.h"
#include "input.h"
#include "nv.h"
#include "power_stat.h"

#define WP_TAG "WPSS"

/* ==== 壁纸模块注册表 ==== */
#define WP_MAX_MODULES 8
static wp_module_t s_modules[WP_MAX_MODULES];
static int s_module_count = 0;

void wp_stars_register_module(void);
void wp_lifeguide_register_module(void);

void wp_register_module(const wp_module_t *m)
{
    if (s_module_count >= WP_MAX_MODULES) return;
    s_modules[s_module_count++] = *m;
}

const wp_module_t *wp_get_module(int id)
{
    for (int i = 0; i < s_module_count; i++)
        if (s_modules[i].id == id) return &s_modules[i];
    return NULL;
}

const char *wp_prog_name(int id)
{
    const wp_module_t *m = wp_get_module(id);
    return m ? m->name : "";
}

int wp_program_render(st7305_handle_t *lcd, int prog, uint32_t now_ms)
{
    const wp_module_t *m = wp_get_module(prog);
    if (m && m->render) return m->render(lcd, now_ms);
    return 0;
}

/* ==== 屏保状态机 ==== */
#define SS_WAKE_GUARD_MS 600
#define SS_SUPER_STACK   4096   /* words, PSRAM 栈 (16KB) */

EXT_RAM_BSS_ATTR static StackType_t s_ss_stack[SS_SUPER_STACK];
static StaticTask_t s_ss_tcb;
static TaskHandle_t s_ss_task_h = NULL;

static volatile bool s_ss_active = false;
static st7305_handle_t *s_ss_lcd = NULL;
static volatile bool s_ss_manual = false;
static volatile uint32_t s_ss_enter_ms = 0;
static volatile bool s_ss_shutdown = false;
static uint32_t s_ss_wake_ms = 0;
static int s_ss_prog = WP_PROG_STARS;

bool os_screensaver_active(void) { return s_ss_active; }

void wp_screensaver_clear_shutdown(void) { s_ss_shutdown = false; }

bool wp_screensaver_shutdown_requested(void) { return s_ss_shutdown; }

void os_screensaver_reset(void)
{
    if (s_ss_active) {
        s_ss_wake_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        ESP_LOGI(WP_TAG, "屏保退出 (输入唤醒)");
    }
    s_ss_active = false;
    s_ss_manual = false;
    s_ss_shutdown = false;
    input_mark_activity();
    board_rlcd_screensaver_set(false);
    st7305_set_flush_blocked(false);
    input_set_touch_blocked(false);
    input_set_touch_alive(true);
}

void os_screensaver_force_enter(void)
{
    uint32_t nowg = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (s_ss_wake_ms != 0 && (int32_t)(nowg - s_ss_wake_ms) < (int32_t)SS_WAKE_GUARD_MS) {
        ESP_LOGI(WP_TAG, "唤醒保护窗口内(%ums), 忽略进入屏保请求", (unsigned)(nowg - s_ss_wake_ms));
        return;
    }

    /* 显示栈回系统方向（全局倒置开启时保持 180°） */
    input_set_screen_rotation(ui_screen_invert_restore(s_ss_lcd));

    s_ss_active = true;
    s_ss_manual = true;
    s_ss_enter_ms = nowg;
    s_ss_shutdown = false;
    board_rlcd_screensaver_set(true);
    st7305_set_flush_blocked(true);
    input_set_touch_blocked(!wp_screensaver_touch_wake_enabled());
    input_set_touch_alive(false);
    ESP_LOGI(WP_TAG, "锁屏键点按: 进入壁纸屏保 (触摸唤醒%s)",
             wp_screensaver_touch_wake_enabled() ? "开" : "关");
}

void wp_set_program(int prog)
{
    s_ss_prog = wp_get_module(prog) ? prog : WP_PROG_STARS;
    wp_power_screensaver_pm_invalidate();
    ESP_LOGI(WP_TAG, "屏保壁纸切换为: %s (id=%d)", wp_prog_name(s_ss_prog), s_ss_prog);
}

/* ==== 独立空闲监督任务 ==== */
static void ss_supervisor_task(void *arg)
{
    (void)arg;
    ESP_LOGD(WP_TAG, "开机: reset_reason=%d", (int)esp_reset_reason());
    while (1) {
        uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        power_stat_tick();
        wp_power_eco_tick(now);

        if (os_screensaver_active()) {
            if (input_last_any_ms() > s_ss_enter_ms) {
                os_screensaver_reset();
                vTaskDelay(pdMS_TO_TICKS(52));
                continue;
            }

            uint32_t run_ms = wp_cfg_run_ms();
            uint32_t el = (uint32_t)(now - s_ss_enter_ms);
            wp_power_log_shutdown_blocked(el, run_ms);
            if (wp_shutdown_busy()) s_ss_enter_ms = now;
            if (!wp_power_usb_present() && !wp_shutdown_busy() &&
                now - s_ss_enter_ms >= wp_cfg_run_ms()) {
                s_ss_shutdown = true;
                vTaskSuspend(xTaskGetCurrentTaskHandle());
                continue;
            }

            const wp_module_t *mod = wp_get_module(s_ss_prog);
            const uint32_t idle_ms = mod ? mod->idle_ms : 0;
            int drew = 0;
            if (s_ss_lcd) {
                uint32_t t = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
                drew = wp_program_render(s_ss_lcd, s_ss_prog, t);
                if (drew) st7305_flush_override(s_ss_lcd);
            }
            wp_power_screensaver_pm_tick();
            uint32_t dly = (idle_ms > 0) ? idle_ms : (drew ? 62u : 1000u);
            vTaskDelay(pdMS_TO_TICKS(dly));
        } else {
            wp_power_desktop_tick(now);
            wp_lifeguide_reap();

            uint32_t last_in = wp_power_idle_origin(now);
            uint32_t delay_ms = wp_cfg_delay_ms();
            uint32_t shut_ms  = wp_cfg_run_ms();
            bool busy = wp_activity_busy();

            if (last_in != 0 && (delay_ms != UINT32_MAX || shut_ms != UINT32_MAX)) {
                uint32_t lim = (delay_ms != UINT32_MAX) ? delay_ms : shut_ms;
                if (busy && now - last_in >= lim)
                    wp_power_log_blocked(now - last_in, delay_ms, shut_ms);
            }
            if (!busy && last_in != 0) {
                uint32_t idle = now - last_in;
                if (delay_ms != UINT32_MAX && idle >= delay_ms) {
                    ESP_LOGD(WP_TAG, "独立监视: 空闲超时, 强制进入壁纸");
                    os_screensaver_force_enter();
                } else if (delay_ms == UINT32_MAX && shut_ms != UINT32_MAX &&
                           !wp_shutdown_busy() && !wp_power_usb_present() &&
                           idle >= shut_ms) {
                    ESP_LOGI(WP_TAG, "壁纸时间=不进入: 空闲 %us 达关机时间, 直接自动关机",
                             (unsigned)(idle / 1000u));
                    s_ss_shutdown = true;
                    vTaskSuspend(xTaskGetCurrentTaskHandle());
                    continue;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
}

void wp_screensaver_halt(void)
{
    if (s_ss_task_h) vTaskSuspend(s_ss_task_h);
    os_screensaver_reset();
}

void wp_screensaver_supervisor_start(st7305_handle_t *lcd)
{
    s_ss_lcd = lcd;
    wp_cfg_prime();
    wp_stars_register_module();
    wp_lifeguide_register_module();

    int p = WP_PROG_STARS;
    nvs_handle_t h;
    if (nv_open("os_wp", NVS_READONLY, &h) == ESP_OK) {
        int32_t v = WP_PROG_STARS;
        if (nv_get_i32(h, "prog", &v) == ESP_OK) p = (int)v;
        nv_close(h);
    }
    s_ss_prog = wp_get_module(p) ? p : WP_PROG_STARS;
    if (s_ss_prog == WP_PROG_LIFEGUIDE && !wp_lifeguide_preload()) {
        ESP_LOGW(WP_TAG, "人生指南数据预加载失败 ⇒ 本次开机回星空");
        s_ss_prog = WP_PROG_STARS;
    }

    static bool started = false;
    if (started) return;
    started = true;
    xTaskCreateStatic(ss_supervisor_task, "sse", SS_SUPER_STACK, NULL,
                      tskIDLE_PRIORITY + 2, s_ss_stack, &s_ss_tcb);
    s_ss_task_h = (TaskHandle_t)&s_ss_tcb;
    ESP_LOGI(WP_TAG, "屏保独立监视任务已启动 (PSRAM 栈 %u words)", (unsigned)SS_SUPER_STACK);
}
