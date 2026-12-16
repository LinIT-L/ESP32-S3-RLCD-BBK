/* wp_power.c — 休眠配置缓存 + 省电模式 + USB/活动门禁 + 电源档切换 */
#include "wallpapers.h"
#include "wp_internal.h"

#include <string.h>
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "nv.h"
#include "board_pins.h"
#include "input.h"
#include "wifi_manager.h"
#include "driver/usb_serial_jtag.h"
#include "usb_hid.h"
#include "audio_player.h"
#include "net_client.h"
#include "bt_manager.h"
#include "web_files.h"
#include "sd_scan.h"

#define WP_TAG "WPSS"

#define WP_ECO_SS_DELAY_MS 60000u
#define WP_ECO_IDLE_MS     180000u
#define WP_ECO_NS          "os_settings"
#define WP_USB_HOLD_NS     "os_settings"
#define WP_USB_HOLD_KEY    "usbhold"
#define WP_LS_AUTO  (-1)
#define WP_LS_OFF   0
#define WP_LS_ON    1
#define WP_USB_GONE_CONFIRM 8

/* ---- 配置缓存（PSRAM 栈任务不得读 NVS） ---- */
static bool     s_cfg_ok = false;
static int      s_touch_wake = -1;
static int      s_eco_on = -1;
static uint32_t s_delay_cfg_ms = WP_ECO_SS_DELAY_MS;
static uint32_t s_delay_diag_ms = 0;
static volatile bool s_delay_diag = false;
static uint32_t s_run_ms = 3u * 60000u;

/* ---- 电源状态 ---- */
static int      s_ls_mode = WP_LS_AUTO;
static int      s_ls_eff = -1;
static int      s_usb_conn = -1;
static int      s_usb_gone_n = 0;
static int      s_pm_mode = -1;
static int      s_pm_ls = -1;
static bool     s_usb_suppress_prev = false;
static int      s_usb_hold = -1;

static volatile bool s_idle_hold = false;
static volatile uint32_t s_idle_hold_off_ms = 0;
static volatile uint32_t s_media_hold_ms = 0;

static const int k_shut_mins[] = { 1, 3, 5, 10, 20, 30, 60, 120, 180, 360, 720 };
#define K_SHUT_N (int)(sizeof(k_shut_mins) / sizeof(k_shut_mins[0]))

int wp_shut_mins_norm(int mins)
{
    if (mins <= 0) return 0;
    int best = k_shut_mins[0];
    for (int i = 0; i < K_SHUT_N; i++) {
        if (k_shut_mins[i] <= mins) best = k_shut_mins[i];
        else break;
    }
    return best;
}

void wp_cfg_prime(void)
{
    s_run_ms          = 3u * 60000u;
    s_delay_cfg_ms    = WP_ECO_SS_DELAY_MS;
    s_touch_wake      = 0;
    s_eco_on          = 1;
    nvs_handle_t h;
    if (nv_open("os_wp", NVS_READONLY, &h) == ESP_OK) {
        int32_t t = 0;
        if (nv_get_i32(h, "wp_shut", &t) != ESP_OK &&
            nv_get_i32(h, "wp_run",  &t) != ESP_OK) t = 3;
        int mins = wp_shut_mins_norm((int)t);
        s_run_ms = (mins <= 0) ? UINT32_MAX : ((uint32_t)mins * 60000UL);
        if (nv_get_i32(h, "min", &t) == ESP_OK)
            s_delay_cfg_ms = ((int)t <= 0) ? UINT32_MAX : ((uint32_t)(int)t * 60000UL);
        if (nv_get_i32(h, "wp_touch", &t) == ESP_OK) s_touch_wake = (int)t;
        nv_close(h);
    }
    nvs_handle_t he;
    if (nv_open(WP_ECO_NS, NVS_READONLY, &he) == ESP_OK) {
        uint8_t ev = 1;
        if (nv_get_u8(he, "eco", &ev) == ESP_OK) s_eco_on = (ev != 0) ? 1 : 0;
        nv_close(he);
    }
    s_cfg_ok = true;
    ESP_LOGI(WP_TAG, "省电参数: 省电模式=%s, 壁纸时间=%d分(-1=不自动), 关机时间=%d分(-1=不关机), 触摸唤醒=%d",
             (s_eco_on ? "开" : "关"),
             (s_delay_cfg_ms == UINT32_MAX) ? -1 : (int)(s_delay_cfg_ms / 60000),
             (s_run_ms == UINT32_MAX) ? -1 : (int)(s_run_ms / 60000),
             s_touch_wake);
}

