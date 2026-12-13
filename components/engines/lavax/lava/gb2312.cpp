#include "gb2312.h"

namespace lava {

bool isGb2312Lead(uint8_t byte) {
    return byte >= 0xA1;
}

bool gb2312Index(uint8_t hi, uint8_t lo, size_t& index) {
    if (hi < 0xA1 || hi > 0xF7) return false;
    if (lo < 0xA1 || lo > 0xFE) return false;
    index = static_cast<size_t>(hi - 0xA1) * 94u + static_cast<size_t>(lo - 0xA1);
    return true;
}

size_t nextTextGlyph(const char* text, size_t length, size_t pos, TextGlyph& glyph) {
    if (text == nullptr || pos >= length) return 0;
    const uint8_t byte = static_cast<uint8_t>(text[pos]);
    if (byte < 0x20 || byte == 0x7F) return 0;
    if (byte < 0x80) {
        glyph.code = byte;
        glyph.width = 6;
        glyph.ascii = true;
        return 1;
    }
    if (isGb2312Lead(byte) && pos + 1 < length) {
        size_t index = 0;
        if (gb2312Index(byte, static_cast<uint8_t>(text[pos + 1]), index)) {
            glyph.code = static_cast<uint16_t>(index);
            glyph.width = 12;
            glyph.ascii = false;
            return 2;
        }
    }
    return 0;
}

} // namespace lava
