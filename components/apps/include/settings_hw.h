/**
 * settings_hw.h — 设置页「电池信息」（2026-12-13 抽出，实现见 settings_hw.c）
 *
 * 硬件自检/配置的入口仍在 pages/settings_menu.h（settings_menu_open_hw_selfcheck），
 * 因为 WiFi 菜单也要复用；本头只导出电池波形窗。
 */
#ifndef SETTINGS_HW_H
#define SETTINGS_HW_H

#include "os.h"

#ifdef __cplusplus
extern "C" {
#endif

void settings_hw_open_battery(ui_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* SETTINGS_HW_H */
