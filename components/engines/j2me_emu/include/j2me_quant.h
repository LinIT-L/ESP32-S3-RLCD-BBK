/*
 * j2me_quant.h — Java ME (nano_j2me) 专用的 RGB565 → 1bpp 量化链路
 *
 * ★★★ 2026-11-30 (第二轮) 为什么单独抽出来 ★★★
 *   上一轮 Java 画面直接复用 GBC 的 board_rlcd_rgb565_to_shade + 2x2 图案, 实机
 *   "整屏黑、暗部糊、只剩白点"。根因不在某一个阈值, 而在**整条链路**:
 *     ① 值域/权重错位: GBC 的 gray=r5*38+g6*75+b5*15 值域只有 0..6368, 4 档门限
 *        {5572,3184,796} 是按 2bit 调色板 4 档密度 {0,1,3,4} 反算的。Java 是全彩
 *        连续色调, 塞进 4 档后亮度 <12.5% → 纯黑、12.5%~50% → **75% 黑**。
 *        实测《Cave Escape》标题画面主色亮度只有 2%~22% ⇒ 整屏被判成 75%~100% 黑。
 *     ② 2x2 图案只有 5 级灰度(0/25/50/75/100%), 暗部没有过渡, 全堆在 50%/75% 两档。
 *     ③ 图案按屏幕奇偶取 cell, 与被缩放后的源像素不对齐 ⇒ 平坦色块出现规则噪点。
 *
 *   本文件实现 Java 专用链路:
 *     RGB565 → 8bit 亮度(正确权重) → 亮度曲线(补 1bpp 抖动的墨点增益) →
 *     8x8 有序 Bayer(64 级) → 1bpp。
 *   端点死区保证"纯黑无白点、纯白无黑点", 细线/文字不被抖动打散。
 *
 *   全整数 + 查表: 每像素 3 乘 3 加 + 2 次查表, 比原来的 4 档判定更便宜。
 *   做成 header 里的 static inline, 主机侧可以直接用同一份代码出图对比
 *   (tests/j2me_quant 与固件走的是完全相同的实现, 不会"测的和跑的不一样")。
 */
#ifndef J2ME_QUANT_H
#define J2ME_QUANT_H

#include <stdint.h>
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t tone[256];      /* 亮度曲线 LUT (抬暗部, 端点 0/255 不动) */
    uint8_t bayer[64];      /* 8x8 Bayer 阈值 (2..254) */
    int     ready;
} j2me_quant_t;

/* 端点死区: ≤BLACK 恒黑 (纯黑背景不撒白点), ≥WHITE 恒白 (高光不被点掉) */
#define J2ME_QUANT_BLACK_FLOOR  20
#define J2ME_QUANT_WHITE_CEIL  235

/* 初始化 LUT。只在上电/首次渲染时调用一次 (含 256 次 powf)。 */
static inline void j2me_quant_init(j2me_quant_t *q)
{
    static const uint8_t bayer_mat[64] = {
         0, 32,  8, 40,  2, 34, 10, 42,
        48, 16, 56, 24, 50, 18, 58, 26,
        12, 44,  4, 36, 14, 46,  6, 38,
        60, 28, 52, 20, 62, 30, 54, 22,
         3, 35, 11, 43,  1, 33,  9, 41,
        51, 19, 59, 27, 49, 17, 57, 25,
        15, 47,  7, 39, 13, 45,  5, 37,
        63, 31, 55, 23, 61, 29, 53, 21,
    };
    if (!q || q->ready) return;
    for (int i = 0; i < 256; i++) {
        /* y' = 255*(y/255)^0.78 —— 源画面按背光 LCD 调, 反射式 1bpp 的墨点增益
         * 会让同样的面积覆盖率看起来更黑; 0.78 补偿这一增益, 端点严格不动。 */
        float v = (float)i / 255.0f;
        int t = (int)(255.0f * powf(v, 0.78f) + 0.5f);
        q->tone[i] = (uint8_t)(t > 255 ? 255 : (t < 0 ? 0 : t));
    }
    q->tone[0] = 0;
    q->tone[255] = 255;
    for (int i = 0; i < 64; i++) q->bayer[i] = (uint8_t)(bayer_mat[i] * 4 + 2);
    q->ready = 1;
}

/* RGB565 → 8bit 亮度 (BT.601)。先把 5/6/5 位扩到 8bit 再加权 —— 旧实现直接拿
 * 5/6/5 位乘 8bit 权重, 值域只有 0..49, 是"暗部全黑"的源头之一。 */
static inline int j2me_luma8(uint16_t rgb)
{
    int r5 = (rgb >> 11) & 0x1F, g6 = (rgb >> 5) & 0x3F, b5 = rgb & 0x1F;
    int r8 = (r5 << 3) | (r5 >> 2);
    int g8 = (g6 << 2) | (g6 >> 4);
    int b8 = (b5 << 3) | (b5 >> 2);
    return (r8 * 77 + g8 * 151 + b8 * 29) >> 8;   /* 0..255 */
}

/* 一个源像素 → 屏幕 (sx,sy) 处是黑(1)还是白(0)。
 * gray_on=0 时退化为纯黑白 (128 门限), 保留"要黑要白"的硬朗观感。 */
static inline int j2me_px_black(const j2me_quant_t *q, uint16_t rgb,
                                int sx, int sy, int gray_on)
{
    int y8 = j2me_luma8(rgb);
    if (!gray_on) return y8 < 128;
    if (y8 <= J2ME_QUANT_BLACK_FLOOR) return 1;   /* 死区: 深色区不撒白点 */
    if (y8 >= J2ME_QUANT_WHITE_CEIL)  return 0;   /* 死区: 高光区不撒黑点 */
    int v = q->tone[y8];
    int thr = q->bayer[((sy & 7) << 3) | (sx & 7)];
    return v < thr;                                /* 有序抖动: 暗 → 黑点密 */
}

#ifdef __cplusplus
}
#endif
#endif /* J2ME_QUANT_H */