uint32_t wp_cfg_delay_ms(void)
{
    return s_delay_diag ? s_delay_diag_ms : s_delay_cfg_ms;
}

uint32_t wp_cfg_run_ms(void)
{
    if (!s_cfg_ok) wp_cfg_prime();
    return s_run_ms;
}

void wp_screensaver_set_delay_ms(uint32_t ms) { s_delay_diag_ms = ms; s_delay_diag = true; }
void wp_screensaver_set_shutdown_ms(uint32_t ms) { s_run_ms = (ms > 0) ? ms : UINT32_MAX; }
void wp_screensaver_set_run_ms(uint32_t ms) { s_run_ms = ms; }

void wp_screensaver_reload(void)
{
    s_delay_diag = false;
    wp_cfg_prime();
}

bool wp_screensaver_touch_wake_enabled(void)
{
    if (s_touch_wake < 0) {
        int v = 0;
        nvs_handle_t h;
        if (nv_open("os_wp", NVS_READONLY, &h) == ESP_OK) {
            int32_t t = 0;
            if (nv_get_i32(h, "wp_touch", &t) == ESP_OK) v = (int)t;
            nv_close(h);
        }
        s_touch_wake = v;
    }
    return s_touch_wake != 0;
}

void wp_screensaver_set_touch_wake(bool en)
{
    s_touch_wake = en ? 1 : 0;
    nvs_handle_t h;
    if (nv_open("os_wp", NVS_READWRITE, &h) == ESP_OK) {
        nv_set_i32(h, "wp_touch", s_touch_wake);
        nv_commit(h);
        nv_close(h);
    }
}

bool wp_eco_enabled(void)
{
    if (s_eco_on < 0) return true;
    return s_eco_on != 0;
}

void wp_eco_set_enabled(bool on)
{
    s_eco_on = on ? 1 : 0;
    nvs_handle_t h;
    if (nv_open(WP_ECO_NS, NVS_READWRITE, &h) == ESP_OK) {
        nv_set_u8(h, "eco", (uint8_t)(on ? 1 : 0));
        nv_commit(h);
        nv_close(h);
    }
    if (!on) wp_screensaver_clear_shutdown();
    if (on) {
        nvs_handle_t hw;
        if (nv_open("os_wp", NVS_READWRITE, &hw) == ESP_OK) {
            nv_set_i32(hw, "min", 1);
            nv_set_i32(hw, "wp_shut", 3);
            nv_commit(hw);
            nv_close(hw);
        }
    }
    wp_screensaver_reload();
    ESP_LOGI(WP_TAG, "省电模式: %s", on ? "开 (1分钟进壁纸/3分钟关机/闲置关无线电)" : "关");
}

/* ---- 频率/浅睡 ---- */
static void wp_pm_apply(int max_mhz, int min_mhz, bool ls_allow)
{
    esp_pm_config_t pm = { .max_freq_mhz = max_mhz, .min_freq_mhz = min_mhz,
                           .light_sleep_enable = ls_allow };
    esp_err_t e = esp_pm_configure(&pm);
    if (e != ESP_OK) ESP_LOGW(WP_TAG, "esp_pm_configure 失败: %s", esp_err_to_name(e));
}

void wallpapers_set_light_sleep(int mode)
{
    s_ls_mode = (mode < 0) ? WP_LS_AUTO : (mode ? WP_LS_ON : WP_LS_OFF);
    s_ls_eff  = -1;
    ESP_LOGI(WP_TAG, "浅睡模式: %s",
             s_ls_mode == WP_LS_AUTO ? "按USB自动" : (s_ls_mode ? "强制开" : "强制关"));
}

