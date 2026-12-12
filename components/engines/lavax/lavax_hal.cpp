/* lavax_hal.cpp — 见 lavax_hal.h.
 *
 * 绘制原语语义严格对齐 EmberOS CardputerHal (MIT 核心配套的参考 HAL),
 * 但字模不走 EmberOS 的 2.7MB 字库: ASCII 用系统 FONT8X12, 汉字把
 * GB2312 区位码转 UTF-8 后交给 glyph_render() 用 LinTOS 字库出字模.
 */
#include "lavax_hal.h"
#include "lava/lava_gb2uni.h"
#include "lava/gb2312.h"

#include "font_zh.h"      /* FONT8X12 */
#include "glyph.h"        /* glyph_render */
#include "virtual_keys.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

/* ST7305 1bpp 帧缓冲位布局 (与 j2me_emu/其他引擎共用).
 * fb bit=1 白, bit=0 黑; 控制器按列字节排列且 y 轴倒置. */
inline void fbDot(st7305_handle_t *lcd, int x, int y, bool black)
{
    if (!lcd || !lcd->fb) return;
    if ((unsigned)x >= ST7305_WIDTH || (unsigned)y >= ST7305_HEIGHT) return;
    const int inv_y = ST7305_HEIGHT - 1 - y;
    const uint32_t idx = (uint32_t)(x >> 1) * (ST7305_HEIGHT >> 2)
                       + (uint32_t)(inv_y >> 2);
    const uint8_t bit = (uint8_t)(7u - (((inv_y & 3) << 1) | (x & 1)));
    if (black) lcd->fb[idx] &= (uint8_t)~(1u << bit);
    else       lcd->fb[idx] |= (uint8_t)(1u << bit);
}

/* GB2312 双字节 -> UTF-8 (3 字节), 供 glyph_render 使用. */
int gbToUtf8(uint8_t hi, uint8_t lo, char out[4])
{
    const uint16_t cp = lava::gb2312Unicode(hi, lo);
    if (cp == 0) return 0;
    if (cp < 0x80) { out[0] = (char)cp; out[1] = 0; return 1; }
    out[0] = (char)(0xE0 | (cp >> 12));
    out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[2] = (char)(0x80 | (cp & 0x3F));
    out[3] = 0;
    return 3;
}

} // namespace

/* ---- 调色板 -> 1bpp 亮度查表 ---- */
uint8_t LinTosHal::shadeOf(uint8_t index) const
{
    return shade_[index & 0xff];
}

void LinTosHal::setPalette(const uint8_t *bgr)
{
    if (!bgr) return;
    for (int i = 0; i < 256; ++i) {
        const int blue  = bgr[i * 3];
        const int green = bgr[i * 3 + 1];
        const int red   = bgr[i * 3 + 2];
        const int lum = (red * 77 + green * 150 + blue * 29) >> 8;
        /* 2 色模式下索引 0=白 1=黑; 256 色按亮度阈值取反色 (亮->白). */
        shade_[i] = (uint8_t)(lum >= 128 ? 0 : 1);
    }
    dirty_ = true;
}

/* ---- 像素原语 (严格对齐 EmberOS 语义) ---- */
uint8_t LinTosHal::readPixelAt(bool visible, int32_t x, int32_t y) const
{
    if (x < 0 || x >= view_width_ || y < 0 || y >= view_height_) return 0;
    const LavaBytes &buf = visible ? visible_ : work_;
    return buf[(size_t)y * (size_t)view_width_ + (size_t)x];
}

void LinTosHal::writePixelAt(bool visible, int32_t x, int32_t y, uint8_t value)
{
    if (x < 0 || x >= view_width_ || y < 0 || y >= view_height_) return;
    LavaBytes &buf = visible ? visible_ : work_;
    buf[(size_t)y * (size_t)view_width_ + (size_t)x] = value;
    if (visible) dirty_ = true;
}

void LinTosHal::invertPixelAt(bool visible, int32_t x, int32_t y)
{
    if (x < 0 || x >= view_width_ || y < 0 || y >= view_height_) return;
    LavaBytes &buf = visible ? visible_ : work_;
    uint8_t &v = buf[(size_t)y * (size_t)view_width_ + (size_t)x];
    v = (uint8_t)(v ^ invertMask());
    if (visible) dirty_ = true;
}

