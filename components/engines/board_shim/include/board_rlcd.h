/**
 * @file board_rlcd.h
 * @brief board_rlcd 兼容层 — 适配 gb_emu 到 st7305 驱动
 *
 * 参考项目 (esp32-s3-rlcd-gb-emulator) 的 gb_emu 组件依赖 board_rlcd
 * 组件提供 RLCD 显示接口. 本头文件提供同名接口, 内部转发到 st7305 驱动,
 * 使 gb_emu 源码无需修改即可编译.
 *
 * 使用前需调用 board_shim_set_lcd() 设置 st7305 句柄.
 */
#ifndef BOARD_RLCD_H
#define BOARD_RLCD_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "st7305.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 兼容宏: 映射到 st7305 常量 */
#define BOARD_RLCD_WIDTH       ST7305_WIDTH
#define BOARD_RLCD_HEIGHT      ST7305_HEIGHT
#define BOARD_RLCD_COLOR_BLACK ST7305_COLOR_BLACK
#define BOARD_RLCD_COLOR_WHITE ST7305_COLOR_WHITE

/* 设置 st7305 句柄 (在 main.c 初始化时调用) */
void board_shim_set_lcd(st7305_handle_t *lcd);

/* 返回当前 st7305 句柄 (供修改机共享UI等取实时帧缓冲; 未设置返回 NULL) */
st7305_handle_t *board_shim_get_lcd(void);

/* V1.0.46+: GB/GBC 灰度模式三档 (0=纯黑白, 1=4档点聚, 2=5档点聚) */
void board_shim_set_gb_gray(int mode);

/* ★ 2026-10-30 灰阶算法 (与上面的"灰度模式"正交):
 *   0 = CLUSTER_2X2 (默认, 原实现: 点聚/散点, 黑点位置与屏幕位置无关)
 *   1 = BAYER_4X4  (实验: 4x4 有序 Bayer, 黑点按屏幕绝对坐标分散)
 * 两者填充率相同(dots/4), 只有空间分布不同 ⇒ 整体亮度不变, 可直接 A/B。
 * 切换会重建 GB/GBC/NES 三张表并作废帧指纹(下一次 flush 强制整屏重画)。 */
void board_shim_set_gray_alg(int alg);
int  board_shim_get_gray_alg(void);

/* GB (Peanut-GB) 2x 绘制暂存: board_rlcd_draw_gb_line_2x 画到 s_fb_stage (内部 RAM).
 * 进入 GB 引擎时调用 alloc, 退出时调用 free (须等视频任务停止后). */
esp_err_t board_shim_gb_stage_alloc(void);
void      board_shim_gb_stage_free(void);

/* 返回 GB 暂存指针 (1x 模式 board_rlcd_draw_gb_line_to 用) */
uint8_t  *board_shim_gb_stage_get(void);
/* 提交 GB 暂存到 LCD FB (锁保护), 之后调 board_rlcd_flush_async() */
void      board_shim_gb_stage_commit(void);

/* === board_rlcd 兼容接口 === */
bool     board_rlcd_is_initialized(void);
esp_err_t board_rlcd_clear(uint8_t color);
esp_err_t board_rlcd_flush(void);

/* === 异步刷新 (V1.0.53): 解决 GB/GBC 音频被同步刷屏阻塞 ===
 * 模拟任务每帧画完后 board_rlcd_fb_lock/unlock 保护整帧写入,
 * 然后 board_rlcd_flush_async() 通知独立刷新任务 (core0) 拷贝快照 + SPI 发送.
 * 刷新任务自己按 ~30Hz 节流, 不再占用模拟任务的音频生产时间. */
void      board_rlcd_fb_lock(void);
void      board_rlcd_fb_unlock(void);
esp_err_t board_rlcd_flush_async(void);
void      board_rlcd_video_task_start(void);
void      board_rlcd_video_task_stop(void);
void      board_rlcd_video_task_set_interval_us(uint32_t us);

/* === 屏保独占 LCD (V1.5.x): 屏保激活时冻结游戏刷新, 让壁纸始终画在最上层 ===
 * 所有游戏/引擎的帧最终都经 core0 视频刷新任务 st7305_flush_from 刷屏;
 * active=true 时该任务不再刷游戏帧 → 星空壁纸不再被引擎覆盖.
 * 由壁纸模块在进入/退出屏保时设置. */
