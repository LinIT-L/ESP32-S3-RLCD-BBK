/* wallpapers 内部接口: wallpapers.c(渲染/屏保状态机) ⇄ wp_power.c(配置/电源/省电) */
#ifndef WP_INTERNAL_H
#define WP_INTERNAL_H

#include "wallpapers.h"
#include <stdbool.h>
#include <stdint.h>

/* 配置缓存 (NVS, 仅内部 RAM 栈可调用 prime/reload) */
void wp_cfg_prime(void);
uint32_t wp_cfg_delay_ms(void);
uint32_t wp_cfg_run_ms(void);

/* 电源/活动门禁 */
bool wp_power_usb_present(void);
bool wp_activity_busy(void);
bool wp_shutdown_busy(void);
uint32_t wp_power_idle_origin(uint32_t now);
void wp_power_desktop_tick(uint32_t now);
void wp_power_screensaver_pm_tick(void);
void wp_power_screensaver_pm_invalidate(void);
void wp_power_eco_tick(uint32_t now);
void wp_power_log_blocked(uint32_t idle_ms, uint32_t delay_ms, uint32_t shut_ms);
void wp_power_log_shutdown_blocked(uint32_t el_ms, uint32_t run_ms);

/* wallpapers.c 提供给 wp_power.c */
void wp_screensaver_clear_shutdown(void);

#endif