uint8_t LinTosHal::paintValue(int32_t kind) const
{
    if (graph_mode_ == 1) return kind == 0 ? 0 : 1;
    return kind == 0 ? bgcolor_ : fgcolor_;
}

uint8_t LinTosHal::invertMask() const
{
    if (graph_mode_ == 4) return 0x0f;
    if (graph_mode_ == 8) return 0xff;
    return 0x01;
}

void LinTosHal::applyRasterOp(bool visible, int32_t x, int32_t y,
                              uint8_t source, int32_t op, bool inverted_branch)
{
    if (inverted_branch) source = (uint8_t)(source ^ invertMask());
    uint8_t dest = readPixelAt(visible, x, y);
    switch (op & 7) {
    case 3: dest = (uint8_t)(dest | source); break;
    case 4: dest = (uint8_t)(dest & source); break;
    case 5: dest = (uint8_t)(dest ^ source); break;
    default: dest = source; break;
    }
    writePixelAt(visible, x, y, dest);
}

void LinTosHal::clearScreen()
{
    if (headless_) return;
    std::fill(work_.begin(), work_.end(),
              (uint8_t)(graph_mode_ == 1 ? 0 : bgcolor_));
    dirty_ = true;
}

void LinTosHal::clearVisible()
{
    if (headless_) return;
    std::fill(visible_.begin(), visible_.end(), 0);
    dirty_ = true;
}

void LinTosHal::setGraphState(int32_t mode, int32_t bgcolor, int32_t fgcolor)
{
    graph_mode_ = mode;
    bgcolor_ = (uint8_t)bgcolor;
    fgcolor_ = (uint8_t)fgcolor;
    dirty_ = true;
}

void LinTosHal::fade(int32_t level)
{
    if (headless_ || graph_mode_ == 1) return;
    const uint8_t fade_value = (uint8_t)((level & 0xf) ^ 0xf);
    for (size_t i = 0; i < visible_.size() && i < work_.size(); ++i) {
        const uint8_t p = work_[i];
        visible_[i] = p < fade_value ? fade_value : p;
    }
    dirty_ = true;
}

/* ---- 系统字体字模绘制 ---- */
void LinTosHal::drawGlyph(bool visible, int32_t px, int32_t py, bool gb,
                          uint16_t code, bool large, int32_t mode)
{
    if (headless_) return;
    const int op = mode & 7;
    const bool inverted_branch = (mode & 8) != 0 || op == 2;

    /* 源位图: ASCII 8x16 (FONT8X12), 汉字 16x16 (glyph_render).
     * 目标: 小字 6x12 ASCII / 12x12 汉字, 大字 8x16 / 16x16. */
    uint8_t src[72] = {};
    int sw = 0, sh = 0, stride = 0;
    if (!gb) {
        if (code < 0x20 || code > 0x7e) return;
        sw = 8; sh = 16; stride = 1;
        memcpy(src, FONT8X12[code - 0x20], 16);
    } else {
        const char u3[4] = {
            (char)(code >> 8), (char)(code & 0xff), 0, 0
        };
        char utf8[4] = {};
        if (gbToUtf8((uint8_t)(code >> 8), (uint8_t)(code & 0xff), utf8) == 0) return;
        (void)u3;
        sw = 16; sh = 16; stride = 2;
        if (!glyph_render(utf8, 16, src)) return;
    }

    const int dw = gb ? (large ? 16 : 12) : (large ? 8 : 6);
    const int dh = gb ? (large ? 16 : 12) : (large ? 16 : 12);
    const bool mirror = (mode & 0x20) != 0 && (graph_mode_ != 1 || large);

    for (int dy = 0; dy < dh; ++dy) {
        const int sy = sh * dy / dh;
        for (int dx = 0; dx < dw; ++dx) {
            const int sx = sw * dx / dw;
            const int src_x = mirror ? (sw - 1 - sx) : sx;
            const uint8_t bits = src[sy * stride + (src_x >> 3)];
            const bool ink = ((bits >> (7 - (src_x & 7))) & 1u) != 0;
            uint8_t value = 0;
            if (graph_mode_ == 1) value = ink ? 1 : 0;
            else                  value = ink ? fgcolor_ : bgcolor_;
            /* textLayerCell 是不透明字形; textOut 走完整光栅操作. */
            applyRasterOp(visible, px + dx, py + dy, value, op, inverted_branch);
        }
    }
    dirty_ = true;
}

