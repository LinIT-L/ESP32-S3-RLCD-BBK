#ifndef WALLPAPERS_H
#define WALLPAPERS_H

#include "st7305.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WP_PROG_STARS     0     /* 星空(动态) */
#define WP_PROG_LIFEGUIDE 1     /* 人生指南(静态文字) */
#define WP_PROG_COUNT     2

void wp_sleep_wallpaper_draw(st7305_handle_t *lcd);

bool wp_lifeguide_installed(void);
bool wp_lifeguide_preload(void);   /* 仅内部 RAM 栈调用(碰 flash) */
void wp_lifeguide_release(void);
void wp_lifeguide_reap(void);      /* 屏保任务空闲时消费释放 */

typedef int (*wp_render_fn)(st7305_handle_t *lcd, uint32_t now_ms);
typedef struct {
    int id;
    const char *name;
    wp_render_fn render;           /* 返回 1=有新内容需送屏 */
    uint32_t idle_ms;              /* 0=动态; >0=静态轮询间隔 */
} wp_module_t;

void wp_register_module(const wp_module_t *m);
const wp_module_t *wp_get_module(int id);
const char *wp_prog_name(int id);
void wp_set_program(int prog);     /* 仅内部 RAM 栈; 越界回星空 */
int  wp_program_render(st7305_handle_t *lcd, int prog, uint32_t now_ms);

/* 屏保状态机 */
bool os_screensaver_active(void);
void os_screensaver_reset(void);
void os_screensaver_force_enter(void);

/* 配置(NVS)与诊断覆盖; prime/reload 仅内部 RAM 栈调用 */
void wp_screensaver_set_delay_ms(uint32_t ms);
void wp_screensaver_set_shutdown_ms(uint32_t ms);
void wp_screensaver_set_run_ms(uint32_t ms);
void wp_screensaver_reload(void);
bool wp_screensaver_shutdown_requested(void);
bool wp_screensaver_touch_wake_enabled(void);
void wp_screensaver_set_touch_wake(bool en);

/* 省电模式: 打开时写壁纸=1分/关机=3分并启用闲置关无线电 */
bool wp_eco_enabled(void);
void wp_eco_set_enabled(bool on);

/* USB 保活(仅板型 .chrg>=0 启用) */
bool wp_usb_hold_enabled(void);
void wp_usb_hold_set_enabled(bool on);

/* 关机档位归一: 0=不关机; 其余收敛到 1/3/5/10/20/30/60/120/180/360/720 */
int wp_shut_mins_norm(int mins);

void wp_screensaver_supervisor_start(st7305_handle_t *lcd);
void wp_screensaver_halt(void);

/* 桌面档浅睡控制(remcon `lsleep`) */
void wallpapers_set_light_sleep(int mode);
int  wallpapers_light_sleep_mode(void);
int  wallpapers_light_sleep_effective(void);
int  wallpapers_usb_connected(void);
int  wallpapers_usb_mode_active(void);

/* 页面级"别息屏"占位；解除后重新计时 */
void wp_idle_hold(bool on);

#ifdef __cplusplus
}
#endif

#endif