int wallpapers_light_sleep_mode(void) { return s_ls_mode; }
int wallpapers_light_sleep_effective(void) { return s_ls_eff; }
int wallpapers_usb_connected(void) { return s_usb_conn; }
int wallpapers_usb_mode_active(void) { return usb_hid_mode_owns_phy() ? 1 : 0; }

/* ---- USB 判定 ---- */
bool wp_usb_hold_enabled(void)
{
    if (s_usb_hold < 0) {
        const board_pins_t *bp = board_pins_get();
        s_usb_hold = (bp && bp->chrg >= 0) ? 1 : 0;
    }
    return s_usb_hold != 0;
}

void wp_usb_hold_set_enabled(bool on)
{
    s_usb_hold = on ? 1 : 0;
    nvs_handle_t h;
    if (nv_open(WP_USB_HOLD_NS, NVS_READWRITE, &h) == ESP_OK) {
        nv_set_u8(h, WP_USB_HOLD_KEY, (uint8_t)(on ? 1 : 0));
        nv_commit(h);
        nv_close(h);
    }
}

bool wp_power_usb_present(void)
{
    if (!wp_usb_hold_enabled()) return false;
    if (usb_hid_mode_owns_phy()) return true;
    return usb_serial_jtag_is_connected();
}

static bool wp_usb_link_active(void)
{
    return usb_hid_mode_owns_phy() || usb_serial_jtag_is_connected();
}

/* ---- 活动门禁 ---- */
static bool wp_media_busy(void)
{
    if (audio_player_get_state() == AUDIO_STATE_PLAYING) return true;
    if (audio_player_rec_active()) return true;
    return false;
}

static bool wp_resource_busy(void)
{
    if (usb_hid_mode_owns_phy()) return true;
    if (web_files_active())      return true;
    if (sd_format_is_running())  return true;
    return false;
}

bool wp_activity_busy(void)
{
    if (wp_resource_busy())    return true;
    if (wp_media_busy())       return true;
    if (input_game_key_held()) return true;
    if (netc_busy())           return true;
    if (s_idle_hold)           return true;
    return false;
}

bool wp_shutdown_busy(void)
{
    if (wp_activity_busy())   return true;
    if (input_is_game_mode()) return true;
    return false;
}

void wp_idle_hold(bool on)
{
    if (s_idle_hold == on) return;
    s_idle_hold = on;
    if (!on) s_idle_hold_off_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    ESP_LOGD(WP_TAG, "空闲占位 %s", on ? "开(不息屏)" : "关(恢复计时)");
}

uint32_t wp_power_idle_origin(uint32_t now)
{
    uint32_t last_in = input_last_any_ms();
    if (wp_media_busy()) s_media_hold_ms = now;
    if (s_media_hold_ms && (int32_t)(s_media_hold_ms - last_in) > 0)
        last_in = s_media_hold_ms;
    if (s_idle_hold_off_ms && (int32_t)(s_idle_hold_off_ms - last_in) > 0)
        last_in = s_idle_hold_off_ms;
    return last_in;
}

/* ---- 屏保/桌面电源档 ---- */
void wp_power_screensaver_pm_tick(void)
{
    int want = 0;
    int ls_want = 0;
    if (want != s_pm_mode || ls_want != s_pm_ls) {
        s_pm_mode = want;
        s_pm_ls   = ls_want;
        s_ls_eff  = ls_want;
        wp_pm_apply(80, 80, ls_want);
        ESP_LOGI(WP_TAG, "屏保省电档: 80MHz + %s (动态 62ms/帧 = 16fps)",
                 ls_want ? "浅睡" : "USB 在位数/保 USB 不浅睡");
    }
}

void wp_power_screensaver_pm_invalidate(void)
{
    s_pm_mode = -1;
    s_pm_ls   = -1;
}