void LinTosHal::textOut(int32_t x, int32_t y, const char *text, int32_t mode)
{
    if (headless_ || !text) return;
    const bool visible = (mode & 64) != 0;
    const bool large = (mode & 0x80) != 0;
    const int32_t ascii_adv = large ? 8 : 6;
    const int32_t gb_adv = large ? 16 : 12;
    const size_t len = strlen(text);
    size_t pos = 0;
    int32_t cx = x;
    lava::TextGlyph glyph;
    while (pos < len) {
        const size_t used = lava::nextTextGlyph(text, len, pos, glyph);
        if (used == 0) { ++pos; continue; }
        if (glyph.ascii) {
            drawGlyph(visible, cx, y, false, glyph.code, large, mode);
            cx += ascii_adv;
        } else {
            /* nextTextGlyph 返回的是 GB2312 区位索引, 还原为双字节. */
            const size_t idx = glyph.code;
            const uint8_t hi = (uint8_t)(0xA1 + idx / 94);
            const uint8_t lo = (uint8_t)(0xA1 + idx % 94);
            drawGlyph(visible, cx, y, true, (uint16_t)((hi << 8) | lo), large, mode);
            cx += gb_adv;
        }
        pos += used;
    }
}

void LinTosHal::textLayerCell(int32_t x, int32_t y, int32_t cell_w, int32_t cell_h,
                              bool gb, uint16_t code)
{
    if (headless_) return;
    const bool large = cell_w >= 8;
    (void)cell_h;
    /* textLayerCell 契约: 不透明字形, 直接写 visible buffer. */
    drawGlyph(true, x, y, gb, code, large, 1);
}

/* ---- 几何原语 ---- */
void LinTosHal::point(int32_t x, int32_t y, int32_t mode)
{
    if (headless_) return;
    const int kind = mode & 3;
    if (kind == 3) return;
    const bool visible = (mode & 64) != 0;
    if (kind == 2) invertPixelAt(visible, x, y);
    else writePixelAt(visible, x, y, paintValue(kind));
    dirty_ = true;
}

int32_t LinTosHal::getPoint(int32_t x, int32_t y)
{
    if (headless_) return 0;
    return readPixelAt(true, x, y);
}

void LinTosHal::line(int32_t x0in, int32_t y0in, int32_t x1in, int32_t y1in,
                     int32_t mode)
{
    if (headless_) return;
    const int kind = mode & 3;
    if (kind == 3) return;
    const bool visible = (mode & 64) != 0;
    const auto putDot = [&](int32_t xx, int32_t yy) {
        if (xx < 0 || yy < 0 || xx >= view_width_ || yy >= view_height_) return;
        if (kind == 2) invertPixelAt(visible, xx, yy);
        else writePixelAt(visible, xx, yy, paintValue(kind));
    };
    int32_t x0 = x0in, y0 = y0in, x1 = x1in, y1 = y1in;
    if (x0 == x1) {
        const int32_t a = std::min(y0, y1), b = std::max(y0, y1);
        for (int32_t y = a; y <= b; ++y) putDot(x0, y);
        dirty_ = true;
        return;
    }
    if (y0 == y1) {
        const int32_t a = std::min(x0, x1), b = std::max(x0, x1);
        for (int32_t x = a; x <= b; ++x) putDot(x, y0);
        dirty_ = true;
        return;
    }
    if (x1 < x0) { std::swap(x0, x1); std::swap(y0, y1); }
    const int32_t dx = x1 - x0;
    const int32_t dy = std::abs(y1 - y0);
    const int32_t incy = y1 > y0 ? 1 : -1;
    const int32_t dist = std::max(dx, dy);
    int32_t errx = 0, erry = 0, x = x0, y = y0;
    for (int32_t t = 0; t <= dist; ++t) {
        putDot(x, y);
        errx += dx; erry += dy;
        if (errx >= dist) { errx -= dist; ++x; }
        if (erry >= dist) { erry -= dist; y += incy; }
    }
    dirty_ = true;
}

void LinTosHal::fillRect(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t mode)
{
    if (headless_) return;
    const int kind = mode & 3;
    if (kind == 3) return;
    const bool visible = (mode & 64) != 0;
    const int32_t left = std::min(x1, x2), right = std::max(x1, x2);
    const int32_t top = std::min(y1, y2), bottom = std::max(y1, y2);
    for (int32_t y = top; y <= bottom; ++y) {
        for (int32_t x = left; x <= right; ++x) {
            if (kind == 2) invertPixelAt(visible, x, y);
            else writePixelAt(visible, x, y, paintValue(kind));
        }
    }
    dirty_ = true;
}

