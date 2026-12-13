/**
 * settings_menu.h — 设置页内部跨文件回调（2026-12-13）
 *
 * settings_wifi.c 拆分出来后，WiFi 菜单需要调用仍留在 page_settings.c 的
 * 「系统信息」「硬件自检」以及只读列表的 no-op 回调。这些不是跨组件 API，
 * 只在本组件内使用，故放在 pages 目录并命名为 settings_menu_*。
 */
#ifndef SETTINGS_MENU_H
#define SETTINGS_MENU_H

#include "os.h"

#ifdef __cplusplus
extern "C" {
#endif

void settings_menu_open_info(ui_ctx_t *ctx);
void settings_menu_open_hw_selfcheck(ui_ctx_t *ctx);
void settings_menu_open_sleepgrp(ui_ctx_t *ctx, int sel);   /* 电源与休眠弹窗（settings_time 滚轮确认后重建） */
void settings_menu_noop(ui_ctx_t *ctx, int result, void *ud);

#ifdef __cplusplus
}
#endif

#endif /* SETTINGS_MENU_H */