/* ---- WiFi 恢复（屏保/省电关闭后） ---- */
static volatile bool s_ss_wifi_off = false;
static volatile bool s_wifi_restoring = false;
static uint32_t s_wifi_restore_last_ms = 0;
static uint32_t s_eco_tick_ms = 0;
static uint32_t s_eco_wifi_idle = 0;
static uint32_t s_eco_bt_idle = 0;
static uint32_t s_eco_boot_ms = 0;
static uint32_t s_eco_wifi_closed_ms = 0;

static bool wp_wifi_wants_restore(void)
{
    uint32_t last_in = input_last_any_ms();
    return last_in != 0 && (int32_t)(last_in - s_eco_wifi_closed_ms) > 0;
}

static void wifi_restore_task(void *arg)
{
    (void)arg;
    if (!wifi_manager_enable()) {
        s_ss_wifi_off  = true;
        s_wifi_restoring = false;
        ESP_LOGE(WP_TAG, "解锁: WiFi 恢复失败 ⇒ 保留标志, 5 秒后重试");
        vTaskDelete(NULL);
        return;
    }
    if (os_screensaver_active()) {
        s_ss_wifi_off    = true;
        wifi_manager_disable();
        s_wifi_restoring = false;
        ESP_LOGW(WP_TAG, "解锁期间又进屏保 ⇒ WiFi 重新关闭, 待下次退出再恢复");
    } else {
        s_ss_wifi_off    = false;
        s_wifi_restoring = false;
        ESP_LOGI(WP_TAG, "解锁: WiFi 已恢复");
    }
    vTaskDelete(NULL);
}

void wp_power_eco_tick(uint32_t now)
{
    if (s_eco_tick_ms != 0 && (uint32_t)(now - s_eco_tick_ms) < 1000u) return;
    s_eco_tick_ms = now;
    if (s_eco_boot_ms == 0) s_eco_boot_ms = now;

    if (!wp_eco_enabled()) {
        s_eco_wifi_idle = 0;
        s_eco_bt_idle   = 0;
        return;
    }

    const uint32_t last_in = input_last_any_ms();
    const uint32_t ref     = last_in ? last_in : s_eco_boot_ms;
    const bool busy = wp_activity_busy();
    if (busy) {
        s_eco_wifi_idle = 0;
        s_eco_bt_idle   = 0;
    }
    const bool sys_idle = !busy && ((uint32_t)(now - ref) >= WP_ECO_IDLE_MS);

    if (!wifi_manager_is_enabled() || wifi_manager_is_busy() || s_ss_wifi_off) {
        s_eco_wifi_idle = 0;
    } else if (s_eco_wifi_idle == 0) {
        s_eco_wifi_idle = now;
    } else if (sys_idle && (uint32_t)(now - s_eco_wifi_idle) >= WP_ECO_IDLE_MS) {
        s_eco_wifi_idle = 0;
        s_ss_wifi_off = true;
        s_eco_wifi_closed_ms = now;
        wifi_manager_disable();
        ESP_LOGI(WP_TAG, "省电模式: Wi-Fi 闲置 ≥%u 秒且无网络任务 ⇒ 关射频 (下次操作自动恢复)",
                 (unsigned)(WP_ECO_IDLE_MS / 1000));
    }

    if (!bt_manager_is_enabled() || bt_manager_is_busy()) {
        s_eco_bt_idle = 0;
    } else if (s_eco_bt_idle == 0) {
        s_eco_bt_idle = now;
    } else if (sys_idle && (uint32_t)(now - s_eco_bt_idle) >= WP_ECO_IDLE_MS) {
        s_eco_bt_idle = 0;
        if (bt_manager_release_async()) {
            ESP_LOGI(WP_TAG, "省电模式: 蓝牙闲置 ≥%u 秒且无连接/扫描/回连 ⇒ 深拆栈还内存",
                     (unsigned)(WP_ECO_IDLE_MS / 1000));
        }
    }
}