void LinTosHal::rect(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t mode)
{
    if (headless_) return;
    const int kind = mode & 3;
    if (kind == 3) return;
    const bool visible = (mode & 64) != 0;
    const int32_t left = std::min(x1, x2), right = std::max(x1, x2);
    const int32_t top = std::min(y1, y2), bottom = std::max(y1, y2);
    const auto plot = [&](int32_t x, int32_t y) {
        if (kind == 2) invertPixelAt(visible, x, y);
        else writePixelAt(visible, x, y, paintValue(kind));
    };
    for (int32_t x = left; x <= right; ++x) { plot(x, top); plot(x, bottom); }
    for (int32_t y = top; y <= bottom; ++y) { plot(left, y); plot(right, y); }
    dirty_ = true;
}

void LinTosHal::ellipse(int32_t x, int32_t y, int32_t rx, int32_t ry,
                        int32_t fill, int32_t mode)
{
    if (headless_) return;
    const int kind = mode & 3;
    if (kind == 3) return;
    const bool visible = (mode & 64) != 0;
    const auto putDot = [&](int32_t xx, int32_t yy) {
        if (xx < 0 || yy < 0 || xx >= view_width_ || yy >= view_height_) return;
        if (kind == 2) invertPixelAt(visible, xx, yy);
        else writePixelAt(visible, xx, yy, paintValue(kind));
    };
    if (rx <= 0 || ry <= 0) { putDot(x, y); return; }
    /* Midpoint ellipse, 与参考实现的 4 向对称绘制等价. */
    const int64_t a = (int64_t)rx * rx, b = (int64_t)ry * ry;
    int64_t dx = 0, dy = b;
    int64_t a2 = 2 * a, b2 = 2 * b;
    int64_t d = b - a + b / 4;
    int32_t px = 0, py = ry;
    const auto sym = [&](int32_t sx, int32_t sy) {
        putDot(x + sx, y + sy); putDot(x - sx, y + sy);
        putDot(x + sx, y - sy); putDot(x - sx, y - sy);
        if (fill) {
            for (int32_t ix = -sx; ix <= sx; ++ix) {
                putDot(x + ix, y + sy); putDot(x + ix, y - sy);
            }
        }
    };
    sym(px, py);
    while (a2 * (int64_t)px < b2 * (int64_t)py) {
        if (d < 0) { dx += b2; d += b2 + a2; }
        else       { dx += b2; dy -= a2; d += b2 - dy + a2; }
        ++px; --py;
        sym(px, py);
    }
    d = (int64_t)rx * (rx + 1) * rx + (int64_t)ry * (ry + 1) * ry / 2;
    dx = 0; dy = (int64_t)ry * 2;
    while (dy >= 0) {
        if (d > 0) { dy -= a2; d += a - dy; }
        else       { dy -= a2; dx += b2; d += b + dx - dy; }
        --px; ++py;
        sym(px, py);
    }
    dirty_ = true;
}

/* ---- 块传输 (1bpp MSB-first, 与 EmberOS 语义一致) ---- */
void LinTosHal::getBlock(int32_t xin, int32_t yin, int32_t win, int32_t hin,
                         int32_t mode, uint8_t *out)
{
    if (headless_ || !out) return;
    const bool visible = (mode & 64) != 0;
    const int32_t w = win, h = hin;
    if (w <= 0 || h <= 0) return;
    if (graph_mode_ == 1) {
        const int32_t bytes_per_row = w >> 3;
        const int32_t aligned_x = xin & ~7;
        size_t oi = 0;
        for (int32_t row = 0; row < h; ++row) {
            for (int32_t byte = 0; byte < bytes_per_row; ++byte) {
                uint8_t bits = 0;
                for (int bit = 0; bit < 8; ++bit) {
                    if (readPixelAt(visible, aligned_x + byte * 8 + bit, yin + row))
                        bits |= (uint8_t)(1u << (7 - bit));
                }
                out[oi++] = bits;
            }
        }
    } else {
        size_t oi = 0;
        for (int32_t row = 0; row < h; ++row)
            for (int32_t col = 0; col < w; ++col)
                out[oi++] = readPixelAt(visible, xin + col, yin + row);
    }
}

