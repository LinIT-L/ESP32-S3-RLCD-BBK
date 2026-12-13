/*
 * j2me_font_cjk.c — 把 LinTOS 自带的 16px 中文字库接成 J2ME 的 fallback 字体
 *
 * 为什么需要它:
 *   固件里 NJ_ENABLE_FONT_CJK=0 —— 上游的中文字库头文件编译进固件要 3.7MB,
 *   factory 分区只剩 ~150KB, 根本装不下。结果是汉化版游戏的所有中文
 *   (Font.drawString 画的菜单/对话) 全部空白, 用户看到的就是"没文字"。
 *
 *   运行时提供了正规的扩展点: nj_run_opts.fallback_fonts —— 内置字形表画不出来的
 *   字符 (汉字就是) 会去问这个面。这里用 **LinTOS 现有的 font_zh16** (文泉驿点阵宋
 *   16×16, 本来就在固件里) 当字形源:
 *     · glyph_lookup: UTF-16 → UTF-8 → font_zh16_find_utf8 → 32 字节 1bpp 位图
 *       (16 列 = 2 字节/行, MSB 在左, 1=前景 — 与运行时要求完全一致)
 *     · glyph_advance: 汉字 16px; ASCII 交给内置表 (返回 0 不覆盖)
 *   这样不增加任何字库体积, 也不改运行时, 只是"告诉它去哪儿找汉字"。
 */
#include "nj2me/nj.h"
#include "font_zh16.h"
#include <string.h>

static const nj_u1 *zh16_lookup(void *ud, nj_u2 ch, int *w, int *h)
{
    (void)ud;
    if (ch < 0x80) {
        return NULL;                 /* ASCII 用内置 8x8/12x12 表, 保持原观感 */
    }
    if (!font_zh16_ready()) {
        return NULL;
    }
    char u8[4];
    if (ch < 0x800) {
        u8[0] = (char)(0xC0 | (ch >> 6));
        u8[1] = (char)(0x80 | (ch & 0x3F));
        u8[2] = 0;
    } else {
        u8[0] = (char)(0xE0 | (ch >> 12));
        u8[1] = (char)(0x80 | ((ch >> 6) & 0x3F));
        u8[2] = (char)(0x80 | (ch & 0x3F));
        u8[3] = 0;
    }
    int idx = font_zh16_find_utf8(u8);
    if (idx < 0) {
        return NULL;
    }
    const uint8_t *bm = font_zh16_get_bitmap_by_index(idx);
    if (!bm) {
        return NULL;
    }
    if (w) *w = ZH16_FONT_W;
    if (h) *h = ZH16_FONT_H;
    return (const nj_u1 *)bm;
}

static int zh16_advance(void *ud, nj_u2 ch)
{
    (void)ud;
    return ch < 0x80 ? 0 : 16;      /* 0 = 不覆盖内置 advance */
}

/* 面本身: 行高按 16px 字形 + 2px 行距, ascent 14 让汉字基线与拉丁文对齐 */
static const nj_font s_zh16_face = {
    .height        = 18,
    .ascent        = 14,
    .descent       = 4,
    .leading       = 2,
    .style         = NJ_FONT_STYLE_PLAIN,
    .size          = NJ_FONT_SIZE_MEDIUM,
    .proportional  = 1,
    .first_char    = 0x80,
    .last_char     = 0xFFFF,
    .glyph_w       = ZH16_FONT_W,
    .glyph_h       = ZH16_FONT_H,
    .bitmap        = NULL,
    .bitmap_coverage = 0,
    .glyph_lookup  = zh16_lookup,
    .coverage      = 0,
    .glyph_ud      = NULL,
    .glyph_advance = zh16_advance,
    .fallback      = NULL,
    .glyph_ascent  = 14,
    .scaled_face   = NULL,
};

const nj_font *j2me_font_cjk_face(void) { return &s_zh16_face; }

/* nj_run_opts.fallback_fonts 用: 索引 = size_index(size)*2 + bold, 共 6 槽。
 * 三档字号都指向同一个 16px 面 (用户定: 就用现有 16px 字库)。 */
const nj_font *const *j2me_font_cjk_slots(void)
{
    static const nj_font *s_slots[6] = {
        &s_zh16_face, &s_zh16_face,   /* small  plain/bold */
        &s_zh16_face, &s_zh16_face,   /* medium plain/bold */
        &s_zh16_face, &s_zh16_face,   /* large  plain/bold */
    };
    return s_slots;
}
