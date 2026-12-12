/* lavax_hal.h — LavaVM (MIT / 李杰 2015, EmberOS 2026 重写) 的 LinTOS 显示 HAL.
 *
 * 职责: 实现 lava::Hal 虚类, 把 LavaX 的绘图原语落到一对 "调色板索引" 缓冲
 * (visible_/work_, 1 byte/像素), 再在 present 时把可见缓冲按亮度阈值转成
 * ST7305 400x300 1bpp 帧缓冲 (等比缩放 + 居中留边 + 虚拟按键叠加).
 *
 * ★ 字体策略 (linit 2026-12-12): 不引入 EmberOS 的 2.7MB 字库.
 *   ASCII 用系统 FONT8X12 (8x16 VGA), 汉字把 GB2312 区位码经 lava_gb2uni.h
 *   转成 UTF-8 后调 glyph_render() 用系统 font_zh.bin/font_zh16.bin 出字模.
 *   字体 100% 来自 LinTOS, 本组件只带 16KB 编码转换表(非字体数据).
 *
 * 该文件为 C++, 仅供 lavax_emu_new.cpp 内部使用, 不对上层暴露. */
#pragma once

#include "lava/lava_vm.h"
#include "st7305.h"
#include "esp_heap_caps.h"

#include <cstddef>
#include <cstdint>
#include <vector>

/* ---- PSRAM 优先的 vector 分配器 (项目硬规则: 缓冲默认 PSRAM) ---- */
template <typename T>
struct LavaPsramAlloc {
    using value_type = T;
    LavaPsramAlloc() noexcept = default;
    template <typename U> LavaPsramAlloc(const LavaPsramAlloc<U>&) noexcept {}

    T* allocate(std::size_t n) {
        void *p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!p) p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        return static_cast<T*>(p);
    }
    void deallocate(T* p, std::size_t) { heap_caps_free(p); }
};
template <typename T, typename U>
bool operator==(const LavaPsramAlloc<T>&, const LavaPsramAlloc<U>&) { return true; }
template <typename T, typename U>
bool operator!=(const LavaPsramAlloc<T>&, const LavaPsramAlloc<U>&) { return false; }

using LavaBytes = std::vector<uint8_t, LavaPsramAlloc<uint8_t>>;
using LavaInts  = std::vector<int32_t, LavaPsramAlloc<int32_t>>;

class LinTosHal final : public lava::Hal {
public:
    LinTosHal() = default;

    /* 由宿主注入屏句柄与最终 1bpp 合成目标 (st7305->fb). */
    void bind(st7305_handle_t *lcd) { lcd_ = lcd; }

    /* 绘制模式: 0=点对点(居中) 1=全屏(等比放大铺满) 2=拉伸(非等比). */
    void setDisplayMode(int mode) { display_mode_ = mode; }
    int  displayMode() const { return display_mode_; }

    /* 把 visible_ 合成到 lcd fb 并送屏. 由宿主每帧/按需调用. */
    void present();

    /* VM 有可见更新未送屏时返回 true (驱动循环用它决定何时 present). */
    bool needsPresent() const override { return dirty_; }

    /* 送屏后清脏标记. */
    void acknowledgePresent() { dirty_ = false; }

    /* ---- lava::Hal 绘制原语 ---- */
    void clearScreen() override;
    void clearVisible() override;
    void textOut(int32_t x, int32_t y, const char *text, int32_t mode) override;
    void line(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t mode) override;
    void fillRect(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t mode) override;
    void rect(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t mode) override;
    void ellipse(int32_t x, int32_t y, int32_t rx, int32_t ry,
                 int32_t fill, int32_t mode) override;
    void point(int32_t x, int32_t y, int32_t mode) override;
    int32_t getPoint(int32_t x, int32_t y) override;
    void getBlock(int32_t x, int32_t y, int32_t w, int32_t h,
                  int32_t mode, uint8_t *out) override;
    void writeBlock(int32_t x, int32_t y, int32_t w, int32_t h,
                    int32_t mode, const uint8_t *in) override;
    void textLayerCell(int32_t x, int32_t y, int32_t cell_w, int32_t cell_h,
                       bool gb, uint16_t code) override;
    void refresh() override;
    void xdraw(int32_t mode) override;
    void snapshotViewport(uint8_t *out) override;
    void setGraphState(int32_t mode, int32_t bgcolor, int32_t fgcolor) override;
    void setPalette(const uint8_t *bgr) override;
    void fade(int32_t level) override;
    bool setScreenSize(int32_t width, int32_t height) override;
    bool hasScreenSize(int32_t width, int32_t height) const override;
    bool setHeadless(bool enabled) override;
    uint32_t millis() const override;
    size_t freeMemory() const override;
    size_t totalFreeMemory() const override;
    void delayMs(int32_t ms) override;
    void flush() override;

    /* 宿主为 delayMs 注入的按键泵 (保持 held keys 新鲜) 与中止回调. */
    void setKeyPump(void (*pump)()) { key_pump_ = pump; }
    void setDelayAbort(bool (*abort)()) { delay_abort_ = abort; }

    int32_t viewWidth()  const { return view_width_; }
    int32_t viewHeight() const { return view_height_; }

private:
    uint8_t readPixelAt(bool visible, int32_t x, int32_t y) const;
    void writePixelAt(bool visible, int32_t x, int32_t y, uint8_t value);
    void invertPixelAt(bool visible, int32_t x, int32_t y);
    uint8_t paintValue(int32_t kind) const;
    uint8_t invertMask() const;
    void applyRasterOp(bool visible, int32_t x, int32_t y, uint8_t source,
                       int32_t op, bool inverted_branch);
    void markDirty() { dirty_ = true; }

    /* 用系统字体把一个字形画到像素缓冲 (glyph 来自 FONT8X12 / glyph_render). */
    void drawGlyph(bool visible, int32_t px, int32_t py, bool gb, uint16_t code,
                   bool large, int32_t mode);

    /* 调色板索引 -> 1bpp 黑(0)/白(1). bgr 表在 setPalette 时构建. */
    uint8_t shadeOf(uint8_t index) const;

    st7305_handle_t *lcd_ = nullptr;
    int display_mode_ = 0;

    int32_t view_width_ = 160;
    int32_t view_height_ = 80;
    LavaBytes visible_;
    LavaBytes work_;
    LavaInts  circle_buf_;

    /* 256 色调色板 (RGB565) 与其亮度阈值->黑白查表. */
    uint8_t shade_[256] = {};
    int32_t graph_mode_ = 1;
    uint8_t bgcolor_ = 0;
    uint8_t fgcolor_ = 1;

    bool headless_ = false;
    mutable bool dirty_ = false;

    void (*key_pump_)() = nullptr;
    bool (*delay_abort_)() = nullptr;
};
