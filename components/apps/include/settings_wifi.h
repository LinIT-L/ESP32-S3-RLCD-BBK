/**
 * settings_wifi.h — 设置页「系统与连接」/ 全局「连接WiFi」流程入口（2026-12-13 抽出）
 *
 * 实现见 apps/settings_wifi.c。任何页面需要连 WiFi 都走这里，不要自己扫描/输密码：
 *   settings_wifi_connect_open(ctx)       打开扫描→选网→输密码→后台连接 全流程
 *   settings_wifi_connect_open_reuse(ctx) 同上，但原位复用当前弹窗层（不闪下层页面）
 *   settings_wifi_conn_poll(ctx)          连接结果全局轮询（设置页把它注册成 service tick）
 *   settings_wifi_open_dlg(ctx, sel)      设置页主菜单「系统与连接」弹窗
 *
 * 约定：内部会按需 os_hw_request(OS_HW_WIFI)；"是我们开的且最终未连上"才释放。
 */
#ifndef SETTINGS_WIFI_H
#define SETTINGS_WIFI_H

#include "os.h"

#ifdef __cplusplus
extern "C" {
#endif

void settings_wifi_open_dlg(ui_ctx_t *ctx, int sel);
void settings_wifi_connect_open(ui_ctx_t *ctx);
void settings_wifi_connect_open_reuse(ui_ctx_t *ctx);
void settings_wifi_conn_poll(ui_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* SETTINGS_WIFI_H */
