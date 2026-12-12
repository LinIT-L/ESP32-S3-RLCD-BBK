#ifndef VIRTUAL_KEYS_H
#define VIRTUAL_KEYS_H

#include "st7305.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* === 游戏内屏幕虚拟按键 (V1.0.68) ===
 * 与 WiFi 网页手柄同款布局: 左侧方向键 + 右侧 A/B + 底部 Select/Start.
 * 游戏设置里可开关; 开启后游戏画面底部叠加半透明风格按键 (1bit 反色 LCD 无真透明,
 * 用白色底 + 黑色描边表达, 按下反色), 手指按住屏幕按键即产生对应 joypad 输入.
 *
 * joypad 掩码 (低电平有效, 与 GB/web 手柄一致):
 *   bit0=A  bit1=B  bit2=Select  bit3=Start
 *   bit4=右 bit5=左 bit6=上      bit7=下
 * 0xFF = 全部松开; 某位清 0 = 对应键按下. */

/* 布局模式: 标准 (方向键+A/B+SEL/STA) 或 暴龙机 (左1+右2 圆形按键) */
typedef enum {
    VK_LAYOUT_STANDARD = 0,   /* 标准游戏手柄布局 */
    VK_LAYOUT_VPET     = 1,   /* 暴龙机3键: 左A 右上B 右下C(Start) */
} vk_layout_t;

/* 开关 (菜单进入/退出游戏时设置) */
void virtual_keys_set_enabled(bool en);
bool virtual_keys_is_enabled(void);

/* 壁纸/展示模式: 强制隐藏虚拟按键 (即使引擎内部再开启, 只要为真即不显示) */
void virtual_keys_set_force_hidden(bool fh);

/* 设置布局模式 (游戏启动时调用, 默认 STANDARD) */
void virtual_keys_set_layout(vk_layout_t layout);

/* ★ 2026-11-30: 虚拟手柄跟随游戏画面旋转 (J2ME 的画面旋转用)。
 *   rot = 0/1/2/3 对应 0/90/180/270 度顺时针; 传 0 恢复横屏原布局。
 *   整套布局绕屏幕中心刚体旋转, 方向箭头朝向一起转, A/B 斜向关系保持不变;
 *   90/270 度自动缩放 0.75 以免转出屏幕。命中检测与绘制共用同一变换, 点哪是哪。 */
void virtual_keys_set_rotation(int rot);

/* 供同页其他叠加控件复用同一套旋转变换 (如 J2ME 的数字键盘):
 *   正向 = 基础横屏坐标(400x300) -> 物理坐标; 逆向 = 物理 -> 基础。
 * 绘制用正向、命中用逆向, 才能保证"画在哪就点哪"。rot=0 时为恒等。 */
void virtual_keys_map_point(int bx, int by, int *ox, int *oy);
void virtual_keys_unmap_point(int ox, int oy, int *bx, int *by);

/* 引擎定制: 隐藏 Select/Start 两个虚拟键, 默认 false.
 * ★ 2026-11-29: 步步高不再用它 —— 那两颗键在 BBK 上是系统的「上翻/下翻」翻页键,
 *   只换标签 (virtual_keys_set_pill_labels), 不隐藏。 */
void virtual_keys_set_hide_selsta(bool h);

/* 引擎定制: 底部两颗药丸键的显示文字 (传 NULL 恢复默认 "SEL"/"STA").
 * 步步高把它们当系统「上翻/下翻」键用, 显示 "PgUp"/"PgDn" 便于识别。
 * ⚠ 引擎退出时请复位 (传 NULL), 否则标签会带到下一个引擎。 */
void virtual_keys_set_pill_labels(const char *sel, const char *sta);

/* 每帧调用: 传入当前触摸 (屏幕坐标 400x300, down=false 表示无手指),
 * 更新按键状态并返回 joypad 掩码. 不读触摸芯片, 只用输入层缓存的坐标. */
uint8_t virtual_keys_poll(int touch_x, int touch_y, bool touch_down);

/* V1.0.xx: 多点触控版 — 第一指控方向/摇杆, 第二指只控按键(A/B/SEL/STA).
 * 两指可同时按下与虚拟按键做 hit-test. */
uint8_t virtual_keys_poll_multi(int x0, int y0, bool d0, int x1, int y1, bool d1);

/* 读取最近一次 poll 的 joypad 掩码 (不重新 hit-test) */
uint8_t virtual_keys_get_joypad(void);

/* 在 fb 上叠加绘制虚拟按键 (调用前 fb 已含游戏帧, 调用后需 st7305_flush) */
void virtual_keys_draw(st7305_handle_t *lcd);

#ifdef __cplusplus
}
#endif

#endif /* VIRTUAL_KEYS_H */