void wp_power_desktop_tick(uint32_t now)
{
    bool usb = wp_power_usb_present();
    if (usb != s_usb_suppress_prev) {
        s_usb_suppress_prev = usb;
        ESP_LOGD(WP_TAG, "USB 主机%s → %s", usb ? "已连接" : "已断开",
                 usb ? "暂停自动关机(仍会息屏)" : "恢复自动关机");
    }
    int usb_now = usb ? 1 : 0;

    int ls_now;
    if (s_ls_mode == WP_LS_OFF)      ls_now = 0;
    else if (s_ls_mode == WP_LS_ON)  ls_now = 1;
    else {
        if (wp_usb_link_active()) s_usb_gone_n = 0;
        else if (s_usb_gone_n < WP_USB_GONE_CONFIRM) s_usb_gone_n++;
        ls_now = 0;   /* 自动浅睡在电池场景仍会 panic，暂禁用 */
        (void)s_usb_gone_n;
    }
    if (esp_timer_get_time() < 60LL * 1000 * 1000) ls_now = 0;
    if (usb_hid_mode_owns_phy()) {
        ls_now = 0;
        s_usb_gone_n = 0;
    }
    if (s_pm_mode != 1 || ls_now != s_ls_eff || usb_now != s_usb_conn) {
        s_pm_mode = 1;
        s_ls_eff  = ls_now;
        s_usb_conn = usb_now;
        wp_pm_apply(240, 80, ls_now);
        ESP_LOGI(WP_TAG, "桌面档: 240/80MHz + %s (usb=%d ls_mode=%d)",
                 ls_now ? "浅睡" : "不浅睡", usb_now, s_ls_mode);
    }

    if (s_ss_wifi_off && !s_wifi_restoring && wp_wifi_wants_restore()) {
        bool due = (s_wifi_restore_last_ms == 0) ||
                   ((uint32_t)(now - s_wifi_restore_last_ms) >= 5000u);
        if (due) {
            s_wifi_restore_last_ms = now;
            s_wifi_restoring = true;
            if (xTaskCreate(wifi_restore_task, "wifi_rest", 4096, NULL, 2, NULL) != pdPASS) {
                s_wifi_restoring = false;
                ESP_LOGE(WP_TAG, "wifi_rest 任务创建失败 ⇒ WiFi 未恢复, 5 秒后重试");
            }
        }
    }
}

/* ---- 诊断日志（超时被挡时由监督任务调用） ---- */
void wp_power_log_blocked(uint32_t idle_ms, uint32_t delay_ms, uint32_t shut_ms)
{
    static uint32_t s_blk_log_ms = 0;
    uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if ((uint32_t)(now - s_blk_log_ms) < 60000u) return;
    s_blk_log_ms = now;
    ESP_LOGW(WP_TAG, "休眠被抑制: idle=%us delay=%um shut=%um usb=%d web=%d fmt=%d "
             "media=%d game=%d netc=%d hold=%d",
             (unsigned)(idle_ms / 1000u),
             (delay_ms == UINT32_MAX) ? 0u : (unsigned)(delay_ms / 60000u),
             (shut_ms == UINT32_MAX) ? 0u : (unsigned)(shut_ms / 60000u),
             wp_power_usb_present(), web_files_active(), sd_format_is_running(),
             wp_media_busy(), input_game_key_held(), netc_busy(), s_idle_hold);
}

void wp_power_log_shutdown_blocked(uint32_t el_ms, uint32_t run_ms)
{
    static uint32_t s_shut_diag_ms = 0;
    uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (run_ms == UINT32_MAX || wp_power_usb_present() || el_ms < run_ms) return;
    if ((uint32_t)(now - s_shut_diag_ms) < 5000u) return;
    s_shut_diag_ms = now;
    ESP_LOGW(WP_TAG, "自动关机被抑制: game=%d media=%d netc=%d hold=%d usbmode=%d fmt=%d web=%d "
             "(屏保已 %us / 档位 %us)",
             input_is_game_mode(), wp_media_busy(), netc_busy(), s_idle_hold,
             usb_hid_mode_owns_phy(), sd_format_is_running(), web_files_active(),
             (unsigned)(el_ms / 1000u), (unsigned)(run_ms / 1000u));
}