void board_rlcd_screensaver_set(bool active);

/* NES: 把模拟任务产出的灰度帧交给视频任务 (core0) 做缩放+刷屏.
 * shade 必须保持有效; 传 NULL 表示 NES 结束, 释放内部暂存. */
void      board_rlcd_set_nes_shade_source(const uint8_t *shade, int w, int h, int mode);   /* mode: 0=点对点, 1=全屏, 2=拉伸 */

/* NES: 返回视频任务持有的内部 RAM 显示缓冲 (2bit 打包, w*h/4 字节),
 * 模拟任务把打包帧拷到这里后通知刷屏. */
uint8_t  *board_rlcd_nes_disp_buffer(void);

/* NES: 模拟任务拷贝完成后调用, 原子切换到新缓冲 (避免核心帧节奏被显示锁阻塞) */
void      board_rlcd_nes_disp_publish(void);

/* GB/GBC: 把 gnuboy 当前 RGB565 双缓冲帧交给视频任务 (core0) 做灰度转换+刷屏.
 * mode: 0=1x点对点, 1=2x全屏, 2=强制拉伸全屏.
 * buf 必须保持有效直到下一帧切换 (双缓冲); 传 NULL 表示结束. */
void      board_rlcd_set_gbc_frame_source(const uint16_t *buf, int w, int h, int mode);

/* GB 模拟器: Peanut-GB 2bit 色阶 (0-3) → 1bit, 2x 缩放绘制一行
 * pixels: 160 字节, 每字节低 2 位为色阶 (0=黑,3=白)
 * width: 通常 160 */
esp_err_t board_rlcd_draw_gb_line_2x(int x, int y, const uint8_t *pixels, int width);

/* V1.0.46: GB 模拟器 1x 点对点绘制 (游戏全屏关闭时用) */
esp_err_t board_rlcd_draw_gb_line(int x, int y, const uint8_t *pixels, int width);

/* GB 1x 点对点绘制到指定 fb (Peanut-GB 用 s_fb_stage 暂存, 避免直接写 s_lcd->fb) */
esp_err_t board_rlcd_draw_gb_line_to(uint8_t *fb, int x, int y,
                                     const uint8_t *pixels, int width);

/* NES 拉伸全屏: 最近邻缩放 2bit 打包帧到整个 400x300 屏幕 (内部 RAM 快速路径) */
esp_err_t board_rlcd_draw_nes_scaled(const uint8_t *shade, int src_w, int src_h);

/* GBC (gnuboy): RGB565 BE → 4 级灰度 + 2x2 抖动, 2x 缩放绘制一行
 * pixels: 160 个 uint16_t (RGB565 big-endian), 由 gnuboy 以 GB_PIXEL_565_BE 输出 */
esp_err_t board_rlcd_draw_gbc_line_2x_rgb565_be(int x, int y, const uint16_t *pixels,
                                                int width);

/* ★ 2026-11-30: 通用 RGB565 → 4 档灰阶量化 (GBC 的成熟实现, 供 J2ME 等复用)。
 *   与 board_rlcd_rgb565_be_to_gbc_shade 同一套加权 (r5*38+g6*75+b5*15, 量程 0..6368)
 *   与按 vid_tune 曲线反算的 4 档门限 —— 门限取"相邻档实际亮度中点", 不是等分,
 *   避免整体偏暗。返回 0=最亮 .. 3=最黑。
 *   注意: 入参是**小端 RGB565**(与 ESP 内存一致); GBC 那条 BE 路径内部会先换字节序。 */
uint8_t board_rlcd_rgb565_to_shade(uint16_t rgb565_le);

/* 取 shade 档在 (sx,sy) 源像素处的 2x2 黑白图案 (4 字节, 索引 (dy<<1)|dx,
 *   0=黑 1=白)。纯黑白档严格全黑/全白, 不出噪点; 其余档由 vid_tune 曲线 + 当前
 *   灰度算法(点聚/Bayer)决定。与 GBC/NES 共用同一张表, 保证跨引擎观感一致。 */
const uint8_t *board_rlcd_shade_pat(uint8_t shade, int sx, int sy);

/* 局部区域刷新 (当前实现为全屏刷新, 简化适配) */
esp_err_t board_rlcd_flush_area(int x1, int y1, int x2, int y2);

#ifdef __cplusplus
}
#endif

#endif