void LinTosHal::writeBlock(int32_t xin, int32_t yin, int32_t win, int32_t hin,
                           int32_t mode, const uint8_t *in)
{
    if (headless_ || !in) return;
    if (win <= 0 || hin <= 0) return;
    const bool visible = (mode & 64) != 0;
    const bool negative = (mode & 0x20) != 0;
    const int op = mode & 7;
    const bool inverted_branch = (mode & 8) != 0 || op == 2;
    const int32_t stride = (graph_mode_ == 1) ? ((win + 7) >> 3) : win;
    const bool mirror = negative && (graph_mode_ != 1 || (win & 7) == 0);

    for (int32_t row = 0; row < hin; ++row) {
        const int32_t y = yin + row;
        if (y < 0 || y >= view_height_) continue;
        for (int32_t col = 0; col < win; ++col) {
            const int32_t x = xin + col;
            if (x < 0 || x >= view_width_) continue;
            int32_t src = mirror ? (win - 1 - col) : col;
            uint8_t value = 0;
            if (graph_mode_ == 1) {
                value = (uint8_t)((in[row * stride + (src >> 3)] >> (7 - (src & 7))) & 1u);
            } else if (graph_mode_ == 4) {
                const uint8_t b = in[row * stride + (src >> 1)];
                value = (src & 1) ? (uint8_t)(b & 0x0f) : (uint8_t)(b >> 4);
            } else {
                value = in[row * stride + src];
            }
            applyRasterOp(visible, x, y, value, op, inverted_branch);
        }
    }
    dirty_ = true;
}

void LinTosHal::refresh()
{
    if (headless_) return;
    /* scroll_to_lcd(): 把离屏缓冲拷到可见缓冲. */
    if (visible_.size() == work_.size()) visible_ = work_;
    dirty_ = true;
}

void LinTosHal::xdraw(int32_t mode)
{
    if (headless_) return;
    if (mode == 6) { if (work_.size() == visible_.size()) work_ = visible_; dirty_ = true; return; }
    if (mode < 0 || mode > 5) return;
    const uint8_t fill = (uint8_t)(graph_mode_ == 1 ? 0 : bgcolor_);
    LavaBytes tmp(work_);
    for (int32_t y = 0; y < view_height_; ++y) {
        for (int32_t x = 0; x < view_width_; ++x) {
            uint8_t v = fill;
            switch (mode) {
            case 0: v = (x + 1 < view_width_) ? tmp[y * view_width_ + x + 1] : fill; break;
            case 1: v = (x > 0) ? tmp[y * view_width_ + x - 1] : fill; break;
            case 2: v = (y + 1 < view_height_) ? tmp[(y + 1) * view_width_ + x] : fill; break;
            case 3: v = (y > 0) ? tmp[(y - 1) * view_width_ + x] : fill; break;
            case 4: v = tmp[y * view_width_ + (view_width_ - 1 - x)]; break;
            case 5: v = tmp[(view_height_ - 1 - y) * view_width_ + x]; break;
            }
            work_[(size_t)y * (size_t)view_width_ + (size_t)x] = v;
        }
    }
    dirty_ = true;
}

void LinTosHal::snapshotViewport(uint8_t *out)
{
    if (headless_ || !out) return;
    const size_t stride = (size_t)view_width_ / 8;
    for (int32_t y = 0; y < view_height_; ++y) {
        for (size_t b = 0; b < stride; ++b) {
            uint8_t bits = 0;
            for (int bit = 0; bit < 8; ++bit) {
                if (readPixelAt(true, (int32_t)(b * 8 + bit), y))
                    bits |= (uint8_t)(1u << (7 - bit));
            }
            out[(size_t)y * stride + b] = bits;
        }
    }
}

/* ---- 缓冲区尺寸 / 内存 / 时间 ---- */
bool LinTosHal::hasScreenSize(int32_t width, int32_t height) const
{
    const size_t count = (size_t)width * (size_t)height;
    return width == view_width_ && height == view_height_ &&
           visible_.size() == count && work_.size() == count;
}

