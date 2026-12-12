#include "bbk_boot.h"
#include "ui_common.h"   /* FONT8X12: 内置 ASCII 点阵, 无需字体初始化 */
#include <string.h>

/* ===== 开机画面: 文字版 "LinTOS" (FONT8X12 点阵放大, 宽度≈200 居中) =====
 * 右下角署名 by: LinIT (小号). 开机阶段字体(中文)尚未初始化, 只用 ASCII 点阵故安全.
 *
 * ★ 2026-11-22: BOOT_ROWS 12 → 16。FONT8X12 指向 font8x16_zh —— 字模是 [95][16]，
 *   读 16 行**不会**越界（旧注释说"16 会越界读下一个字形"是错的）。只画 12 行的
 *   后果是署名 "by: LinIT" 里 y 的下伸（第 12..14 行）被切，看着像 "bv: LinIT"。
 *   大写/数字墨迹恒占 2..11，所以 12..15 对 logo 本身是空行 —— 尺寸公式改用
 *   BOOT_CAP_* 按墨迹带算，logo 视觉位置与改前一致。 */
#define BOOT_SCALE   4    /* 8×4=32px/字 ×6字 ≈192≈200 */
#define BOOT_ROWS    16   /* 完整 16 行 (字模实际高度) */
#define BOOT_CAP_TOP 2    /* 大写/数字墨迹首行 */
#define BOOT_CAP_BOT 12   /* 基线: 大写占 2..11 */
/* ★ 2026-11-29 开机提速: 逐像素 st7305_draw_pixel → 栈上 1bpp 位图 + st7305_blit_1bit。
 *   原实现对每个笔画像素调一次 draw_pixel(每次都要做 y 裁剪/边界检查/倒置索引),
 *   "LinTOS" 6 个 32px 字形约 3000 次调用。改成先在本函数内展开成位图,
 *   一次 blit 把整个字形写进 fb —— 与驱动里 st7305_draw_text 的通路一致。
 *   fb 已由 st7305_init 清成白底, 所以 blit_1bit(位=1 画黑、位=0 跳过)正合适。 */
static void bbk_draw_glyph(st7305_handle_t *lcd, int ox, int oy, const uint8_t *b, int scale) {
    if (scale < 1 || scale > 4) return;
    const int w = 8 * scale;
    const int h = BOOT_ROWS * scale;
    const int bpr = (w + 7) >> 3;
    uint8_t bm[(8 * 4 / 8) * (16 * 4)];        /* scale=4 时 32×64px = 256B */
    memset(bm, 0, sizeof(bm));
    for (int r = 0; r < BOOT_ROWS; r++) {
        for (int c = 0; c < 8; c++) {
            if (!(b[r] & (0x80 >> c))) continue;
            for (int dy = 0; dy < scale; dy++) {
                uint8_t *row = &bm[(r * scale + dy) * bpr];
                for (int dx = 0; dx < scale; dx++) {
                    int px = c * scale + dx;
                    row[px >> 3] |= (uint8_t)(0x80u >> (px & 7));
                }
            }
        }
    }
    st7305_blit_1bit(lcd, ox, oy, w, h, bm);
}
static void bbk_draw_txt(st7305_handle_t *lcd, int x, int y, const char *txt, int scale) {
    for (int i = 0; txt[i]; i++) {
        unsigned char c = (unsigned char)txt[i];
        if (c < 0x20 || c > 0x7e) continue;
        bbk_draw_glyph(lcd, x + i * 8 * scale, y, FONT8X12[c - 0x20], scale);
    }
}

void bbk_boot_draw_logo(st7305_handle_t *lcd) {
    if (!lcd) return;
    const char *txt = "LinTOS";
    const int gw = 8 * BOOT_SCALE;
    const int cap_h = (BOOT_CAP_BOT - BOOT_CAP_TOP) * BOOT_SCALE;   /* 墨迹高 40px */
    const int total_w = (int)strlen(txt) * gw;
    /* 宽度≈200 水平居中 + **按墨迹带垂直居中** (不是按 16 行字框:
     * 字框上下各有空行, 按字框居中会把 logo 顶高 8px) */
    int ox = (ST7305_WIDTH - total_w) / 2;
    int oy = (ST7305_HEIGHT - cap_h) / 2 - BOOT_CAP_TOP * BOOT_SCALE;
    bbk_draw_txt(lcd, ox, oy, txt, BOOT_SCALE);
    /* 右下角署名: by: LinIT (小号 8×16, 距右下 2px; y 的下伸到第 14 行, 不能再按 12 行留白) */
    const char *by = "by: LinIT";
    int bx = ST7305_WIDTH - (int)strlen(by) * 8 - 4;
    int byy = ST7305_HEIGHT - BOOT_ROWS - 2;
    bbk_draw_txt(lcd, bx, byy, by, 1);
}

/* 睡眠/软关机唤醒: logo 同尺寸, 正下方补"正在唤醒"(中文字体此时由 font_zh_count 触发绑定后就绪) */
void bbk_boot_draw_waking_text(st7305_handle_t *lcd) {
    if (!lcd) return;
    extern int font_zh_count(void);   /* 主动触发 appdata 中文字库绑定 */
    font_zh_count();
    /* 水平居中于 logo 下方: "正在唤醒" = E6AD A3 E59CA8 E594A4 E98692 */
    draw_text_centered(lcd, (ST7305_HEIGHT / 2) + 58,
                       "\xe6\xad\xa3\xe5\x9c\xa8\xe5\x94\xa4\xe9\x86\x92", false);
}
