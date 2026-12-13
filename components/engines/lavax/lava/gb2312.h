#pragma once

#include <cstddef>
#include <cstdint>

namespace lava {

// One decoded glyph from a mixed ASCII / GB2312 text stream.
struct TextGlyph {
    uint16_t code;  // ASCII byte (0x20-0x7E) or GB2312 grid index
    uint8_t width;  // 6 for ASCII, 12 for GB2312
    bool ascii;
};

bool isGb2312Lead(uint8_t byte);
bool gb2312Index(uint8_t hi, uint8_t lo, size_t& index);

// Decode the glyph starting at text[pos]. Returns bytes consumed (1 for ASCII,
// 2 for GB2312) or 0 when the byte should be skipped (control, invalid or
// truncated sequence). The caller advances by one byte on 0.
size_t nextTextGlyph(const char* text, size_t length, size_t pos, TextGlyph& glyph);

} // namespace lava