bool LinTosHal::setScreenSize(int32_t width, int32_t height)
{
    if (headless_) return true;
    if (width <= 0 || height <= 0) return false;
    const size_t count = (size_t)width * (size_t)height;
    if (count > (size_t)320 * 240) return false;
    if (hasScreenSize(width, height)) return true;
    /* PSRAM 优先; 显式释放旧缓冲, 避免两份同时占用. */
    LavaBytes().swap(visible_);
    LavaBytes().swap(work_);
    LavaInts().swap(circle_buf_);
    visible_.assign(count, 0);
    work_.assign(count, 0);
    if (visible_.size() != count || work_.size() != count) return false;
    view_width_ = width;
    view_height_ = height;
    circle_buf_.assign((size_t)height, -1);
    /* 2 色模式默认调色板: 索引 0=白, 1=黑. */
    for (int i = 0; i < 256; ++i) shade_[i] = (uint8_t)(i ? 1 : 0);
    dirty_ = true;
    return true;
}

bool LinTosHal::setHeadless(bool enabled)
{
    headless_ = enabled;
    return true;
}

uint32_t LinTosHal::millis() const
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

size_t LinTosHal::freeMemory() const
{
    return heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

size_t LinTosHal::totalFreeMemory() const
{
    return heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void LinTosHal::delayMs(int32_t ms)
{
    if (key_pump_) key_pump_();
    if (delay_abort_ && delay_abort_()) return;
    if (ms > 0) vTaskDelay(pdMS_TO_TICKS(ms));
    if (key_pump_) key_pump_();
}

void LinTosHal::flush()
{
    if (headless_ || !dirty_) return;
    present();
}

/* ---- 1bpp 合成送屏 ----
 * 等比缩放 + 居中留边 (模式 0/1), 或非等比拉伸 (模式 2).
 * 用 16.16 定点步进消除热循环里的浮点除法 (ESP32-S3 无 FPU). */
void LinTosHal::present()
{
    if (headless_ || !lcd_ || !lcd_->fb) return;
    if (visible_.empty() || view_width_ <= 0 || view_height_ <= 0) return;

    /* 30fps 限流: 避免 VM 自驱重绘把 CPU1 跑满 (J2ME 移植的实证教训). */
    static int64_t s_next_us = 0;
    const int64_t now = esp_timer_get_time();
    if (s_next_us == 0) s_next_us = now;
    if (now < s_next_us) {
        const int64_t wait_ms = (s_next_us - now) / 1000;
        if (wait_ms > 0) vTaskDelay(pdMS_TO_TICKS((uint32_t)wait_ms));
    }
    s_next_us = esp_timer_get_time() + 33333;

    st7305_clear(lcd_, ST7305_COLOR_WHITE);

    const int vw = view_width_, vh = view_height_;
    int ow, oh;
    if (display_mode_ == 2) {
        ow = ST7305_WIDTH; oh = ST7305_HEIGHT;
    } else {
        /* 模式 1 允许放大, 模式 0 只缩小 (点对点优先). */
        int scale = 1;
        if (display_mode_ == 1) {
            scale = std::min(ST7305_WIDTH / vw, ST7305_HEIGHT / vh);
            if (scale < 1) scale = 1;
        }
        ow = vw * scale;
        oh = vh * scale;
        if (ow > ST7305_WIDTH || oh > ST7305_HEIGHT) {
            const int s2 = std::min(ST7305_WIDTH / vw, ST7305_HEIGHT / vh);
            if (s2 > 0) { ow = vw * s2; oh = vh * s2; }
        }
    }
    if (ow <= 0 || oh <= 0) return;
    const int ox = (ST7305_WIDTH - ow) / 2;
    const int oy = (ST7305_HEIGHT - oh) / 2;
    const int step_x = (int)(0x10000u * (uint32_t)vw / (uint32_t)ow);
    const int step_y = (int)(0x10000u * (uint32_t)vh / (uint32_t)oh);

    for (int dy = 0; dy < oh; ++dy) {
        int gy = (int)(((int64_t)dy * step_y) >> 16);
        if (gy >= vh) gy = vh - 1;
        int acc = 0;
        for (int dx = 0; dx < ow; ++dx, acc += step_x) {
            int gx = (acc >> 16);
            if (gx >= vw) gx = vw - 1;
            const uint8_t idx = visible_[(size_t)gy * (size_t)vw + (size_t)gx];
            fbDot(lcd_, ox + dx, oy + dy, shadeOf(idx) != 0);
        }
    }

    /* 虚拟手柄完全复用共享模块 (布局/命中/绘制不重造). */
    if (virtual_keys_is_enabled()) virtual_keys_draw(lcd_);

    st7305_partial_invalidate_pub();
    st7305_flush(lcd_);
    dirty_ = false;
}
