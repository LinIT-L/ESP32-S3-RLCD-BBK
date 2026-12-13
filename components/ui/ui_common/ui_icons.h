/**
 * ui_icons.h — 跨组件共用的 1bpp 图标与位图绘制原语
 *
 * 由来：音量图标原本在 apps/pages/mp3_icons.h 与 os/services/svc_quickbar.c 各存一份
 * （quickbar 注释里自己写明"复制了一份"）。2026-12-13 收敛到 ui_common：
 *   apps(MP3 页) 与 os(快捷栏) 都 REQUIRES ui_common，一处定义、两处引用。
 *
 * 约定：位图按行打包，**MSB 在左**，1 = 画点；宽高任意，行按字节对齐。
 */
#ifndef UI_ICONS_H
#define UI_ICONS_H

#include <stdbool.h>
#include <stdint.h>
#include "st7305.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 音量图标 32×32（快捷栏 / MP3 播放器共用） */
#define UI_ICON_VOL_32_W 32
#define UI_ICON_VOL_32_H 32
extern const uint8_t ui_icon_vol_32[128];

/* 把 1bpp 位图画到 (x,y)。flip_x = 水平镜像（MP3「下一首」图标用）。 */
void ui_blit_1bpp(st7305_handle_t *lcd, int x, int y, int w, int h,
                  const uint8_t *bits, bool flip_x, st7305_color_t c);

#ifdef __cplusplus
}
#endif

#endif /* UI_ICONS_H */
