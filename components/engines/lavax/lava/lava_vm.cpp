#include "lava_vm.h"

#include "gb2312.h"
#include "py2gb_table.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>
#include <sstream>

namespace lava {

namespace {

uint16_t readUnaligned16(const uint8_t* pointer) {
    uint16_t value;
#ifdef ESP32S3
    __asm__ volatile("l16ui %0, %1, 0" : "=r"(value) : "r"(pointer) : "memory");
#else
    std::memcpy(&value, pointer, sizeof(value));
#endif
    return value;
}

uint32_t readUnaligned32(const uint8_t* pointer) {
    uint32_t value;
#ifdef ESP32S3
    __asm__ volatile("l32i %0, %1, 0" : "=r"(value) : "r"(pointer) : "memory");
#else
    std::memcpy(&value, pointer, sizeof(value));
#endif
    return value;
}

void writeUnaligned16(uint8_t* pointer, uint16_t value) {
#ifdef ESP32S3
    __asm__ volatile("s16i %0, %1, 0" :: "r"(value), "r"(pointer) : "memory");
#else
    std::memcpy(pointer, &value, sizeof(value));
#endif
}

void writeUnaligned32(uint8_t* pointer, uint32_t value) {
#ifdef ESP32S3
    __asm__ volatile("s32i %0, %1, 0" :: "r"(value), "r"(pointer) : "memory");
#else
    std::memcpy(pointer, &value, sizeof(value));
#endif
}

// LavaXVM keeps crc1[]/crc2[] (the low/high bytes of the CRC-16/CCITT
// polynomial 0x1021 byte table) for its Crc16 syscall; build the table once
// (C++11: a constexpr loop would need the firmware to use C++14).
const std::array<uint16_t, 256>& ccittTable() {
    static const std::array<uint16_t, 256> table = [] {
        std::array<uint16_t, 256> values{};
        for (size_t i = 0; i < values.size(); ++i) {
            uint16_t crc = static_cast<uint16_t>(static_cast<uint16_t>(i) << 8);
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 0x8000u) != 0
                          ? static_cast<uint16_t>((crc << 1) ^ 0x1021u)
                          : static_cast<uint16_t>(crc << 1);
            }
            values[i] = crc;
        }
        return values;
    }();
    return table;
}

// LavaXVM's sin90[]: sin(angle) * 1024 for 0..90 degrees.
constexpr uint16_t kSin90[] = {
    0,    18,   36,   54,   71,   89,   107,  125,  143,  160,  178,  195,
    213,  230,  248,  265,  282,  299,  316,  333,  350,  367,  384,  400,
    416,  433,  449,  465,  481,  496,  512,  527,  543,  558,  573,  587,
    602,  616,  630,  644,  658,  672,  685,  698,  711,  724,  737,  749,
    761,  773,  784,  796,  807,  818,  828,  839,  849,  859,  868,  878,
    887,  896,  904,  912,  920,  928,  935,  943,  949,  956,  962,  968,
    974,  979,  984,  989,  994,  998,  1002, 1005, 1008, 1011, 1014, 1016,
    1018, 1020, 1022, 1023, 1023, 1024, 1024,
};

int32_t sinLookup(int32_t angle) {
    if (angle < 90) return kSin90[angle];
    if (angle < 180) return kSin90[180 - angle];
    if (angle < 270) return -kSin90[angle - 180];
    return -kSin90[360 - angle];
}

// LavaXVM i2f()/f2i(): stack values carry float bit patterns.
float bitsToFloat(int32_t bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof value);
    return value;
}

int32_t floatToBits(float value) {
    int32_t bits = 0;
    std::memcpy(&bits, &value, sizeof bits);
    return bits;
}

int32_t cosLookup(int32_t angle) {
    angle = ((angle & 0xffff) % 360);
    if (angle >= 270) angle -= 270;
    else angle += 90;
    return sinLookup(angle);
}

// LavaXVM get_ext()/if_ext_name(): optional +h/+s/!d/!f attribute prefixes,
// then up to 16 semicolon-separated extension names (8 characters each). "*"
// matches everything; an empty first token matches files without extension.
struct ExtFilter {
    uint8_t attr_mask = 0x06; // FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDE
    uint8_t attr_val = 0;
    bool all = false;
    std::vector<std::string> tokens;
};

ExtFilter parseExtFilter(const std::string& ext) {
    ExtFilter filter;
    size_t pos = 0;
    for (;;) {
        if (pos < ext.size() && ext[pos] == '+') {
            ++pos;
            if (pos < ext.size()) {
                if (ext[pos] == 'h') {
                    filter.attr_mask = static_cast<uint8_t>(filter.attr_mask & ~0x02u);
                    ++pos;
                } else if (ext[pos] == 's') {
                    filter.attr_mask = static_cast<uint8_t>(filter.attr_mask & ~0x04u);
                    ++pos;
                }
            }
        } else if (pos < ext.size() && ext[pos] == '!') {
            ++pos;
            if (pos < ext.size()) {
                if (ext[pos] == 'd') {
                    filter.attr_mask = static_cast<uint8_t>(filter.attr_mask | 0x10u);
                    filter.attr_val = static_cast<uint8_t>(filter.attr_val | 0x10u);
                    ++pos;
                } else if (ext[pos] == 'f') {
                    filter.attr_mask = static_cast<uint8_t>(filter.attr_mask | 0x10u);
                    filter.attr_val = static_cast<uint8_t>(filter.attr_val & ~0x10u);
                    ++pos;
                }
            }
        } else {
            break;
        }
    }
    const std::string spec = ext.substr(pos);
    if (!spec.empty() && spec[0] == '*') {
        filter.all = true;
        return filter;
    }
    size_t k = 0;
    for (int i = 0; i < 16; ++i) {
        std::string token;
        char c = 0;
        for (int j = 0; j < 8; ++j) {
            c = k < spec.size() ? spec[k++] : 0;
            if (c == ';' || c == 0) break;
            token.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
        filter.tokens.push_back(token);
        if (c == 0) break;
    }
    return filter;
}

bool extFilterMatches(const ExtFilter& filter, const std::string& name, bool is_dir) {
    if (!filter.all) {
        std::string extension;
        const size_t dot = name.find_last_of('.');
        if (dot != std::string::npos && dot + 1 < name.size()) {
            for (size_t i = dot + 1; i < name.size() && extension.size() < 8; ++i) {
                extension.push_back(static_cast<char>(
                    std::toupper(static_cast<unsigned char>(name[i]))));
            }
        }
        if (!extension.empty()) {
            bool matched = false;
            for (const std::string& token : filter.tokens) {
                if (token == extension) {
                    matched = true;
                    break;
                }
            }
            if (!matched) return false;
        } else {
            if (!filter.tokens.empty() && !filter.tokens[0].empty()) return false;
        }
    }
    // Normal files carry FILE_ATTRIBUTE_ARCHIVE; the VFS cannot represent
    // hidden/system attributes, and no LavaX call can set them.
    const uint8_t attr = static_cast<uint8_t>(is_dir ? 0x10 : 0x20);
    return (attr & filter.attr_mask) == filter.attr_val;
}

} // namespace

bool Vm::fail(const std::string& message) {
    std::ostringstream output;
    output << message << " at eip=" << eip_;
    error_ = output.str();
    status_ = VmStatus::kError;
    return false;
}

bool Vm::badExit(const std::string& message) {
    // LavaXVM div0_err(): report the fatal error and terminate the task with
    // exit code -1 (a nested Exec() therefore returns -1 to its parent).
    std::ostringstream output;
    output << message << " at eip=" << eip_;
    error_ = output.str();
    exit_code_ = -1;
    closeAllFiles();
    status_ = VmStatus::kFinished;
    return false;
}

void Vm::closeAllFiles() {
    if (file_backend_ != nullptr) {
        for (FileHandle& handle : file_handles_) {
            if (handle.backend) file_backend_->close(handle.backend_handle);
        }
    }
    file_handles_.fill(FileHandle{});
}

bool Vm::requireBytes(size_t count) {
    if (eip_ > code_.size() || count > code_.size() - eip_) {
        return fail("truncated instruction");
    }
    return true;
}

bool Vm::readU24(size_t offset, uint32_t& value) const {
    if (offset > code_.size() || code_.size() - offset < 3) return false;
    value = static_cast<uint32_t>(code_[offset]) |
            (static_cast<uint32_t>(code_[offset + 1]) << 8) |
            (static_cast<uint32_t>(code_[offset + 2]) << 16);
    return true;
}

bool Vm::readAddressOperand(size_t offset, uint32_t& value) const {
    // LavaXVM get_vaddr() reads two address bytes for 16-bit programs and
    // three for 24/32-bit ones.
    const size_t width = addressBytes();
    if (offset > code_.size() || code_.size() - offset < width) return false;
    value = static_cast<uint32_t>(code_[offset]) |
            (static_cast<uint32_t>(code_[offset + 1]) << 8);
    if (width == 3) {
        value |= static_cast<uint32_t>(code_[offset + 2]) << 16;
    }
    return true;
}

bool Vm::push(int32_t value) {
    if (esp_ >= stack_.size()) return fail("stack overflow");
    stack_[esp_++] = value;
    return true;
}

bool Vm::pop(int32_t& value) {
    if (esp_ == 0) return fail("stack underflow");
    value = stack_[--esp_];
    return true;
}

bool Vm::readTarget(uint32_t& target) {
    if (!requireBytes(4) || !readU24(eip_ + 1, target)) return fail("truncated branch");
    if (target < kEntryPoint || target >= code_.size()) return fail("branch target out of range");
    return true;
}

bool Vm::resolvePointer(int32_t pointer, size_t& offset) {
    uint32_t address = static_cast<uint32_t>(pointer);
    if (wide()) {
        // LavaXVM for 24/32-bit RAM: bit 31 marks a frame-relative address
        // (0x80000000 + offset); everything else is a plain 24-bit address.
        if ((address & frameTag()) != 0) {
            address += ebp_;
        }
        address &= addressMask();
    } else {
        // A pointer stored in a 2-byte local and read back with PUSH2LV (a
        // signed 16-bit load) arrives sign-extended as 0xFFFFxxxx. That is a
        // plain 16-bit address, not the 0x0080xxxx frame-local tag: only
        // canonical local tags are frame-relative.
        if ((address & 0x800000u) != 0 && (address & 0xffff0000u) != 0xffff0000u) {
            address += ebp_;
        }
        address &= 0xffffu;
    }
    if (address >= data_.size()) return fail("pointer out of range");
    offset = address;
    return true;
}

bool Vm::stringLength(size_t offset, size_t& length) {
    if (offset >= data_.size()) return fail("string pointer out of range");
    size_t end = offset;
    while (end < data_.size() && data_[end] != 0) ++end;
    if (end == data_.size()) return fail("unterminated string in data memory");
    length = end - offset;
    return true;
}

bool Vm::loadData(size_t address, uint8_t size, int32_t& value) {
    if (size != 1 && size != 2 && size != 4) return fail("bad data size");
    if (address > data_.size() || size > data_.size() - address) {
        return fail("data read out of range");
    }
    if (!data_.paged()) {
        const uint8_t* pointer = data_.data() + address;
        if (size == 1) {
            value = pointer[0];
        } else if (size == 2) {
            value = static_cast<int16_t>(readUnaligned16(pointer));
        } else {
            value = static_cast<int32_t>(readUnaligned32(pointer));
        }
    } else if (size == 1) {
        value = data_[address];
    } else if (size == 2) {
        value = static_cast<int16_t>(static_cast<uint16_t>(data_[address]) |
                                     (static_cast<uint16_t>(data_[address + 1]) << 8));
    } else {
        uint32_t raw = static_cast<uint32_t>(data_[address]) |
                       (static_cast<uint32_t>(data_[address + 1]) << 8) |
                       (static_cast<uint32_t>(data_[address + 2]) << 16) |
                       (static_cast<uint32_t>(data_[address + 3]) << 24);
        value = static_cast<int32_t>(raw);
    }
    if (load_hook_) load_hook_(static_cast<uint32_t>(eip_), address, size, value);
    return true;
}

bool Vm::storeData(size_t address, uint8_t size, int32_t value) {
    if (size != 1 && size != 2 && size != 4) return fail("bad data size");
    if (address > data_.size() || size > data_.size() - address) {
        return fail("data write out of range");
    }
    const uint32_t raw = static_cast<uint32_t>(value);
    if (!data_.paged()) {
        uint8_t* pointer = data_.data() + address;
        if (size == 1) {
            pointer[0] = static_cast<uint8_t>(raw);
        } else if (size == 2) {
            writeUnaligned16(pointer, static_cast<uint16_t>(raw));
        } else {
            writeUnaligned32(pointer, raw);
        }
    } else if (size == 1) {
        data_[address] = static_cast<uint8_t>(raw);
    } else if (size == 2) {
        data_[address] = static_cast<uint8_t>(raw);
        data_[address + 1] = static_cast<uint8_t>(raw >> 8);
    } else {
        for (int i = 0; i < 4; ++i) {
            data_[address + i] = static_cast<uint8_t>(raw >> (8 * i));
        }
    }
    if (store_hook_) store_hook_(static_cast<uint32_t>(eip_), address, size, value);
    return true;
}

bool Vm::resolveTaggedAddress(int32_t tagged, size_t& offset, uint8_t& size,
                              uint8_t default_size) {
    const uint32_t value = static_cast<uint32_t>(tagged);
    // LavaXVM c_let(): byte/word/long stores carry the size tag in bits
    // 16..22 (16-bit RAM) or 24..30 (24/32-bit RAM); the frame tag moves from
    // bit 23 to bit 31. See lava.c c_let()/c_cptr()/c_ciptr()/c_clptr().
    if (wide()) {
        switch (value & 0x7000000u) {
        case 0x1000000u: size = 1; break;
        case 0x2000000u: size = 2; break;
        case 0x4000000u: size = 4; break;
        default:
            if (default_size == 0) return false;
            size = default_size;
            break;
        }
    } else {
        switch (value & 0x70000u) {
        case 0x10000u: size = 1; break;
        case 0x20000u: size = 2; break;
        case 0x40000u: size = 4; break;
        default:
            if (default_size == 0) return false; // GVM1 silently skips untagged stores
            size = default_size;
            break;
        }
    }
    uint32_t address = value;
    if ((address & frameTag()) != 0) address += ebp_;
    address &= addressMask();
    if (address >= data_.size()) return fail("data address out of range");
    offset = address;
    return true;
}

bool Vm::dataString(size_t offset, std::string& out) const {
    if (offset >= data_.size()) return false;
    size_t end = offset;
    while (end < data_.size() && data_[end] != 0) ++end;
    if (end >= data_.size()) return false;
    if (!data_.paged()) {
        out.assign(reinterpret_cast<const char*>(data_.data() + offset),
                   end - offset);
        return true;
    }
    out.clear();
    out.reserve(end - offset);
    for (size_t i = offset; i < end; ++i) {
        out.push_back(static_cast<char>(data_[i]));
    }
    return true;
}

int32_t Vm::fileIndex(const std::string& name) const {
    for (size_t i = 0; i < virtual_files_.size(); ++i) {
        if (virtual_files_[i].name == name) return static_cast<int32_t>(i);
    }
    return -1;
}

bool Vm::promoteWritable(size_t index) {
    VirtualFile& file = virtual_files_[index];
    if (file.writable) return true;
    if (file.external != nullptr) {
        file.owned.assign(file.external, file.external + file.external_size);
        file.external = nullptr;
        file.external_size = 0;
    }
    file.writable = true;
    return true;
}

void Vm::addReadOnlyFile(const std::string& name, const uint8_t* data, size_t size) {
    const int32_t index = fileIndex(name);
    if (index >= 0) {
        VirtualFile& file = virtual_files_[static_cast<size_t>(index)];
        file.owned.clear();
        file.external = data;
        file.external_size = size;
        file.writable = false;
        return;
    }
    VirtualFile file;
    file.name = name;
    file.external = data;
    file.external_size = size;
    file.writable = false;
    virtual_files_.push_back(std::move(file));
}

void Vm::setWorkingDirectory(const std::string& path) {
    current_directory_ = path.empty() ? "/" : path;
    if (current_directory_.back() != '/') current_directory_.push_back('/');
}

bool Vm::readVirtualFile(const std::string& name, std::vector<uint8_t>& out) const {
    const int32_t index = fileIndex(name);
    if (index < 0) return false;
    const VirtualFile& file = virtual_files_[static_cast<size_t>(index)];
    const uint8_t* bytes = file.bytes();
    out.assign(bytes, bytes + file.size());
    return true;
}

void Vm::addFile(const std::string& name, std::vector<uint8_t> data) {
    const int32_t index = fileIndex(name);
    if (index >= 0) {
        VirtualFile& file = virtual_files_[static_cast<size_t>(index)];
        file.owned = std::move(data);
        file.external = nullptr;
        file.external_size = 0;
        file.writable = true;
        return;
    }
    VirtualFile file;
    file.name = name;
    file.owned = std::move(data);
    file.writable = true;
    virtual_files_.push_back(std::move(file));
}

void Vm::syncGraphicsBuffer(bool to_graph) {
    // GVM1 mirrors the visible 160x80 frame into GRAPH (mode bit 64) or GBUF.
    // The GRAPH/GBUF layout is a device convention for the 160x80 games; a
    // larger window has no equivalent fixed buffer.
    if (screen_width_ != 160 || screen_height_ != 80) return;
    constexpr size_t kGraph = 34400;
    constexpr size_t kGbuf = 47200;
    constexpr size_t kBytes = 1600; // 160x80 1bpp
    if (!to_graph && kGbuf + kBytes > data_.size()) return;
    if (to_graph && kGraph + kBytes > data_.size()) return;
    if (!data_.paged()) {
        hal_.snapshotViewport(data_.data() + (to_graph ? kGraph : kGbuf));
        return;
    }
    data_block_.resize(kBytes);
    if (!data_.copyOut(to_graph ? kGraph : kGbuf, data_block_.data(), kBytes)) return;
    hal_.snapshotViewport(data_block_.data());
}

bool Vm::formatArguments(size_t format, size_t arg_begin, size_t arg_end,
                         std::string& out, std::vector<ConsoleOp>* ops) {
    size_t arg = arg_begin;
    size_t pos = format;
    const auto emit = [&](uint8_t c) {
        out.push_back(static_cast<char>(c));
        if (ops != nullptr) ops->push_back(ConsoleOp{c, 0, false, false});
    };
    const auto emitHigh = [&](uint8_t c) {
        out.push_back(static_cast<char>(c));
        if (ops != nullptr) ops->push_back(ConsoleOp{c, 0, false, true});
    };
    const auto emitPair = [&](uint8_t lead, uint8_t low) {
        out.push_back(static_cast<char>(lead));
        out.push_back(static_cast<char>(low));
        if (ops != nullptr) ops->push_back(ConsoleOp{lead, low, true, true});
    };
    while (pos < data_.size() && data_[pos] != 0) {
        const uint8_t c = data_[pos++];
        if (c >= 0x80) {
            // LavaXVM c_printf's literal path consumes the next raw format
            // byte as the second half of a double-byte character; c_sprintf
            // just copies literal bytes (and keeps parsing from the next one).
            if (ops == nullptr) {
                emit(c);
                continue;
            }
            uint8_t low = 0;
            if (pos < data_.size() && data_[pos] != 0) {
                low = data_[pos++];
            }
            if (low != 0) {
                emitPair(c, low);
            } else {
                emitHigh(c);
            }
            continue;
        }
        if (c == '%') {
            // LavaXVM fenxi_fmt: the flag/width scan never stops at the first
            // digit run; '0' and '-' before or after the digits both apply.
            bool zero_pad = false;
            bool left_align = false;
            int width = 0;
            while (pos < data_.size()) {
                const char f = static_cast<char>(data_[pos]);
                if (f == '0') {
                    zero_pad = true;
                    ++pos;
                } else if (f == '-') {
                    left_align = true;
                    ++pos;
                } else if (f > '0' && f <= '9') {
                    width = f - '0';
                    ++pos;
                    while (pos < data_.size() && data_[pos] >= '0' &&
                           data_[pos] <= '9') {
                        width = width * 10 + (data_[pos] - '0');
                        ++pos;
                    }
                } else {
                    break;
                }
            }
            if (pos >= data_.size() || data_[pos] == 0) break;
            const uint8_t spec = data_[pos++];
            const auto emitText = [&](const std::string& text) {
                for (const char ch : text) emit(static_cast<uint8_t>(ch));
            };
            const auto pad = [&](const std::string& text) {
                const int length = static_cast<int>(text.size());
                if (width <= 0 || length >= width) {
                    emitText(text);
                    return;
                }
                const int fill = width - length;
                if (left_align) {
                    emitText(text);
                    for (int i = 0; i < fill; ++i) emit(' ');
                } else if (zero_pad) {
                    for (int i = 0; i < fill; ++i) emit('0');
                    emitText(text);
                } else {
                    for (int i = 0; i < fill; ++i) emit(' ');
                    emitText(text);
                }
            };
            if (spec == '%') {
                emit('%');
                continue;
            }
            const bool takes_arg = spec == 'c' || spec == 'd' || spec == 's' ||
                                   spec == 'f';
            if (takes_arg && arg >= arg_end) continue;
            switch (spec) {
            case 'c':
                emit(static_cast<uint8_t>(stack_[arg++] & 0xff));
                break;
            case 'd': {
                const std::string text = std::to_string(stack_[arg++]);
                pad(text);
                break;
            }
            case 's': {
                // LavaXVM c_printf %s: GB pairs are formed inside the string;
                // a trailing lead byte is written alone and still gets the
                // row-end space.
                size_t source = 0;
                if (!resolvePointer(stack_[arg++], source)) return false;
                while (source < data_.size() && data_[source] != 0) {
                    const uint8_t ch = data_[source++];
                    if (ch < 0x80) {
                        emit(ch);
                    } else {
                        uint8_t low = 0;
                        if (source < data_.size() && data_[source] != 0) {
                            low = data_[source++];
                        }
                        if (low != 0) {
                            emitPair(ch, low);
                        } else {
                            emitHigh(ch);
                        }
                    }
                }
                break;
            }
            case 'f': {
                float value = 0.0f;
                const int32_t bits = stack_[arg++];
                std::memcpy(&value, &bits, sizeof value);
                char buffer[64];
                if (((static_cast<uint32_t>(bits) >> 23) & 0xffu) == 0xffu) {
                    std::strcpy(buffer, "error");
                } else {
                    std::snprintf(buffer, sizeof buffer, "%g",
                                  static_cast<double>(value));
                }
                std::string text(buffer);
                // LavaXVM printfloat(): the flag counter skips exactly one
                // character after 'e' + sign (usually the redundant '0' of
                // e+0yy, but unconditionally the first exponent digit).
                const size_t e = text.find('e');
                if (e != std::string::npos && e > 0 && e + 2 < text.size()) {
                    text.erase(e + 2, 1);
                }
                emitText(text);
                break;
            }
            default: // LavaXVM c_printf prints an unknown specifier verbatim
                emit(spec);
                break;
            }
        } else {
            emit(c);
        }
    }
    return true;
}

void Vm::consoleScrollUp() {
    // LavaXVM scr_up(): shift the console up one row and blank the last row.
    const int cpr = curr_cpr_;
    const int rps = curr_rps_;
    if (cpr <= 0 || rps <= 0) return;
    data_.move(text_buffer_, text_buffer_ + static_cast<size_t>(cpr),
               static_cast<size_t>(cpr) * static_cast<size_t>(rps - 1));
    data_.fill(text_buffer_ + static_cast<size_t>(cpr) * static_cast<size_t>(rps - 1),
               0x20, static_cast<size_t>(cpr));
    scr_off_ = static_cast<uint16_t>(cpr * (rps - 1));
    scr_x_ = 0;
    scr_y_ = static_cast<uint8_t>(rps - 1);
}

void Vm::consolePut(uint8_t c) {
    // LavaXVM cout(): write at scr_off, wrap at curr_CPR, scroll at the end.
    const int cpr = curr_cpr_;
    const int rps = curr_rps_;
    if (cpr <= 0 || rps <= 0) return;
    if (scr_y_ >= rps) consoleScrollUp();
    if (c == 0x0d) return;
    if (c == 0x0a) {
        scr_x_ = 0;
        ++scr_y_;
        if (scr_y_ >= rps) consoleScrollUp();
        else scr_off_ = static_cast<uint16_t>(scr_y_ * cpr);
        return;
    }
    if (c == 9) c = 0x20;
    const size_t limit = static_cast<size_t>(cpr) * static_cast<size_t>(rps);
    if (static_cast<size_t>(scr_off_) < limit) data_[text_buffer_ + scr_off_++] = c;
    if (++scr_x_ >= cpr) {
        scr_x_ = 0;
        ++scr_y_;
    }
}

void Vm::printStringToTextLayer(const std::string& text,
                                const std::vector<ConsoleOp>* ops) {
    const int cpr = curr_cpr_;
    if (ops != nullptr) {
        // Replay c_printf's console writes: literal/%s GB pairs and trailing
        // leads get the row-end space; %c and ASCII bytes are single writes.
        for (const ConsoleOp& op : *ops) {
            if (op.high && scr_x_ + 1 >= cpr) consolePut(0x20);
            consolePut(op.b0);
            if (op.pair) consolePut(op.b1);
        }
    } else {
        for (size_t i = 0; i < text.size(); ++i) {
            const uint8_t c = static_cast<uint8_t>(text[i]);
            if (c >= 0x80) { // GB2312 pair: pad first so it does not split a row
                if (scr_x_ + 1 >= cpr) consolePut(0x20);
                consolePut(c);
                const uint8_t low = (i + 1 < text.size())
                                        ? static_cast<uint8_t>(text[++i]) : 0;
                consolePut(low);
            } else {
                consolePut(c);
            }
        }
    }
    redrawTextLayer(0);
    syncGraphicsBuffer(true);
}

void Vm::setConsoleType(int32_t mode) {
    // LavaXVM setscreen(): the grid depends on the logical window, not on a
    // fixed 160x80. Mode 1 (small console) reserves small_left/up/down
    // margins around a 6x13 cell grid; mode 0 tiles 8x16 cells from (0,0).
    screen_type_ = (mode & 0xff) != 0 ? 1 : 0;
    if (screen_type_ != 0) {
        curr_cpr_ = static_cast<uint8_t>(((screen_width_ - 2) / 6) & 0xfe);
        curr_rps_ = static_cast<uint8_t>((screen_height_ - 1) / 13);
        small_left_ = (screen_width_ - curr_cpr_ * 6) / 2;
        small_up_ = (screen_height_ - (curr_rps_ * 13 - 1)) / 2;
        small_down_ = screen_height_ - (curr_rps_ * 13 - 1) - small_up_;
        if (small_left_ < 0) small_left_ = 0;
        if (small_up_ < 0) small_up_ = 0;
        if (small_down_ < 0) small_down_ = 0;
    } else {
        curr_cpr_ = static_cast<uint8_t>(screen_width_ / 8);
        curr_rps_ = static_cast<uint8_t>(screen_height_ / 16);
        small_left_ = 0;
        small_up_ = 0;
        small_down_ = 0;
    }
    scr_x_ = 0;
    scr_y_ = 0;
    scr_off_ = 0;
    const size_t cells = static_cast<size_t>(curr_cpr_) * curr_rps_;
    if (data_.size() > text_buffer_ && cells <= data_.size() - text_buffer_) {
        data_.fill(text_buffer_, 0, cells);
    }
}

void Vm::redrawTextLayer(int32_t mask) {
    // LavaXVM update_lcd_small/large. The small console paints its margins:
    // small_up rows on top, small_down rows at the bottom, a separator row
    // above every text row and small_left side columns; the 8x16 large
    // console tiles the window and paints no background.
    const int columns = curr_cpr_;
    const int rows = curr_rps_;
    const int32_t cell_w = screen_type_ ? 6 : 8;
    const int32_t cell_h = screen_type_ ? 13 : 16;
    const int32_t origin_x = screen_type_ ? small_left_ : 0;
    const int32_t origin_y = screen_type_ ? small_up_ : 0;
    if (screen_type_ != 0) {
        for (int32_t y = 0; y < small_up_; ++y) {
            hal_.fillRect(0, y, screen_width_ - 1, y, 64);
        }
        for (int32_t y = screen_height_ - small_down_; y < screen_height_; ++y) {
            hal_.fillRect(0, y, screen_width_ - 1, y, 64);
        }
        for (int row = 1; row < rows; ++row) {
            const int32_t y = row * 13 + small_up_ - 1;
            hal_.fillRect(0, y, screen_width_ - 1, y, 64);
        }
        for (int32_t i = 0; i < small_left_; ++i) {
            hal_.fillRect(i, 0, i, screen_height_ - 1, 64);
            hal_.fillRect(screen_width_ - 1 - i, 0,
                          screen_width_ - 1 - i, screen_height_ - 1, 64);
        }
    }
    for (int row = 0; row < rows; ++row) {
        // LavaXVM line_mode: a set bit skips that console row.
        const int32_t bit = 128 >> row;
        if ((mask & bit) != 0) continue;
        for (int col = 0; col < columns; ++col) {
            const size_t index = static_cast<size_t>(row) * columns + col;
            const int32_t cell_x = origin_x + col * cell_w;
            const int32_t cell_y = origin_y + row * cell_h;
            uint8_t c = data_[text_buffer_ + index];
            // LavaXVM treats any byte >= 128 as a double-byte lead and reads
            // the next buffer cell even across a row boundary.
            if (c >= 0x80 && index + 1 < static_cast<size_t>(columns) * rows) {
                const uint8_t low = data_[text_buffer_ + index + 1];
                // LavaXVM passes the raw lead/low bytes to font_12x12/16x16,
                // which computes the glyph address with signed arithmetic and
                // may walk into neighbouring font data.
                hal_.textLayerCell(cell_x, cell_y, cell_w, cell_h, true,
                                   static_cast<uint16_t>((c << 8) | low));
                ++col;
            } else {
                if (c == 0) c = 0x20;
                hal_.textLayerCell(cell_x, cell_y, cell_w, cell_h, false, c);
            }
        }
    }
}

bool Vm::injectKey(int32_t key) {
    if (exec_child_) return exec_child_->injectKey(key);
    if (status_ != VmStatus::kWaitingForKey) return false;
    if (!push(key)) return false;
    if (key > 0 && key < static_cast<int32_t>(key_state_.size())) {
        key_state_[key] = 2;
    }
    status_ = VmStatus::kRunning;
    return true;
}

uint8_t Vm::keyState(int32_t code) const {
    if (code <= 0 || code >= static_cast<int32_t>(key_state_.size())) return 0;
    return key_state_[code];
}

uint8_t Vm::keyReported(int32_t code) const {
    if (code <= 0 || code >= static_cast<int32_t>(key_reported_.size())) return 0;
    return key_reported_[code];
}

void Vm::setHeldKeys(const std::vector<int32_t>& codes) {
    std::array<bool, 128> held{};
    for (const int32_t code : codes) {
        if (code > 0 && code < static_cast<int32_t>(held.size())) {
            held[code] = true;
        }
    }
    for (size_t code = 1; code < key_state_.size(); ++code) {
        if (!held[code]) {
            key_physical_[code] = 0;
            key_state_[code] = 0;
            key_reported_[code] = 0;
        } else if (!key_physical_[code]) {
            // Rising edge: a new key-down event becomes the pending key.
            // LavaXVM latches lav_key only while no event is pending
            // (main.c: `if (lav_key<128)`), so presses made while an unread
            // event exists are dropped as events; the physical state still
            // shows through checkkey().
            key_physical_[code] = 1;
            key_state_[code] = 1;
            key_reported_[code] = 1; // diagnostics: this is a new press
            if (pending_key_ == 0) {
                pending_key_ = static_cast<int32_t>(code);
            }
        }
    }
    if (exec_child_) {
        // LavaXVM keeps cur_keyb/lav_key global, so the active nested task
        // sees the same physical keys. Until the child starts (wait_key=3),
        // lavReset() has not cleared the shared key state yet.
        if (exec_child_started_) exec_child_->setHeldKeys(codes);
        if (!exec_child_started_) {
            // wait_key=3: start the child once no key is physically held.
            bool any_held = false;
            for (size_t code = 1; code < key_physical_.size(); ++code) {
                if (key_physical_[code] != 0) {
                    any_held = true;
                    break;
                }
            }
            if (!any_held) {
                exec_child_started_ = true;
                status_ = VmStatus::kRunning;
            }
        } else if (exec_child_->status() == VmStatus::kRunning) {
            status_ = VmStatus::kRunning;
        }
        return;
    }
    if (status_ == VmStatus::kWaitingForKey) {
        if (file_list_active_) {
            // LavaXVM wait_key==2: the file list consumes key presses itself.
            int32_t key = 0;
            if (takePendingKey(key)) {
                key_state_[key] = 2;
                handleFileListKey(key);
            }
            return;
        }
        int32_t pending = 0;
        if (takePendingKey(pending) && push(pending)) {
            key_state_[pending] = 2;
            status_ = VmStatus::kRunning;
        }
    }
}

bool Vm::takePendingKey(int32_t& key) {
    // LavaXVM lav_key: a single pending key; consuming it clears bit 0x80.
    if (pending_key_ == 0) return false;
    key = pending_key_;
    pending_key_ = 0;
    return true;
}

std::string Vm::resolvePath(const std::string& name) const {
    std::string path = name;
    for (char& c : path) {
        if (c == '\\') c = '/';
    }
    if (path.empty()) return path;
    if (path.front() == '/') return path;
    std::string base = current_directory_;
    if (base.empty()) base = "/";
    if (base.back() != '/') base.push_back('/');
    return base + path;
}

bool Vm::directoryExists(const std::string& path) const {
    std::string base = path.empty() ? std::string("/") : path;
    if (base.back() != '/') base.push_back('/');
    if (base == "/") return true;
    if (file_backend_ != nullptr) {
        bool directory = false;
        uint32_t size = 0;
        return file_backend_->statPath(base.substr(0, base.size() - 1),
                                       directory, size) &&
               directory;
    }
    for (const std::string& dir : virtual_dirs_) {
        std::string candidate = dir;
        if (!candidate.empty() && candidate.back() != '/') candidate.push_back('/');
        if (candidate == base || candidate.compare(0, base.size(), base) == 0) {
            return true;
        }
    }
    for (const VirtualFile& file : virtual_files_) {
        if (file.name.compare(0, base.size(), base) == 0) return true;
    }
    return false;
}

std::vector<std::string> Vm::directoryEntries(const std::string& path) const {
    // LavaXVM's file list enumerates immediate entries and skips names longer
    // than 14 characters (get_total_files()).
    std::string base = path.empty() ? std::string("/") : path;
    if (base.back() != '/') base.push_back('/');
    if (file_backend_ != nullptr) {
        std::vector<FileBackend::DirEntry> listing;
        const std::string dir = base == "/" ? base : base.substr(0, base.size() - 1);
        if (!file_backend_->listDir(dir, listing)) return {};
        std::vector<std::string> names;
        for (const FileBackend::DirEntry& entry : listing) {
            if (entry.name.size() > 14) continue;
            names.push_back(entry.name);
        }
        return names;
    }
    std::vector<std::string> entries;
    const auto add = [&](const std::string& full) {
        if (full.size() <= base.size() || full.compare(0, base.size(), base) != 0) {
            return;
        }
        const std::string rest = full.substr(base.size());
        if (rest.empty() || rest.find('/') != std::string::npos) return;
        if (rest.size() > 14) return;
        entries.push_back(rest);
    };
    for (const VirtualFile& file : virtual_files_) add(file.name);
    for (const std::string& dir : virtual_dirs_) add(dir);
    return entries;
}

std::vector<std::pair<std::string, bool>> Vm::directoryEntriesEx(
    const std::string& path) const {
    // LavaXVM's FindFileEx path enumerates every entry (the >14-character
    // cutoff is commented out there) and filters by extension/attributes.
    std::string base = path.empty() ? std::string("/") : path;
    if (base.back() != '/') base.push_back('/');
    if (file_backend_ != nullptr) {
        std::vector<FileBackend::DirEntry> listing;
        const std::string dir = base == "/" ? base : base.substr(0, base.size() - 1);
        if (!file_backend_->listDir(dir, listing)) return {};
        std::vector<std::pair<std::string, bool>> entries;
        for (const FileBackend::DirEntry& entry : listing) {
            entries.emplace_back(entry.name, entry.directory);
        }
        return entries;
    }
    std::vector<std::pair<std::string, bool>> entries;
    const auto add = [&](const std::string& full, bool is_dir) {
        if (full.size() <= base.size() || full.compare(0, base.size(), base) != 0) {
            return;
        }
        const std::string rest = full.substr(base.size());
        if (rest.empty() || rest.find('/') != std::string::npos) return;
        entries.emplace_back(rest, is_dir);
    };
    for (const VirtualFile& file : virtual_files_) add(file.name, false);
    for (const std::string& dir : virtual_dirs_) add(dir, true);
    return entries;
}

std::string Vm::fileListEntry(int32_t index) const {
    if (index == 0) return "..";
    const std::vector<std::string> entries = directoryEntries(current_directory_);
    if (index - 1 >= 0 && index - 1 < static_cast<int32_t>(entries.size())) {
        return entries[static_cast<size_t>(index - 1)];
    }
    return std::string();
}

void Vm::drawFileList() {
    // LavaXVM disp_file(): blank the text console, print one name per row and
    // invert the current row.
    const int columns = curr_cpr_;
    const int rows = curr_rps_;
    if (columns <= 0 || rows <= 0) return;
    data_.fill(text_buffer_, 0x20,
               static_cast<size_t>(columns) * static_cast<size_t>(rows));
    for (int i = 0; i < rows; ++i) {
        const int32_t entry = list_first_file_ + i;
        if (entry >= file_list_total_) break;
        std::string name = fileListEntry(entry);
        if (name.size() > static_cast<size_t>(columns)) name.resize(static_cast<size_t>(columns));
        data_.copyIn(text_buffer_ + static_cast<size_t>(i) * columns,
                     name.data(), name.size());
    }
    redrawTextLayer(0);
    syncGraphicsBuffer(false);
    const int row = list_curr_file_ - list_first_file_;
    if (row >= 0 && row < rows) {
        hal_.fillRect(0, row * 16, screen_width_ - 1, row * 16 + 15, 2 | 64);
    }
}

void Vm::handleFileListKey(int32_t key) {
    // LavaXVM file_list_key() + the wait_key==2 handler in lavRun().
    switch (key) {
    case 0x1b: // ESC cancels
        finishFileList(0, false);
        return;
    case 0x0d: { // Enter selects
        const int32_t result = (list_curr_file_ + 1) + (list_first_file_ << 16);
        finishFileList(result, true);
        return;
    }
    case 29: // F2 (delete) when enabled by SetList
        if ((list_set_ & 0x40) != 0) {
            finishFileList(-1, true);
            return;
        }
        break;
    case 25: // HELP when enabled by SetList
        if ((list_set_ & 0x20) != 0) {
            finishFileList(-2, true);
            return;
        }
        break;
    case 0x14: // up
        if (list_curr_file_ > 0) {
            --list_curr_file_;
            if (list_curr_file_ < list_first_file_) list_first_file_ = list_curr_file_;
            drawFileList();
        }
        return;
    case 0x15: // down
        if (list_curr_file_ + 1 < file_list_total_) {
            ++list_curr_file_;
            if (list_curr_file_ > list_first_file_ + curr_rps_ - 1) {
                list_first_file_ = list_curr_file_ - (curr_rps_ - 1);
            }
            drawFileList();
        }
        return;
    case 0x13: // page up
        if (list_first_file_ >= curr_rps_) {
            list_first_file_ -= curr_rps_;
            list_curr_file_ -= curr_rps_;
        } else if (list_first_file_ > 0) {
            list_curr_file_ -= list_first_file_;
            list_first_file_ = 0;
        }
        drawFileList();
        return;
    case 0x0e: // page down
        if (list_first_file_ + curr_rps_ < file_list_total_) {
            list_first_file_ += curr_rps_;
            list_curr_file_ += curr_rps_;
            if (list_curr_file_ >= file_list_total_) list_curr_file_ = file_list_total_ - 1;
        }
        drawFileList();
        return;
    default:
        return;
    }
}

void Vm::finishFileList(int32_t result, bool write_name) {
    std::string name;
    if (write_name) name = fileListEntry(list_curr_file_);
    if (file_list_address_ < data_.size()) {
        const size_t room = data_.size() - file_list_address_;
        const size_t length = std::min<size_t>(name.size(), room > 0 ? room - 1 : 0);
        if (length > 0) {
            data_.copyIn(file_list_address_, name.data(), length);
        }
        data_[file_list_address_ + length] = 0;
    }
    file_list_active_ = false;
    push(result);
    ++eip_;
    status_ = VmStatus::kRunning;
}

void Vm::resetForLoad() {
#ifdef LAVA_PROFILE
    resetProfile();
#endif
    // Give the program image back to the heap before the next one is loaded:
    // switching between two large games must not need both images at once.
    // A borrowed flash view owns nothing, so this only frees heap images.
    code_.clear();
    // Give the previous program's data area back as well: a 24-bit program
    // may have claimed a large block that the next (16-bit) program should
    // not inherit.
    data_.release();
    auto_paged_ = false;
    ram_bits_ = 16;
    text_buffer_ = kTextBuffer;
    string_buffer_ = kStringBuffer;
    string_buffer_end_ = kStringBufferEnd;
    stack_.fill(0);
    key_state_.fill(0);
    key_reported_.fill(0);
    key_physical_.fill(0);
    pending_key_ = 0;
    virtual_dirs_.clear();
    current_directory_ = "/";
    bgcolor_ = 0;
    fgcolor_ = 15;
    graph_mode_ = 1;
    list_first_file_ = 0;
    list_curr_file_ = 0;
    list_set_ = 0;
    time_base_seconds_ = 0;
    time_origin_ms_ = hal_.millis();
    clock_year_ = 2026;
    clock_month_ = 11;
    clock_day_ = 27;
    clock_weekday_ = 5;
    secret_ = 0;
    file_list_active_ = false;
    file_list_address_ = 0;
    file_list_total_ = 0;
    closeAllFiles();
    exec_child_.reset();
    exec_child_started_ = false;
    attrib_ = 0;
    command_line_.clear();
    host_exec_path_.clear();
    host_exec_args_.clear();
    host_exec_attrib_ = 0;
    exit_code_ = 0;
    last_result_ = 0;
    eip_ = kEntryPoint;
    esp_ = 0;
    ebp_ = 0;
    ebp2_ = 0;
    string_pointer_ = string_buffer_;
    scr_x_ = 0;
    scr_y_ = 0;
    scr_off_ = 0;
    curr_cpr_ = 20;
    curr_rps_ = 5;
    screen_type_ = 0;
    // LavaXVM seeds the generator from rdtsc()|1 at reset.
    rnd_seed_ = hal_.millis() | 1u;
    getchar_consumed_ = false;
    error_.clear();
    status_ = VmStatus::kFinished;
}

void Vm::requestExit(int32_t code) {
    if (status_ != VmStatus::kRunning && status_ != VmStatus::kWaitingForKey) {
        return;
    }
    exit_code_ = code;
    closeAllFiles();
    status_ = VmStatus::kFinished;
}

void Vm::unload() {
    resetForLoad();
    // Drop the virtual filesystem as well: a game that loaded data into it
    // must not keep those buffers alive while the next program runs.
    virtual_files_.clear();
    virtual_files_.shrink_to_fit();
    virtual_dirs_.shrink_to_fit();
    command_line_.clear();
    command_line_.shrink_to_fit();
    error_.clear();
    error_.shrink_to_fit();
    status_ = VmStatus::kFinished;
}

namespace {
// On-card checkpoint written by the firmware around a shell-backed Exec().
// Only the same firmware build restores these files (magic + version), so
// the struct can be written with plain memcpy. Strings follow the header,
// then the VM data area and the interpreter stack.
#pragma pack(push, 1)
struct VmSnapshotHeader {
    char magic[4];
    uint16_t version;
    uint16_t header_size;
    uint32_t data_size;
    uint32_t stack_size;
    uint32_t ram_bits;
    uint32_t eip;
    uint32_t esp;
    uint32_t ebp;
    uint32_t ebp2;
    uint32_t string_pointer;
    int32_t last_result;
    int32_t exit_code;
    int32_t attrib;
    int32_t task_level;
    uint32_t text_buffer;
    uint32_t string_buffer;
    uint32_t string_buffer_end;
    int32_t screen_width;
    int32_t screen_height;
    int32_t small_left;
    int32_t small_up;
    int32_t small_down;
    uint8_t scr_x;
    uint8_t scr_y;
    uint8_t screen_type;
    uint8_t curr_cpr;
    uint8_t curr_rps;
    uint8_t reserved0;
    uint16_t scr_off;
    uint16_t graph_mode;
    uint8_t bgcolor;
    uint8_t fgcolor;
    uint8_t palette[768];
    uint32_t time_base_seconds;
    uint32_t time_origin_ms;
    uint32_t rnd_seed;
    uint16_t clock_year;
    uint8_t clock_month;
    uint8_t clock_day;
    uint8_t clock_weekday;
    uint8_t reserved1[3];
    int32_t list_first_file;
    int32_t list_curr_file;
    uint8_t list_set;
    uint8_t getchar_consumed;
    uint8_t secret;
    uint8_t reserved2;
    uint32_t dir_len;
    uint32_t cmd_len;
    uint32_t dirs_count;
};
#pragma pack(pop)
constexpr uint16_t kVmSnapshotVersion = 1;
constexpr uint32_t kSnapshotMaxDirs = 32;
constexpr uint32_t kSnapshotMaxDirLen = 255;
constexpr uint32_t kSnapshotMaxCmdLen = 512;
} // namespace

bool Vm::saveState(const StateWriter& write) {
    if (!write) return false;
    if (exec_child_) return false; // host Exec() never runs an in-VM child
    // A running program may hold card files; the LavaXVM Exit path closes
    // them, and a restored program reopens what it needs.
    closeAllFiles();
    VmSnapshotHeader header{};
    std::memcpy(header.magic, "LVSP", 4);
    header.version = kVmSnapshotVersion;
    header.header_size = sizeof(header);
    header.data_size = static_cast<uint32_t>(data_.size());
    header.stack_size = static_cast<uint32_t>(stack_.size() * sizeof(int32_t));
    header.ram_bits = ram_bits_;
    header.eip = static_cast<uint32_t>(eip_);
    header.esp = static_cast<uint32_t>(esp_);
    header.ebp = ebp_;
    header.ebp2 = ebp2_;
    header.string_pointer = static_cast<uint32_t>(string_pointer_);
    header.last_result = last_result_;
    header.exit_code = exit_code_;
    header.attrib = attrib_;
    header.task_level = task_level_;
    header.text_buffer = static_cast<uint32_t>(text_buffer_);
    header.string_buffer = static_cast<uint32_t>(string_buffer_);
    header.string_buffer_end = static_cast<uint32_t>(string_buffer_end_);
    header.screen_width = screen_width_;
    header.screen_height = screen_height_;
    header.small_left = small_left_;
    header.small_up = small_up_;
    header.small_down = small_down_;
    header.scr_x = scr_x_;
    header.scr_y = scr_y_;
    header.screen_type = screen_type_;
    header.curr_cpr = curr_cpr_;
    header.curr_rps = curr_rps_;
    header.scr_off = scr_off_;
    header.graph_mode = graph_mode_;
    header.bgcolor = bgcolor_;
    header.fgcolor = fgcolor_;
    std::memcpy(header.palette, palette_.data(), palette_.size());
    header.time_base_seconds = time_base_seconds_;
    header.time_origin_ms = time_origin_ms_;
    header.rnd_seed = rnd_seed_;
    header.clock_year = clock_year_;
    header.clock_month = clock_month_;
    header.clock_day = clock_day_;
    header.clock_weekday = clock_weekday_;
    header.list_first_file = list_first_file_;
    header.list_curr_file = list_curr_file_;
    header.list_set = list_set_;
    header.getchar_consumed = getchar_consumed_ ? 1 : 0;
    header.secret = secret_;
    header.dir_len = static_cast<uint32_t>(current_directory_.size());
    header.cmd_len = static_cast<uint32_t>(command_line_.size());
    header.dirs_count = static_cast<uint32_t>(virtual_dirs_.size());
    if (header.dir_len > kSnapshotMaxDirLen ||
        header.cmd_len > kSnapshotMaxCmdLen ||
        header.dirs_count > kSnapshotMaxDirs) {
        return false;
    }
    auto put = [&](const void* data, size_t count) {
        return write(static_cast<const uint8_t*>(data), count);
    };
    if (!put(&header, sizeof(header))) return false;
    if (header.dir_len != 0 &&
        !put(current_directory_.data(), header.dir_len)) {
        return false;
    }
    if (header.cmd_len != 0 && !put(command_line_.data(), header.cmd_len)) {
        return false;
    }
    for (const std::string& dir : virtual_dirs_) {
        if (dir.size() > kSnapshotMaxDirLen) return false;
        const uint16_t length = static_cast<uint16_t>(dir.size());
        if (!put(&length, sizeof(length))) return false;
        if (length != 0 && !put(dir.data(), length)) return false;
    }
    if (!data_.empty() && !data_.writeTo(put)) return false;
    return put(stack_.data(), stack_.size() * sizeof(int32_t));
}

bool Vm::restoreState(const StateReader& read) {
    if (!read) return fail("snapshot reader missing");
    auto get = [&](void* data, size_t count) {
        return read(static_cast<uint8_t*>(data), count);
    };
    VmSnapshotHeader header{};
    if (!get(&header, sizeof(header))) return fail("snapshot header read failed");
    if (std::memcmp(header.magic, "LVSP", 4) != 0) {
        return fail("bad snapshot magic");
    }
    if (header.version != kVmSnapshotVersion) {
        return fail("snapshot version mismatch");
    }
    if (header.header_size != sizeof(header)) {
        return fail("snapshot header size mismatch");
    }
    if (header.data_size != data_.size()) {
        return fail("snapshot data size mismatch");
    }
    if (header.stack_size != stack_.size() * sizeof(int32_t)) {
        return fail("snapshot stack size mismatch");
    }
    if (header.ram_bits != ram_bits_) {
        return fail("snapshot ram width mismatch");
    }
    if (header.dir_len > kSnapshotMaxDirLen ||
        header.cmd_len > kSnapshotMaxCmdLen ||
        header.dirs_count > kSnapshotMaxDirs) {
        return fail("snapshot string table too large");
    }
    // Reject corrupted checkpoints before they can redirect the interpreter.
    if (header.eip > code_.size()) return fail("snapshot eip out of range");
    if (header.esp > stack_.size()) return fail("snapshot esp out of range");
    if (header.text_buffer >= data_.size() ||
        header.string_buffer >= data_.size() ||
        header.string_buffer_end > data_.size() ||
        header.string_buffer_end < header.string_buffer) {
        return fail("snapshot system arena out of range");
    }
    if (header.screen_width < 160 || header.screen_width > 320 ||
        header.screen_height < 80 || header.screen_height > 240) {
        return fail("snapshot screen size out of range");
    }
    std::string directory(header.dir_len, '\0');
    std::string command_line(header.cmd_len, '\0');
    if (header.dir_len != 0 && !get(&directory[0], header.dir_len)) {
        return fail("snapshot directory read failed");
    }
    if (header.cmd_len != 0 && !get(&command_line[0], header.cmd_len)) {
        return fail("snapshot command line read failed");
    }
    std::vector<std::string> dirs;
    dirs.reserve(header.dirs_count);
    for (uint32_t i = 0; i < header.dirs_count; ++i) {
        uint16_t length = 0;
        if (!get(&length, sizeof(length))) {
            return fail("snapshot directory table read failed");
        }
        if (length > kSnapshotMaxDirLen) {
            return fail("snapshot directory entry too long");
        }
        std::string dir(length, '\0');
        if (length != 0 && !get(&dir[0], length)) {
            return fail("snapshot directory entry read failed");
        }
        dirs.push_back(std::move(dir));
    }
    if (!data_.empty() && !data_.readFrom(get)) {
        return fail("snapshot data read failed");
    }
    if (!get(stack_.data(), stack_.size() * sizeof(int32_t))) {
        return fail("snapshot stack read failed");
    }
    eip_ = header.eip;
    esp_ = header.esp;
    ebp_ = header.ebp;
    ebp2_ = header.ebp2;
    string_pointer_ = header.string_pointer;
    last_result_ = header.last_result;
    exit_code_ = header.exit_code;
    attrib_ = header.attrib;
    task_level_ = header.task_level;
    text_buffer_ = header.text_buffer;
    string_buffer_ = header.string_buffer;
    string_buffer_end_ = header.string_buffer_end;
    screen_width_ = header.screen_width;
    screen_height_ = header.screen_height;
    small_left_ = header.small_left;
    small_up_ = header.small_up;
    small_down_ = header.small_down;
    scr_x_ = header.scr_x;
    scr_y_ = header.scr_y;
    screen_type_ = header.screen_type;
    curr_cpr_ = header.curr_cpr;
    curr_rps_ = header.curr_rps;
    scr_off_ = header.scr_off;
    graph_mode_ = header.graph_mode;
    bgcolor_ = header.bgcolor;
    fgcolor_ = header.fgcolor;
    std::memcpy(palette_.data(), header.palette, palette_.size());
    time_base_seconds_ = header.time_base_seconds;
    time_origin_ms_ = header.time_origin_ms;
    rnd_seed_ = header.rnd_seed;
    clock_year_ = header.clock_year;
    clock_month_ = header.clock_month;
    clock_day_ = header.clock_day;
    clock_weekday_ = header.clock_weekday;
    list_first_file_ = header.list_first_file;
    list_curr_file_ = header.list_curr_file;
    list_set_ = header.list_set;
    getchar_consumed_ = header.getchar_consumed != 0;
    secret_ = header.secret;
    current_directory_ = std::move(directory);
    command_line_ = std::move(command_line);
    virtual_dirs_ = std::move(dirs);
    if (!hal_.setScreenSize(screen_width_, screen_height_)) {
        return fail("resume screen buffer allocation failed");
    }
    pushGraphState();
    pushPalette();
    error_.clear();
    status_ = VmStatus::kRunning;
    return true;
}

bool Vm::resumeHostExec(int32_t code) {
    host_exec_path_.clear();
    host_exec_args_.clear();
    host_exec_attrib_ = 0;
    error_.clear();
    status_ = VmStatus::kRunning;
    return push(code);
}

bool Vm::load(const uint8_t* data, size_t size) {
    if (data == nullptr) {
        resetForLoad();
        return fail("null program");
    }
    std::vector<uint8_t> program(data, data + size);
    return load(std::move(program));
}

bool Vm::load(std::vector<uint8_t>&& program) {
    resetForLoad();
    if (program.size() <= kEntryPoint) return fail("program too short");
    code_.own(std::move(program));
    return loadImage();
}

bool Vm::loadView(const uint8_t* data, size_t size) {
    resetForLoad();
    if (data == nullptr) return fail("null program");
    if (size <= kEntryPoint) return fail("program too short");
    code_.borrow(data, size);
    return loadImage();
}

bool Vm::loadImage() {
    if (code_.size() <= kEntryPoint) return fail("program too short");
    const uint8_t* data = code_.data();
    if (data[0] != 'L' || data[1] != 'A' || data[2] != 'V' || data[3] != 0x12) {
        return fail("unsupported signature");
    }
    // LavaXVM lavReset() header interpretation: byte 8 holds the flags
    // (0x10 = 32-bit RAM, 0x80 = 24-bit RAM, 0x60 = colour depth,
    // 0x01 = pen input), byte 9 is width>>4 and byte 10 is height>>4,
    // each clamped to the smallest/largest supported window (160..320 x
    // 80..240). lc emits zeros when no #width/#height is present, which the
    // clamps resolve to the default 160x80 screen.
    const uint8_t flags = data[8];
    int32_t width = static_cast<int32_t>(data[9]) << 4;
    int32_t height = static_cast<int32_t>(data[10]) << 4;
    if (width < 160) width = 160;
    if (width > 320) width = 320;
    if (height < 80) height = 80;
    if (height > 240) height = 240;
    // LavaXVM lavReset(): byte 8 selects the address width before anything
    // else. 0x10 = 32-bit RAM, 0x80 = 24-bit RAM, neither = 16-bit.
    ram_bits_ = (flags & 0x10) != 0 ? 32 : ((flags & 0x80) != 0 ? 24 : 16);
    // LavaXVM Adjust_Window(): every window in the 160..320 x 80..240 range
    // is valid. The HAL maps it onto the 240x135 panel.
    if (deferred_screen_) {
        // The editor needs its data area before the 320x240 screen buffers
        // fragment the heap. If buffers of the same size are already present
        // (e.g. resuming from a 320x240 program), keep them; otherwise free
        // them now and let the restart path allocate after the data area.
        screen_width_ = width;
        screen_height_ = height;
        if (!hal_.hasScreenSize(width, height)) {
            if (!hal_.setHeadless(true)) {
                return fail("deferred screen setup failed");
            }
        }
    } else if (headless_load_) {
        // Tools (the on-device compiler) never draw: skip the framebuffers.
        // Keep the default logical text grid for the console syscalls.
        screen_width_ = 160;
        screen_height_ = 80;
        if (!hal_.setHeadless(true)) return fail("headless setup failed");
    } else {
        screen_width_ = width;
        screen_height_ = height;
        hal_.setHeadless(false);
        if (!hal_.setScreenSize(screen_width_, screen_height_)) {
            return fail("screen buffer allocation failed");
        }
    }

    // Size the VM data area for the program's address width. 16-bit programs
    // keep the established 72 KiB window (64 KiB plus FLM headroom); 24/32-bit
    // programs get as much as the host can spare, bounded like the reference
    // (which hands out a 2 MB lRam). The host reports the largest allocatable
    // block through Hal::freeMemory(); 0 means "unknown" (host tests), in
    // which case a fixed default is used.
    //
    // Automatic paging: when the requested area does not fit in one contiguous
    // block but the total free heap is large enough, the VM allocates the same
    // logical area as separate 4 KiB page frames. This keeps program-visible
    // layout and stack addresses unchanged while removing the largest-block
    // requirement. Explicit setPagedData()/PAGEDATA still overrides the size.
    size_t data_bytes = kDataSize;
    size_t contiguous_need = data_bytes;
    size_t auto_reserve = 0;
    const char* data_error = "not enough memory for VM data";
    const size_t paged_bytes = paged_data_bytes_;
    const size_t paged_page = paged_data_page_size_;
    paged_data_bytes_ = 0;
    auto_paged_ = false;
    const size_t largest = hal_.freeMemory();
    const size_t total = hal_.totalFreeMemory();
    bool use_paged = paged_bytes != 0;
    if (paged_bytes != 0) {
        // Explicit paged data bypasses the maxalloc-reserve profiles: the
        // frames are allocated separately, so only the total free heap
        // matters (enforced lazily by the page allocator).
        data_bytes = paged_bytes;
        const size_t minimum = wide() ? 0x2000u : (kStringBufferEnd + 1u);
        if (data_bytes < minimum || data_bytes > (4u << 20)) {
            return fail("invalid paged data size");
        }
    } else if (wide()) {
        if (menu_load_) {
            // The shared-theme launcher parses tags and pinyin input, so
            // it needs a fixed 24 KiB area. Keeping the area fixed avoids
            // the maxalloc-reserve requirement, which repeated 320x240 menu
            // and 160x80 game transitions can no longer satisfy after the
            // large screen buffers fragment the heap.
            data_bytes = kMenuDataSize;
            contiguous_need = data_bytes + 4096;
            auto_reserve = 4096;
            data_error = "not enough memory for menu data";
        } else if (lavac_load_) {
            // The embedded compiler's SETSP is 100,661 and the fixed area
            // below was the one validated on the device. Without this branch
            // the freed 110 KB code image would simply be reassigned to the
            // data area by the maxalloc-reserve profile below.
            data_bytes = kLavacDataSize;
            contiguous_need = data_bytes;
            auto_reserve = headless_load_ ? kHeadlessReserve : kDataReserve;
            data_error = "not enough memory for lavac data";
        } else if (editor_load_) {
            data_bytes = kEditorDataSize;
            contiguous_need = data_bytes;
            auto_reserve = headless_load_ ? kHeadlessReserve : kDataReserve;
            data_error = "not enough memory for editor data";
        } else if (dictionary_load_) {
            data_bytes = kDictionaryDataSize;
            contiguous_need = data_bytes;
            auto_reserve = headless_load_ ? kHeadlessReserve : kDataReserve;
            data_error = "not enough memory for dictionary data";
        } else {
            const size_t reserve = headless_load_ ? kHeadlessReserve : kDataReserve;
            data_error = "not enough memory for 24/32-bit program";
            if (largest == 0) {
                data_bytes = kDefaultDataSizeWide;
            } else if (total != 0) {
                // With paging available, total free heap is the useful
                // budget: data can span several smaller free blocks. Leave
                // the same runtime reserve as the contiguous profile.
                if (total <= reserve) {
                    return fail(data_error);
                }
                data_bytes = total - reserve;
                if (data_bytes > kMaxDataSizeWide) data_bytes = kMaxDataSizeWide;
                if (data_bytes < kMinDataSizeWide) {
                    return fail(data_error);
                }
            } else {
                if (largest <= reserve) {
                    return fail(data_error);
                }
                data_bytes = largest - reserve;
                if (data_bytes > kMaxDataSizeWide) data_bytes = kMaxDataSizeWide;
                if (data_bytes < kMinDataSizeWide) {
                    return fail(data_error);
                }
            }
            contiguous_need = data_bytes;
            auto_reserve = 0; // total - reserve already leaves the reserve
        }
    } else {
        // The 16-bit data area used to be a static array; it is now allocated
        // per program so the heap stays available between programs. Fail
        // cleanly instead of aborting when a large program + framebuffers
        // leave no contiguous block.
        contiguous_need = data_bytes + 16384;
        auto_reserve = 16384;
        data_error = "not enough memory for VM data";
    }
    if (!use_paged && largest != 0) {
        if (largest >= contiguous_need) {
            // Keep the existing contiguous path and its exact allocator
            // behavior whenever it fits.
        } else if (total != 0 && total >= data_bytes + auto_reserve) {
            use_paged = true;
        } else {
            return fail(data_error);
        }
    }
    if (use_paged) {
        const size_t page = paged_bytes != 0 ? paged_page : 4096;
        if (!data_.assignPaged(data_bytes, page)) {
            return fail("not enough memory for paged data");
        }
        auto_paged_ = paged_bytes == 0;
    } else {
        data_.assign(data_bytes, 0);
    }
    // System arenas follow the program's address width. Wide programs use the
    // reference's low system area (TextBuffer 0x1400, string stack
    // 0x1c00..0x2000) so 0x2000.. is free for program data.
    if (wide()) {
        text_buffer_ = kTextBufferWide;
        string_buffer_ = kStringBufferWide;
        string_buffer_end_ = kStringBufferEndWide;
    } else {
        text_buffer_ = kTextBuffer;
        string_buffer_ = kStringBuffer;
        string_buffer_end_ = kStringBufferEnd;
    }
    string_pointer_ = string_buffer_;

    // lavReset(): graph mode from the header flags, default colours and the
    // mode's palette; the visible buffer is cleared (SetSBuffer()).
    if ((flags & 0x60) == 0x40) {
        graph_mode_ = 4;
        fgcolor_ = 15;
    } else if ((flags & 0x60) == 0x60) {
        graph_mode_ = 8;
        fgcolor_ = 255;
    } else {
        graph_mode_ = 1;
        fgcolor_ = 15;
    }
    bgcolor_ = 0;
    palette_.fill(0);
    resetPalette();
    pushGraphState();
    pushPalette();
    // lavReset() only clears the screen for the top-level task (SetSBuffer).
    if (task_level_ == 0) hal_.clearVisible();
    // lavReset() ends with setscreen(0).
    setConsoleType(0);

    status_ = VmStatus::kRunning;
    return true;
}

void Vm::resetPalette() {
    // LavaXVM screen.c SetPalette(): entry 255 is black, then the palette for
    // the current graph mode is generated.
    palette_[255 * 3] = 0;
    palette_[255 * 3 + 1] = 0;
    palette_[255 * 3 + 2] = 0;
    if (graph_mode_ == 4) {
        for (int i = 0; i < 16; ++i) {
            const uint8_t value = static_cast<uint8_t>((15 - i) * 0x11);
            palette_[i * 3] = value;
            palette_[i * 3 + 1] = value;
            palette_[i * 3 + 2] = value;
        }
    } else if (graph_mode_ == 8) {
        static const uint8_t lv9[] = {0, 0x20, 0x40, 0x60, 0x80,
                                      0xa0, 0xc0, 0xe0, 0xff};
        static const uint8_t lv5[] = {0, 0x40, 0x80, 0xc0, 0xff};
        palette_[0] = 0;
        palette_[1] = 0;
        palette_[2] = 0;
        palette_[255 * 3] = 255;
        palette_[255 * 3 + 1] = 255;
        palette_[255 * 3 + 2] = 255;
        for (int i = 0; i < 225; ++i) {
            const int entry = i + 16;
            palette_[entry * 3] = lv5[(i / 5) % 5];
            palette_[entry * 3 + 1] = lv9[i / 25];
            palette_[entry * 3 + 2] = lv5[i % 5];
        }
    } else {
        // Platform display palette for the 2-colour mode: the reference's
        // non-GRAY palette is green-on-black; the Cardputer port keeps the
        // validated white-background/black-ink look.
        palette_[0] = 255;
        palette_[1] = 255;
        palette_[2] = 255;
        palette_[3] = 0;
        palette_[4] = 0;
        palette_[5] = 0;
    }
}

VmStatus Vm::stepExecChild() {
    // LavaXVM c_exec() sets wait_key=3: the child task starts only after every
    // physical key has been released (lavReset clears the shared key state).
    if (!exec_child_started_) {
        bool held = false;
        for (size_t code = 1; code < key_physical_.size(); ++code) {
            if (key_physical_[code] != 0) {
                held = true;
                break;
            }
        }
        if (held) {
            status_ = VmStatus::kRunning;
            return status_;
        }
        exec_child_started_ = true;
        // lavReset() on task start clears the shared key state.
        exec_child_->setHeldKeys({});
    }
    const VmStatus child_status = exec_child_->step();
    switch (child_status) {
    case VmStatus::kFinished: {
        const int32_t code = exec_child_->exit_code_;
        absorbFileSystem(*exec_child_);
        // LavaXVM c_exit() closes every open file handle before returning to
        // the parent task; the handle table is global, so the parent's open
        // files are closed too. Load_Palette()/Adjust_Window restore the
        // parent's graph state afterwards.
        closeAllFiles();
        if (!headless_load_) hal_.setScreenSize(screen_width_, screen_height_);
        pushGraphState();
        pushPalette();
        exec_child_.reset();
        exec_child_started_ = false;
        if (!push(code)) return status_;
        status_ = VmStatus::kRunning;
        return status_;
    }
    case VmStatus::kError:
        fail("exec child: " + exec_child_->error());
        return status_;
    case VmStatus::kWaitingForKey:
        status_ = VmStatus::kWaitingForKey;
        return status_;
    default:
        status_ = VmStatus::kRunning;
        return status_;
    }
}

void Vm::absorbFileSystem(Vm& child) {
    // Files created or rewritten by the nested task persist in the shared
    // virtual filesystem, like files a LavaXVM child writes to disk.
    for (VirtualFile& file : child.virtual_files_) {
        if (!file.writable) continue;
        int32_t index = fileIndex(file.name);
        if (index < 0) {
            VirtualFile copy;
            copy.name = file.name;
            copy.owned = std::move(file.owned);
            copy.writable = true;
            virtual_files_.push_back(std::move(copy));
        } else {
            VirtualFile& target = virtual_files_[static_cast<size_t>(index)];
            if (!promoteWritable(static_cast<size_t>(index))) continue;
            target.owned = std::move(file.owned);
        }
    }
}

bool Vm::flmDecode(int32_t source, int32_t object) {
    // LavaXVM FlmDecode(): 16-bit start addresses, then free-running offsets.
    const int64_t start = static_cast<uint32_t>(source) & addressMask();
    int64_t src = start;
    int64_t obj = static_cast<uint32_t>(object) & addressMask();
    auto readByte = [&](int64_t address, uint8_t& value) -> bool {
        if (address < 0 || address >= static_cast<int64_t>(data_.size())) {
            return fail("flm decode address out of range");
        }
        value = data_[static_cast<size_t>(address)];
        return true;
    };
    auto writeByte = [&](int64_t address, uint8_t value) -> bool {
        if (address < 0 || address >= static_cast<int64_t>(data_.size())) {
            return fail("flm decode address out of range");
        }
        data_[static_cast<size_t>(address)] = value;
        return true;
    };
    uint8_t low = 0;
    uint8_t high = 0;
    if (!readByte(src, low) || !readByte(src + 1, high)) return false;
    const uint16_t header = static_cast<uint16_t>(low) |
                            (static_cast<uint16_t>(high) << 8);
    const int type = (header >> 13) & 7;
    const int length = header & 0x1fff;
    const int64_t end = start + length;
    src = start + 2;
    if (type == 0) {
        if (length < 2) return true; // LavaXVM copies a negative size: no-op
        for (int i = 0; i < length - 2; ++i) {
            uint8_t value = 0;
            if (!readByte(src + i, value)) return false;
            if (!writeByte(obj + i, value)) return false;
        }
        return true;
    }
    if (type != 1 && type != 2) return true; // other types leave memory alone
    while (src < end) {
        uint8_t block = 0;
        if (!readByte(src++, block)) return false;
        int count = block & 0x3f;
        if (count == 0) count = 64;
        if (block < 64) {
            if (type == 2) {
                // LavaXVM leaves the destination untouched and only advances.
                obj += count;
            } else {
                for (int i = 0; i < count; ++i) {
                    if (!writeByte(obj++, 0)) return false;
                }
            }
        } else if (block < 128) {
            for (int i = 0; i < count; ++i) {
                uint8_t value = 0;
                if (type == 2) {
                    if (!readByte(obj, value)) return false;
                    if (!writeByte(obj++, static_cast<uint8_t>(value + 0xff))) return false;
                } else {
                    if (!writeByte(obj++, 0xff)) return false;
                }
            }
        } else if (block < 192) {
            for (int i = 0; i < count; ++i) {
                uint8_t value = 0;
                if (!readByte(src++, value)) return false;
                if (type == 2) {
                    uint8_t existing = 0;
                    if (!readByte(obj, existing)) return false;
                    value = static_cast<uint8_t>(value + existing);
                }
                if (!writeByte(obj++, value)) return false;
            }
        } else {
            uint8_t value = 0;
            if (!readByte(src++, value)) return false;
            for (int i = 0; i < count; ++i) {
                if (type == 2) {
                    uint8_t existing = 0;
                    if (!readByte(obj, existing)) return false;
                    if (!writeByte(obj++, static_cast<uint8_t>(value + existing))) return false;
                } else {
                    if (!writeByte(obj++, value)) return false;
                }
            }
        }
    }
    return true;
}

bool Vm::py2gb(int32_t position, int32_t source, int32_t object, uint32_t& result) {
    constexpr size_t kPyTxtOfs = 0x3c9e;
    constexpr size_t kPyHzIdxOfs = 0x395a;
    constexpr size_t kPyHzDatOfs = 0;
    constexpr int kMaxSeqNo = 416;
    constexpr int kOnceRead = 9;
    constexpr uint32_t kInvalid = 0xffffffffu;
    const uint32_t pos = static_cast<uint32_t>(position);
    const int64_t input = static_cast<uint32_t>(source) & addressMask();
    const int64_t output = static_cast<uint32_t>(object) & addressMask();
    auto tableByte = [](size_t offset) -> uint8_t {
        return offset < kPinyinTableSize ? kPinyinTable[offset] : 0;
    };
    if (input < 0 || input >= static_cast<int64_t>(data_.size()) ||
        data_[static_cast<size_t>(input)] == 0) {
        result = kInvalid;
        return true;
    }
    // py2gb.c get_seq_no(): lower-case the first six bytes and binary-search
    // the 6-byte pinyin text table.
    char input_string[10];
    int i = 0;
    for (; i < 6; ++i) {
        uint8_t ch = static_cast<uint8_t>(data_[static_cast<size_t>(input + i)]);
        input_string[i] = static_cast<char>(ch == 0 ? 0 : (ch | 0x20));
        if (ch == 0) break;
    }
    input_string[i] = '\0';
    uint16_t seqno = 0xffff;
    int top = 0;
    int bottom = kMaxSeqNo;
    while (top <= bottom) {
        const int mid = (top + bottom) / 2;
        const size_t offset = kPyTxtOfs + 6u * static_cast<size_t>(mid);
        int compare = 0;
        for (int k = 0; k < 6; ++k) {
            const char a = input_string[k];
            const char b = static_cast<char>(tableByte(offset + static_cast<size_t>(k)));
            if (a != b) {
                compare = (static_cast<unsigned char>(a) <
                           static_cast<unsigned char>(b))
                              ? -1
                              : 1;
                break;
            }
            if (a == 0) break;
        }
        if (compare == 0) {
            seqno = static_cast<uint16_t>(mid);
            break;
        }
        if (compare > 0) top = mid + 1;
        else bottom = mid - 1;
    }
    if (seqno == 0xffff) {
        result = kInvalid;
        return true;
    }
    const size_t index_offset = kPyHzIdxOfs + 2u * seqno;
    const uint16_t gb_index0 = static_cast<uint16_t>(
        tableByte(index_offset) | (tableByte(index_offset + 1) << 8));
    const uint16_t gb_index1 = static_cast<uint16_t>(
        tableByte(index_offset + 2) | (tableByte(index_offset + 3) << 8));
    const uint16_t sum = static_cast<uint16_t>((gb_index1 - gb_index0) >> 1);
    if (pos >= sum) {
        result = kInvalid;
        return true;
    }
    const size_t data_offset =
        kPyHzDatOfs + gb_index0 + (static_cast<size_t>(pos) << 1);
    const uint16_t count = static_cast<uint16_t>(
        (sum - pos >= kOnceRead) ? kOnceRead : (sum - pos));
    if (output + 2 * static_cast<int64_t>(count) >=
        static_cast<int64_t>(data_.size())) {
        return fail("py2gb output out of range");
    }
    for (uint16_t k = 0; k < count; ++k) {
        data_[static_cast<size_t>(output) + 2u * k] = tableByte(data_offset + 2u * k);
        data_[static_cast<size_t>(output) + 2u * k + 1] =
            tableByte(data_offset + 2u * k + 1);
    }
    data_[static_cast<size_t>(output) + 2u * count] = 0;
    result = static_cast<uint32_t>(count) | (static_cast<uint32_t>(sum) << 16);
    return true;
}

VmStatus Vm::step() {
    if (exec_child_) return stepExecChild();
    if (status_ != VmStatus::kRunning) return status_;
    if (!requireBytes(1)) return status_;

    const uint8_t opcode = code_[eip_];
#ifdef LAVA_PROFILE
    ++opcode_counts_[opcode];
    ++eip_buckets_[(static_cast<uint32_t>(eip_) >> 8) & 1023u];
    ++profile_steps_;
#endif
    if (step_hook_) step_hook_(static_cast<uint32_t>(eip_), opcode);
    switch (opcode) {
    case 0: // NOP
        ++eip_;
        break;
    case 60: { // set_sp (LavaXVM set_sp): 2- or 3-byte local stack pointer
        uint32_t value = 0;
        if (!readAddressOperand(eip_ + 1, value)) {
            fail("truncated instruction");
            break;
        }
        ebp_ = value;
        ebp2_ = value;
        eip_ += 1 + addressBytes();
        break;
    }
    case 61: { // call (LavaXVM c_call)
        uint32_t target;
        if (!readTarget(target)) break;
        eip_ += 4;
        // Frame slot: 4 bytes of return eip, then the saved base pointer
        // (2 bytes for 16-bit RAM, 3 bytes for 24/32-bit RAM). The high byte
        // of the return address is always zero, so the bp bytes at +3.. fit
        // in the same slot.
        const size_t bp_bytes = wide() ? 3 : 2;
        if (static_cast<size_t>(ebp2_) + 3 + bp_bytes > data_.size()) {
            fail("frame pointer out of range");
            break;
        }
        data_.copyIn(ebp2_, &eip_, 4);
        data_.copyIn(ebp2_ + 3, &ebp_, bp_bytes);
        ebp_ = ebp2_;
        eip_ = target;
        break;
    }
    case 62: { // function (LavaXVM add_bp)
        uint32_t frame_offset = 0;
        if (!readAddressOperand(eip_ + 1, frame_offset) || !requireBytes(2 + addressBytes())) {
            fail("truncated instruction");
            break;
        }
        const uint8_t argument_count = code_[eip_ + 1 + addressBytes()];
        last_func_argc_ = argument_count;
        last_func_frame_ = static_cast<int32_t>(ebp_);
        for (size_t s = 0; s < 4; ++s) last_func_slots_[s] = 0;
        for (uint8_t s = 0; s < argument_count && s < 4; ++s) {
            last_func_slots_[s] = esp_ > s ? stack_[esp_ - 1 - s] : 0;
        }
        ebp2_ = ebp2_ + frame_offset;
        // LavaXVM add_bp(): the first local/argument slot is at bp+5 for
        // 16-bit RAM, bp+6 for 24-bit RAM and bp+8 for 32-bit RAM (lc's
        // #bigram emits the 32-bit flag and uses tvar_addr = 8).
        const size_t arg_base = wide() ? (ram_bits_ == 32 ? 8 : 6) : 5;
        if (argument_count) {
            if (esp_ < argument_count) {
                fail("function argument underflow");
                break;
            }
            esp_ -= argument_count;
            const size_t argument_bytes = static_cast<size_t>(argument_count) * 4;
            if (static_cast<size_t>(ebp_) + arg_base + argument_bytes > data_.size()) {
                fail("function arguments out of range");
                break;
            }
            data_.copyIn(ebp_ + arg_base, stack_.data() + esp_,
                         argument_bytes);
        }
        eip_ += 1 + addressBytes() + 1;
        break;
    }
    case 63: { // return (LavaXVM sub_bp)
        ebp2_ = ebp_;
        const size_t bp_bytes = wide() ? 3 : 2;
        if (static_cast<size_t>(ebp2_) + 3 + bp_bytes > data_.size()) {
            fail("return frame out of range");
            break;
        }
        uint32_t saved_bp = 0;
        data_.copyOut(ebp2_ + 3, &saved_bp, bp_bytes);
        ebp_ = saved_bp;
        uint32_t return_eip = 0;
        data_.copyOut(ebp2_, &return_eip, 4);
        return_eip &= 0xffffff;
        if (return_eip < kEntryPoint || return_eip >= code_.size()) {
            fail("return target out of range");
            break;
        }
        eip_ = return_eip;
        break;
    }
    case 64: // good_exit: LavaXVM pushes 0 and exits
        exit_code_ = 0;
        closeAllFiles();
        status_ = VmStatus::kFinished;
        break;
    case 1: { // push1b
        if (!requireBytes(2)) break;
        if (!push(code_[eip_ + 1])) break;
        eip_ += 2;
        break;
    }
    case 2: { // push2b, signed little-endian
        if (!requireBytes(3)) break;
        const uint16_t raw = static_cast<uint16_t>(code_[eip_ + 1]) |
                             (static_cast<uint16_t>(code_[eip_ + 2]) << 8);
        if (!push(static_cast<int16_t>(raw))) break;
        eip_ += 3;
        break;
    }
    case 3: { // push4b, signed little-endian
        if (!requireBytes(5)) break;
        const uint32_t raw = static_cast<uint32_t>(code_[eip_ + 1]) |
                             (static_cast<uint32_t>(code_[eip_ + 2]) << 8) |
                             (static_cast<uint32_t>(code_[eip_ + 3]) << 16) |
                             (static_cast<uint32_t>(code_[eip_ + 4]) << 24);
        if (!push(static_cast<int32_t>(raw))) break;
        eip_ += 5;
        break;
    }
    case 69: case 70: case 71: case 72: case 73: case 74: case 75:
    case 76: case 77: case 78: case 79: case 80: case 81: { // immediate operations
        if (!requireBytes(3)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        const int32_t immediate = static_cast<int16_t>(
            static_cast<uint16_t>(code_[eip_ + 1]) |
            (static_cast<uint16_t>(code_[eip_ + 2]) << 8));
        int32_t& top = stack_[esp_ - 1];
        switch (opcode) {
        case 69: top = static_cast<int32_t>(static_cast<int64_t>(top) + immediate); break;
        case 70: top = static_cast<int32_t>(static_cast<int64_t>(top) - immediate); break;
        case 71: top = static_cast<int32_t>(static_cast<int64_t>(top) * immediate); break;
        case 72:
            if (immediate == 0) { badExit("division by zero"); break; }
            top = static_cast<int32_t>(static_cast<int64_t>(top) / immediate);
            break;
        case 73:
            if (immediate == 0) { badExit("division by zero"); break; }
            top = static_cast<int32_t>(static_cast<int64_t>(top) % immediate);
            break;
        case 74:
            // LavaXVM cal_qlshift has no negative check: the source's
            // `a1 <<= a3` wraps on x86 (count & 31).
            top = static_cast<int32_t>(static_cast<uint32_t>(top) << (immediate & 31));
            break;
        case 75:
            top = static_cast<int32_t>(static_cast<uint32_t>(top) >> (immediate & 31));
            break;
        case 76: top = (top == immediate) ? -1 : 0; break;
        case 77: top = (top != immediate) ? -1 : 0; break;
        case 78: top = (top > immediate) ? -1 : 0; break;
        case 79: top = (top < immediate) ? -1 : 0; break;
        case 80: top = (top >= immediate) ? -1 : 0; break;
        case 81: top = (top <= immediate) ? -1 : 0; break;
        default: break;
        }
        if (status_ != VmStatus::kRunning) break;
        eip_ += 3;
        break;
    }
    case 0x41: { // init: copy inline bytes into VM data memory
        const size_t ab = addressBytes();
        if (!requireBytes(1 + ab + 2)) break;
        uint32_t destination = 0;
        readAddressOperand(eip_ + 1, destination);
        const uint16_t length = static_cast<uint16_t>(code_[eip_ + 1 + ab]) |
                                (static_cast<uint16_t>(code_[eip_ + 2 + ab]) << 8);
        if (length > code_.size() - eip_ - (1 + ab + 2)) {
            fail("truncated init block");
            break;
        }
        if (destination > data_.size() || length > data_.size() - destination) {
            fail("init block out of range");
            break;
        }
        data_.copyIn(destination, code_.data() + eip_ + 1 + ab + 2, length);
        eip_ += 1 + ab + 2 + length;
        break;
    }
    case 23: // global address add (LavaXVM push_along)
    case 24: { // local address add (LavaXVM push_lalong)
        const size_t ab = addressBytes();
        if (!requireBytes(1 + ab)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        uint32_t offset = 0;
        readAddressOperand(eip_ + 1, offset);
        uint32_t address = offset +
                           (static_cast<uint32_t>(stack_[esp_ - 1]) & addressMask());
        if (opcode == 24) address += ebp_;
        stack_[esp_ - 1] = static_cast<int32_t>(address & addressMask());
        eip_ += 1 + ab;
        break;
    }
    case 25: { // push local absolute address (LavaXVM push_llong)
        const size_t ab = addressBytes();
        if (!requireBytes(1 + ab)) break;
        uint32_t offset = 0;
        readAddressOperand(eip_ + 1, offset);
        if (!push(static_cast<int32_t>((offset + ebp_) & addressMask()))) break;
        eip_ += 1 + ab;
        break;
    }
    case 28: // negate
        if (esp_ == 0) { fail("stack underflow"); break; }
        stack_[esp_ - 1] = -stack_[esp_ - 1];
        ++eip_;
        break;
    case 29: // ++a
    case 30: // --a
    case 31: // a++
    case 32: { // a--
        if (esp_ == 0) { fail("stack underflow"); break; }
        size_t address;
        uint8_t size;
        if (!resolveTaggedAddress(stack_[esp_ - 1], address, size, 4)) break;
        int32_t old_value;
        if (!loadData(address, size, old_value)) break;
        const int32_t new_value = (opcode == 29 || opcode == 31) ? old_value + 1 : old_value - 1;
        if (!storeData(address, size, new_value)) break;
        stack_[esp_ - 1] = (opcode == 29 || opcode == 30) ? new_value : old_value;
        ++eip_;
        break;
    }
    case 33: case 34: case 35: case 36: case 37: case 38: case 39: case 40:
    case 41: case 42: case 43: case 44: case 45: case 46: case 47: case 48:
    case 49: case 50: case 51: case 52: { // stack arithmetic/comparison
        if (opcode == 37 || opcode == 41) {
            if (esp_ == 0) { fail("stack underflow"); break; }
            stack_[esp_ - 1] = (opcode == 37) ? ~stack_[esp_ - 1]
                                              : (stack_[esp_ - 1] ? 0 : -1);
            ++eip_;
            break;
        }
        if (esp_ < 2) { fail("stack underflow"); break; }
        const int32_t a = stack_[esp_ - 2];
        const int32_t b = stack_[esp_ - 1];
        int32_t result = 0;
        switch (opcode) {
        case 33: result = static_cast<int32_t>(static_cast<int64_t>(a) + b); break;
        case 34: result = static_cast<int32_t>(static_cast<int64_t>(a) - b); break;
        case 35: result = a & b; break;
        case 36: result = a | b; break;
        case 38: result = a ^ b; break;
        case 39: result = (a && b) ? -1 : 0; break;
        case 40: result = (a || b) ? -1 : 0; break;
        case 42: result = static_cast<int32_t>(static_cast<int64_t>(a) * b); break;
        case 43:
            if (b == 0) { badExit("division by zero"); break; }
            result = static_cast<int32_t>(static_cast<int64_t>(a) / b);
            break;
        case 44:
            if (b == 0) { badExit("division by zero"); break; }
            result = static_cast<int32_t>(static_cast<int64_t>(a) % b);
            break;
        case 45:
            // LavaXVM c_lshift: negative count -> 0; otherwise the source's
            // `a1 <<= a3` wraps on x86 (count & 31).
            result = b < 0 ? 0
                           : static_cast<int32_t>(static_cast<uint32_t>(a) << (b & 31));
            break;
        case 46:
            // LavaXVM c_rshift: negative count -> 0; logical shift otherwise.
            result = b < 0 ? 0
                           : static_cast<int32_t>(static_cast<uint32_t>(a) >> (b & 31));
            break;
        case 47: result = (a == b) ? -1 : 0; break;
        case 48: result = (a != b) ? -1 : 0; break;
        case 49: result = (a <= b) ? -1 : 0; break;
        case 50: result = (a >= b) ? -1 : 0; break;
        case 51: result = (a > b) ? -1 : 0; break;
        case 52: result = (a < b) ? -1 : 0; break;
        default: break;
        }
        if (status_ != VmStatus::kRunning) break;
        --esp_;
        stack_[esp_ - 1] = result;
        ++eip_;
        break;
    }
    case 53: { // store value to tagged address, keep value on stack
        if (esp_ < 2) { fail("stack underflow"); break; }
        size_t address;
        uint8_t size;
        // LavaXVM c_let writes 4 bytes for an untagged address (types 1/2 are
        // the byte/word tags, everything else is a dword store).
        if (!resolveTaggedAddress(stack_[esp_ - 2], address, size, 4)) {
            if (status_ == VmStatus::kError) break;
            stack_[esp_ - 2] = stack_[esp_ - 1];
            --esp_;
            ++eip_;
            break;
        }
        const int32_t value = stack_[esp_ - 1];
        if (!storeData(address, size, value)) break;
        stack_[esp_ - 2] = value;
        --esp_;
        ++eip_;
        break;
    }
    case 54: { // byte dereference (LavaXVM c_ptr)
        if (esp_ == 0) { fail("stack underflow"); break; }
        int32_t value;
        if (!loadData(static_cast<uint32_t>(stack_[esp_ - 1]) & addressMask(), 1,
                      value)) break;
        stack_[esp_ - 1] = value;
        ++eip_;
        break;
    }
    case 55: // add byte-size tag (LavaXVM c_cptr)
        if (esp_ == 0) { fail("stack underflow"); break; }
        stack_[esp_ - 1] = static_cast<int32_t>(
            (static_cast<uint32_t>(stack_[esp_ - 1]) & addressMask()) | byteTag());
        ++eip_;
        break;
    case 0x52: { // word dereference (LavaXVM c_iptr)
        if (esp_ == 0) { fail("stack underflow"); break; }
        int32_t value;
        if (!loadData(static_cast<uint32_t>(stack_[esp_ - 1]) & addressMask(), 2,
                      value)) break;
        stack_[esp_ - 1] = value;
        ++eip_;
        break;
    }
    case 0x53: { // dword dereference (LavaXVM c_lptr)
        if (esp_ == 0) { fail("stack underflow"); break; }
        int32_t value;
        if (!loadData(static_cast<uint32_t>(stack_[esp_ - 1]) & addressMask(), 4,
                      value)) break;
        stack_[esp_ - 1] = value;
        ++eip_;
        break;
    }
    case 56: { // discard: LavaXVM pop_val() stores the value for the jumps
        if (esp_ == 0) { fail("stack underflow"); break; }
        last_result_ = stack_[--esp_];
        ++eip_;
        break;
    }
    case 57: // JZ, tests the last discarded value
    case 58: { // JNZ
        if (!requireBytes(4)) break;
        uint32_t target = 0;
        readU24(eip_ + 1, target);
        const bool zero = last_result_ == 0;
        const bool take = (opcode == 57 && zero) || (opcode == 58 && !zero);
        if (take) {
            // LavaXVM only reads the target when the branch is taken.
            if (target < kEntryPoint || target >= code_.size()) {
                fail("branch target out of range");
                break;
            }
            eip_ = target;
        } else {
            eip_ += 4;
        }
        break;
    }
    case 59: { // GOTO
        uint32_t target;
        if (!readTarget(target)) break;
        eip_ = target;
        break;
    }
    case 4: // push1b variable (LavaXVM push_vchar)
    case 5: // push2b variable (push_vint)
    case 6: // push4b variable (push_vlong)
    case 14: // push1b local variable (push_lvchar)
    case 15: // push2b local variable (push_lvint)
    case 16: { // push4b local variable (push_lvlong)
        const size_t ab = addressBytes();
        if (!requireBytes(1 + ab)) break;
        const bool local = opcode >= 14;
        const uint8_t size = static_cast<uint8_t>(1u << ((opcode >= 14 ? opcode - 14 : opcode - 4)));
        uint32_t offset = 0;
        readAddressOperand(eip_ + 1, offset);
        size_t address = offset;
        if (local) address += ebp_;
        int32_t value;
        if (!loadData(address, size, value)) break;
        if (!push(value)) break;
        eip_ += 1 + ab;
        break;
    }
    case 7: // push1b indexed variable (LavaXVM push_gchar)
    case 8: // push2b indexed variable (push_gint)
    case 9: // push4b indexed variable (push_glong)
    case 17: // push1b indexed local variable (push_lgchar)
    case 18: // push2b indexed local variable (push_lgint)
    case 19: { // push4b indexed local variable (push_lglong)
        const size_t ab = addressBytes();
        if (!requireBytes(1 + ab)) break;
        if (esp_ == 0) {
            fail("stack underflow");
            break;
        }
        const bool local = opcode >= 17;
        const uint8_t size = static_cast<uint8_t>(1u << ((opcode >= 17 ? opcode - 17 : opcode - 7)));
        // LavaXVM get_gaddr()/get_lgaddr(): the inline offset plus the index
        // slot (16 bits for 16-bit RAM, 24 bits for wider RAM), with local_bp
        // added for the l* variants. Addresses outside the allocated data
        // area read the zero-initialised RAM of the reference.
        uint32_t address = 0;
        readAddressOperand(eip_ + 1, address);
        address += static_cast<uint32_t>(stack_[esp_ - 1]) & addressMask();
        if (local) address += ebp_;
        int32_t value = 0;
        if (address < data_.size()) {
            if (!loadData(static_cast<size_t>(address), size, value)) break;
        }
        stack_[esp_ - 1] = value;
        eip_ += 1 + ab;
        break;
    }
    case 10: case 11: case 12: // lea global (LavaXVM push_achar/aint/along)
    case 20: case 21: case 22: { // lea local (push_lachar/laint/lalong)
        const size_t ab = addressBytes();
        if (!requireBytes(1 + ab)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        const bool local = opcode >= 20;
        const uint8_t size_index = static_cast<uint8_t>(local ? opcode - 20 : opcode - 10);
        uint32_t offset = 0;
        readAddressOperand(eip_ + 1, offset);
        // The address is masked to the mode's width and the type tag is
        // stored above it (bits 16.. for 16-bit RAM, 24.. for wider RAM).
        uint32_t address = offset +
                           (static_cast<uint32_t>(stack_[esp_ - 1]) & addressMask());
        if (local) address += ebp_;
        address &= addressMask();
        const uint32_t tag = size_index == 0 ? byteTag()
                            : size_index == 1 ? wordTag()
                                              : 0u;
        stack_[esp_ - 1] = static_cast<int32_t>(address | tag);
        eip_ += 1 + ab;
        break;
    }
    case 13: { // push NUL-terminated string into VM data memory
        // LavaXVM push_string(): literal bytes are XORed with the current
        // c_secret() byte and the terminating zero is stored as a decoded 0.
        const size_t start = eip_ + 1;
        size_t end = start;
        while (end < code_.size() && code_[end] != secret_) ++end;
        if (end == code_.size()) {
            fail("unterminated string literal");
            break;
        }
        const size_t length = end - start + 1;
        if (length > string_buffer_end_ - string_buffer_) {
            fail("string literal too long");
            break;
        }
        if (string_pointer_ > string_buffer_end_ ||
            length > string_buffer_end_ - string_pointer_) {
            string_pointer_ = string_buffer_;
        }
        for (size_t i = 0; i < length; ++i) {
            data_[string_pointer_ + i] =
                static_cast<uint8_t>(code_[start + i] ^ secret_);
        }
        last_string_value_ = static_cast<int32_t>(string_pointer_);
        last_string_eip_ = static_cast<uint32_t>(eip_);
        if (!push(static_cast<int32_t>(string_pointer_))) break;
        string_pointer_ += length;
        eip_ = end + 1;
        break;
    }
    case 196: { // getword: discard the argument, then read a key like getchar
        int32_t ignored;
        if (!pop(ignored)) break;
        [[fallthrough]];
    }
    case 129: { // Getchar
        int32_t pending = 0;
        if (takePendingKey(pending)) {
            if (!push(pending)) break;
            key_state_[pending] = 2;
            getchar_consumed_ = true;
            ++eip_;
        } else {
            ++eip_;
            status_ = VmStatus::kWaitingForKey;
        }
        break;
    }
    case 133: { // SetScreen: LavaXVM setscreen() switches the console grid,
                 // clears its buffer and resets the cursor (no screen clear).
        int32_t mode;
        if (!pop(mode)) break;
        setConsoleType(mode);
        ++eip_;
        break;
    }
    case 137: // Refresh
        hal_.refresh();
        ++eip_;
        break;
    case 138: { // TextOut; mode bits select target/font size, text is black
        int32_t mode, pointer, y, x;
        if (!pop(mode) || !pop(pointer) || !pop(y) || !pop(x)) break;
        size_t offset;
        size_t length;
        if (!resolvePointer(pointer, offset) || !stringLength(offset, length)) break;
        last_text_eip_ = static_cast<uint32_t>(eip_);
        last_text_pointer_ = pointer;
        last_text_caller_ = static_cast<uint32_t>(data_[ebp_]) |
                            (static_cast<uint32_t>(data_[ebp_ + 1]) << 8) |
                            (static_cast<uint32_t>(data_[ebp_ + 2]) << 16);
        if (!data_.paged()) {
            hal_.textOut(x, y,
                         reinterpret_cast<const char*>(data_.data() + offset),
                         mode);
        } else {
            data_text_.assign(length + 1, '\0');
            for (size_t i = 0; i < length; ++i) {
                data_text_[i] = static_cast<char>(data_[offset + i]);
            }
            hal_.textOut(x, y, data_text_.c_str(), mode);
        }
        syncGraphicsBuffer((mode & 64) != 0);
        ++eip_;
        break;
    }
    case 131: { // strcpy
        int32_t source_pointer, destination_pointer;
        if (!pop(source_pointer) || !pop(destination_pointer)) break;
        size_t source, destination, length;
        if (!resolvePointer(source_pointer, source) ||
            !resolvePointer(destination_pointer, destination) ||
            !stringLength(source, length)) break;
        if (length + 1 > data_.size() - destination) {
            fail("strcpy destination out of range");
            break;
        }
        data_.move(destination, source, length + 1);
        ++eip_;
        break;
    }
    case 141: { // Exit: LavaXVM c_exit records the exit code, closes every
                 // open file and finishes the (possibly nested) task.
        int32_t code;
        if (!pop(code)) break;
        exit_code_ = code;
        closeAllFiles();
        ++eip_;
        status_ = VmStatus::kFinished;
        break;
    }
    case 139: // block (filled rectangle)
    case 140: { // rectangle outline
        int32_t mode, y2, x2, y1, x1;
        if (!pop(mode) || !pop(y2) || !pop(x2) || !pop(y1) || !pop(x1)) break;
        // LavaXVM block_comm: bit 64 set selects the visible buffer.
        if (opcode == 139) hal_.fillRect(x1, y1, x2, y2, mode);
        else hal_.rect(x1, y1, x2, y2, mode);
        syncGraphicsBuffer((mode & 64) != 0);
        ++eip_;
        break;
    }
    case 142: // clearscreen
        hal_.clearScreen();
        syncGraphicsBuffer(false);
        ++eip_;
        break;
    case 143: { // abs: LavaXVM c_abs
        int32_t value;
        if (!pop(value)) break;
        if (value < 0) value = static_cast<int32_t>(-static_cast<int64_t>(value));
        if (!push(value)) break;
        ++eip_;
        break;
    }
    case 149: { // getpoint: read one pixel of the visible buffer
        int32_t y, x;
        if (!pop(y) || !pop(x)) break;
        if (!push(hal_.getPoint(x, y))) break;
        ++eip_;
        break;
    }
    case 185: { // makedir: create a virtual directory
        int32_t pointer;
        if (!pop(pointer)) break;
        size_t address;
        if (!resolvePointer(pointer, address)) break;
        std::string name;
        if (!dataString(address, name)) break;
        const std::string path = resolvePath(name);
        if (file_backend_ != nullptr) {
            bool directory = false;
            uint32_t size = 0;
            const bool exists = file_backend_->statPath(path, directory, size);
            const bool created = !exists && file_backend_->makeDir(path);
            if (!push(exists ? 0 : (created ? -1 : 0))) break;
            ++eip_;
            break;
        }
        const bool exists = directoryExists(path);
        if (!exists) virtual_dirs_.push_back(path);
        if (!push(exists ? 0 : -1)) break;
        ++eip_;
        break;
    }
    case 186: { // deletefile: remove a virtual file or directory
        int32_t pointer;
        if (!pop(pointer)) break;
        size_t address;
        if (!resolvePointer(pointer, address)) break;
        std::string name;
        if (!dataString(address, name)) break;
        const std::string path = resolvePath(name);
        if (file_backend_ != nullptr) {
            for (FileHandle& handle : file_handles_) {
                if (handle.open && handle.backend && handle.backend_path == path) {
                    file_backend_->close(handle.backend_handle);
                    handle = FileHandle{};
                }
            }
            if (!push(file_backend_->removeFile(path) ? -1 : 0)) break;
            ++eip_;
            break;
        }
        int32_t result = 0;
        for (size_t i = 0; i < virtual_files_.size(); ++i) {
            if (virtual_files_[i].name != path) continue;
            for (FileHandle& handle : file_handles_) {
                if (!handle.open) continue;
                if (handle.file == i) handle = FileHandle{};
                else if (handle.file > i) --handle.file;
            }
            virtual_files_.erase(virtual_files_.begin() +
                                 static_cast<std::ptrdiff_t>(i));
            result = -1;
            break;
        }
        if (result == 0) {
            for (size_t i = 0; i < virtual_dirs_.size(); ++i) {
                if (virtual_dirs_[i] != path) continue;
                virtual_dirs_.erase(virtual_dirs_.begin() +
                                    static_cast<std::ptrdiff_t>(i));
                result = -1;
                break;
            }
        }
        if (!push(result)) break;
        ++eip_;
        break;
    }
    case 190: { // crc16(addr, len): LavaXVM c_crc16 (CRC-16/CCITT state)
        int32_t length, address;
        if (!pop(length) || !pop(address)) break;
        // LavaXVM masks both arguments to the mode's address width (words for
        // 16-bit RAM, 24-bit for wider RAM) and reads whatever is in the
        // (zeroed) large RAM region beyond the data area.
        address = static_cast<int32_t>(static_cast<uint32_t>(address) & addressMask());
        length = static_cast<int32_t>(static_cast<uint32_t>(length) & addressMask());
        uint8_t c1 = 0;
        uint8_t c2 = 0;
        for (int32_t i = 0; i < length; ++i) {
            const size_t at = static_cast<size_t>(address) + static_cast<size_t>(i);
            const uint8_t value = at < data_.size() ? data_[at] : 0;
            const uint8_t index = static_cast<uint8_t>(c2 ^ value);
            const uint16_t entry = ccittTable()[index];
            const uint8_t next_c2 = static_cast<uint8_t>((entry >> 8) ^ c1);
            c1 = static_cast<uint8_t>(entry & 0xffu);
            c2 = next_c2;
        }
        if (!push(static_cast<int32_t>(c1) | (static_cast<int32_t>(c2) << 8))) break;
        ++eip_;
        break;
    }
    case 191: { // secret(dest, len, key): LavaXVM c_jiami XOR obfuscation
        int32_t key_pointer, length, destination_pointer;
        if (!pop(key_pointer) || !pop(length) || !pop(destination_pointer)) break;
        size_t key_offset, destination;
        if (!resolvePointer(key_pointer, key_offset) ||
            !resolvePointer(destination_pointer, destination)) break;
        length = static_cast<int32_t>(static_cast<uint32_t>(length) & addressMask());
        if (destination + static_cast<size_t>(length) > data_.size() ||
            key_offset >= data_.size()) break;
        size_t key_length = 0;
        while (key_offset + key_length < data_.size() &&
               data_[key_offset + key_length] != 0) {
            ++key_length;
        }
        size_t key_index = 0;
        for (int32_t i = 0; i < length; ++i) {
            uint8_t c = 0;
            if (key_length > 0) {
                if (key_index >= key_length) key_index = 0;
                c = data_[key_offset + key_index++];
            }
            data_[destination + static_cast<size_t>(i)] ^= c;
        }
        ++eip_;
        break;
    }
    case 192: { // chdir: LavaXVM c_chdir (TRUE only for an existing directory)
        int32_t pointer;
        if (!pop(pointer)) break;
        size_t address;
        if (!resolvePointer(pointer, address)) break;
        std::string name;
        if (!dataString(address, name)) break;
        std::string path = resolvePath(name);
        if (path.empty()) path = "/";
        if (path.back() != '/') path.push_back('/');
        const bool exists = directoryExists(path);
        if (exists) {
            current_directory_ = path;
            if (!push(-1)) break;
        } else {
            if (!push(0)) break;
        }
        ++eip_;
        break;
    }
    case 193: { // filelist: LavaXVM interactive selector (screen 0 + list)
        int32_t pointer;
        if (!pop(pointer)) break;
        size_t address;
        if (!resolvePointer(pointer, address)) break;
        file_list_address_ = address;
        setConsoleType(0);
        data_.fill(text_buffer_, 0x20,
                   static_cast<size_t>(curr_cpr_) * curr_rps_);
        file_list_total_ =
            1 + static_cast<int32_t>(directoryEntries(current_directory_).size());
        if ((list_set_ & 0x80) == 0) {
            list_first_file_ = 0;
            list_curr_file_ = 1;
        }
        if (list_curr_file_ < list_first_file_) list_first_file_ = list_curr_file_;
        if (list_curr_file_ >= list_first_file_ + curr_rps_) {
            list_first_file_ = list_curr_file_ - (curr_rps_ - 1);
        }
        if (list_first_file_ >= file_list_total_) list_first_file_ = file_list_total_ - 1;
        if (list_curr_file_ >= file_list_total_) list_curr_file_ = file_list_total_ - 1;
        if (list_first_file_ < 0) list_first_file_ = 0;
        if (list_curr_file_ < 0) list_curr_file_ = 0;
        file_list_active_ = true;
        drawFileList();
        status_ = VmStatus::kWaitingForKey;
        break; // resume at this opcode after the selection
    }
    case 200: { // sin: LavaXVM c_sin (degrees, fixed point 1024)
        int32_t angle;
        if (!pop(angle)) break;
        if (!push(sinLookup((angle & 0xffff) % 360))) break;
        ++eip_;
        break;
    }
    case 201: { // cos: LavaXVM c_cos
        int32_t angle;
        if (!pop(angle)) break;
        if (!push(cosLookup(angle & 0xffff))) break;
        ++eip_;
        break;
    }
    case 202: { // fill: LavaXVM c_fill consumes three arguments and does nothing
        int32_t a, b, c;
        if (!pop(a) || !pop(b) || !pop(c)) break;
        ++eip_;
        break;
    }
    case 203: { // setgraphmode: LavaXVM returns the previous mode
        int32_t mode;
        if (!pop(mode)) break;
        mode &= 0xff;
        const int32_t previous = graph_mode_;
        if (mode == 1 || mode == 4 || mode == 8) {
            if (graph_mode_ != mode) {
                graph_mode_ = static_cast<uint16_t>(mode);
                if (mode == 4) {
                    bgcolor_ = 0;
                    fgcolor_ = 15;
                } else if (mode == 8) {
                    bgcolor_ = 0;
                    fgcolor_ = 255;
                }
                // LavaXVM memsets the visible LCD buffer and regenerates the
                // mode's palette (SetPalette()).
                resetPalette();
                pushGraphState();
                pushPalette();
                hal_.clearVisible();
                syncGraphicsBuffer(false);
            }
            if (!push(previous)) break;
        } else if (mode == 0) {
            if (!push(previous)) break;
        } else {
            if (!push(0)) break;
        }
        ++eip_;
        break;
    }
    case 204: { // setbgcolor
        int32_t color;
        if (!pop(color)) break;
        bgcolor_ = static_cast<uint8_t>(graph_mode_ == 8 ? (color & 0xff)
                                                         : (color & 0xf));
        pushGraphState();
        ++eip_;
        break;
    }
    case 205: { // setfgcolor
        int32_t color;
        if (!pop(color)) break;
        fgcolor_ = static_cast<uint8_t>(graph_mode_ == 8 ? (color & 0xff)
                                                         : (color & 0xf));
        pushGraphState();
        ++eip_;
        break;
    }
    case 206: { // setlist: LavaXVM c_setlist (config, list_set)
        int32_t config, set;
        if (!pop(set) || !pop(config)) break;
        if (config != 0) {
            // LavaXVM's a1 is an unsigned long: >> 16 is a logical shift.
            list_curr_file_ = static_cast<int32_t>(
                (static_cast<uint32_t>(config) & 0xffffu) - 1u);
            list_first_file_ = static_cast<int32_t>(
                static_cast<uint32_t>(config) >> 16);
        }
        list_set_ = static_cast<uint8_t>(set & 0xff);
        ++eip_;
        break;
    }
    case 207: { // fade: LavaXVM c_fade (2-colour mode does nothing)
        int32_t value;
        if (!pop(value)) break;
        if (graph_mode_ != 1) hal_.fade(value);
        ++eip_;
        break;
    }
    case 208: { // exec: LavaXVM c_exec — run another .lav as a nested task.
        int32_t attrib, command_line, filename;
        if (!pop(attrib) || !pop(command_line) || !pop(filename)) break;
        // LavaXVM refuses to spawn from a 16-bit-RAM top-level task
        // ("16位小RAM无法加载执行lav程序"); a 24/32-bit top-level task may
        // spawn nested programs (lava.c c_exec()).
        if (task_level_ == 0 && !wide()) {
            if (!push(-1)) break;
            ++eip_;
            break;
        }
        // LavaXVM: a task marked 0x80 forbids spawning nested tasks.
        if ((attrib_ & 0x80) != 0) {
            if (!push(-1)) break;
            ++eip_;
            break;
        }
        size_t name_offset = 0;
        std::string name;
        if (!resolvePointer(filename, name_offset) ||
            !dataString(name_offset, name)) {
            if (!push(-1)) break;
            ++eip_;
            break;
        }
        const std::string path = resolvePath(name);
        std::string arg;
        size_t arg_offset = 0;
        if (resolvePointer(command_line, arg_offset)) dataString(arg_offset, arg);
        if (host_exec_) {
            // The shell runs this program as a separate VM. Report the
            // request and stop here; the caller checkpoints the VM, frees
            // its RAM and restores it after the child exits. EIP already
            // points past the syscall so resumeHostExec() only has to push
            // the child's exit code.
            host_exec_path_ = path;
            host_exec_args_ = arg;
            host_exec_attrib_ = attrib;
            ++eip_;
            status_ = VmStatus::kSuspended;
            break;
        }
        const int32_t index = fileIndex(path);
        if (index < 0) {
            if (!push(-1)) break;
            ++eip_;
            break;
        }
        const VirtualFile& file = virtual_files_[static_cast<size_t>(index)];
        std::unique_ptr<Vm> child(new (std::nothrow) Vm(hal_));
        if (child) child->task_level_ = task_level_ + 1;
        if (!child || !child->load(file.bytes(), file.size())) {
            if (!push(-1)) break;
            ++eip_;
            break;
        }
        // The nested task sees the same virtual filesystem; file bytes are
        // shared read-only until the child rewrites them.
        child->virtual_dirs_ = virtual_dirs_;
        child->current_directory_ = current_directory_;
        for (const VirtualFile& source : virtual_files_) {
            VirtualFile copy;
            copy.name = source.name;
            copy.external = source.bytes();
            copy.external_size = source.size();
            child->virtual_files_.push_back(std::move(copy));
        }
        // LavaXVM builds CMDLINE as "<virtual full name> <argument string>".
        child->command_line_ = path + " " + arg;
        child->attrib_ = attrib;
        exec_child_ = std::move(child);
        exec_child_started_ = false;
        // LavaXVM advances lPC past the syscall and pushes nothing yet; the
        // child's exit code is pushed when the nested task finishes.
        ++eip_;
        status_ = VmStatus::kRunning;
        break;
    }
    case 209: { // findfile: LavaXVM findfile(index, num, namebuf)
        int32_t name_pointer, count, index;
        if (!pop(name_pointer) || !pop(count) || !pop(index)) break;
        size_t name_buffer;
        if (!resolvePointer(name_pointer, name_buffer)) break;
        // LavaXVM casts both the index and the count to words.
        index = static_cast<uint16_t>(index);
        count = static_cast<uint16_t>(count);
        const std::vector<std::string> entries = directoryEntries(current_directory_);
        int32_t written = 0;
        for (int32_t i = 0; i < count; ++i) {
            const int32_t entry = index + i;
            std::string name;
            if (entry == 0) {
                name = "..";
            } else if (entry - 1 < static_cast<int32_t>(entries.size())) {
                name = entries[static_cast<size_t>(entry - 1)];
            }
            const size_t slot = name_buffer + static_cast<size_t>(i) * 16;
            if (slot + 16 > data_.size()) break;
            if (name.empty()) {
                // LavaXVM's get_file_name() writes name[0]=0 when the index is
                // past the end; findfile() stops on that empty first byte.
                data_[slot] = 0;
                break;
            }
            if (name.size() > 15) name.resize(15);
            data_.fill(slot, 0, 16);
            data_.copyIn(slot, name.data(), name.size());
            ++written;
        }
        if (!push(written)) break;
        ++eip_;
        break;
    }
    case 210: { // getfilenum: count entries inside a virtual directory
        int32_t pointer;
        if (!pop(pointer)) break;
        size_t address;
        if (!resolvePointer(pointer, address)) break;
        std::string name;
        if (!dataString(address, name)) break;
        const std::string path = resolvePath(name);
        const bool is_dir = directoryExists(path);
        int32_t result = -1;
        if (is_dir) result = static_cast<int32_t>(directoryEntries(path).size());
        if (!push(result)) break;
        ++eip_;
        break;
    }
    case 211: { // system: LavaXVM c_system (most subfunctions are no-ops here)
        int32_t sub;
        if (!pop(sub)) break;
        int32_t result = 0;
        switch (sub) {
        case 0: // GetPID
        case 2: // GetBrightness
            result = 0;
            break;
        case 3: // ComOpen
        case 4: // ComClose
        case 5: // ComWaitReady
        case 7: // ComGetc
        case 13: // DiskReclaim
        case 14: // DiskCheck
            // LavaXVM leaves a1 as the subfunction number for these no-ops.
            result = sub;
            break;
        case 1: {
            int32_t value = 0;
            if (pop(value)) result = value;
            break;
        }
        case 6: // ComSetTimer
        case 8: { // ComPutc: LavaXVM returns the popped value
            int32_t value = 0;
            if (pop(value)) result = value;
            break;
        }
        case 9: // ComRead
        case 10: // ComWrite
        case 11: { // ComXor: get_vals() keeps the second popped value
            int32_t a = 0, b = 0;
            pop(a);
            pop(b);
            result = b;
            break;
        }
        case 32: { // PeekMessage: no input queue on this port
            int32_t a = 0, b = 0;
            pop(a);
            pop(b);
            result = 0;
            break;
        }
        case 12: { // RamRead: LavaXVM returns the third popped value
            int32_t a = 0, b = 0, c = 0;
            pop(a);
            pop(b);
            pop(c);
            result = c;
            break;
        }
        case 15: { // FlmDecode(src, obj): returns the source address
            int32_t object = 0, source = 0;
            if (!pop(object) || !pop(source)) break;
            if (!flmDecode(source, object)) break;
            result = static_cast<int32_t>(static_cast<uint32_t>(source) & addressMask());
            break;
        }
        case 20: { // PY2GB(pos, src, obj)
            int32_t object = 0, source = 0, position = 0;
            if (!pop(object) || !pop(source) || !pop(position)) break;
            uint32_t converted = 0;
            if (!py2gb(position, source, object, converted)) break;
            result = static_cast<int32_t>(converted);
            break;
        }
        case 29: { // FindFileEx(index, num, namebuf, namelen, ext)
            int32_t ext_pointer, namelen, name_pointer, count, index;
            if (!pop(ext_pointer) || !pop(namelen) || !pop(name_pointer) ||
                !pop(count) || !pop(index)) {
                break;
            }
            size_t ext_offset = 0, name_buffer = 0;
            std::string ext;
            if (resolvePointer(ext_pointer, ext_offset)) dataString(ext_offset, ext);
            if (!resolvePointer(name_pointer, name_buffer)) break;
            const ExtFilter filter = parseExtFilter(ext);
            std::vector<std::string> entries;
            for (const auto& entry : directoryEntriesEx(current_directory_)) {
                if (extFilterMatches(filter, entry.first, entry.second)) {
                    entries.push_back(entry.first);
                }
            }
            // LavaXVM: index/num/len are words; names are written with
            // strncpy(dest, name, len-1) and the loop stops at the first
            // empty slot.
            const int32_t first = static_cast<uint16_t>(index);
            const int32_t wanted = static_cast<uint16_t>(count);
            const int32_t slot = static_cast<uint16_t>(namelen);
            int32_t i = 0;
            if (slot > 0) {
                for (; i < wanted; ++i) {
                    const int32_t entry = first + i;
                    std::string name;
                    if (entry == 0) {
                        name = "..";
                    } else if (entry - 1 < static_cast<int32_t>(entries.size())) {
                        name = entries[static_cast<size_t>(entry - 1)];
                    }
                    const size_t slot_address =
                        name_buffer + static_cast<size_t>(i) * static_cast<size_t>(slot);
                    if (slot_address + static_cast<size_t>(slot) > data_.size()) {
                        fail("findfileex name buffer out of range");
                        break;
                    }
                    if (name.empty()) {
                        data_[slot_address] = 0;
                        break;
                    }
                    const size_t length =
                        std::min<size_t>(name.size(), static_cast<size_t>(slot - 1));
                    if (length > 0) {
                        data_.copyIn(slot_address, name.data(), length);
                    }
                    if (length < static_cast<size_t>(slot - 1)) {
                        data_.fill(slot_address + length, 0,
                                   static_cast<size_t>(slot - 1) - length);
                    }
                    if (data_[slot_address] == 0) break;
                }
            }
            result = i;
            break;
        }
        case 30: { // GetFileNumEx(extbuf, name)
            int32_t ext_pointer, name_pointer;
            if (!pop(ext_pointer) || !pop(name_pointer)) break;
            size_t ext_offset = 0, name_offset = 0;
            std::string ext, name;
            if (resolvePointer(ext_pointer, ext_offset)) dataString(ext_offset, ext);
            if (!resolvePointer(name_pointer, name_offset) ||
                !dataString(name_offset, name)) {
                break;
            }
            const std::string path = resolvePath(name);
            const bool is_dir = directoryExists(path);
            int32_t count = -1;
            if (is_dir) {
                count = 0;
                const ExtFilter filter = parseExtFilter(ext);
                for (const auto& entry : directoryEntriesEx(path)) {
                    if (extFilterMatches(filter, entry.first, entry.second)) ++count;
                }
            }
            result = count;
            break;
        }
        case 31:
            result = static_cast<int32_t>(
                (static_cast<uint64_t>(hal_.millis()) * 256u) / 1000u);
            break;
        case 33: { // GetFileAttributes(name, buffer): LavaXVM sys_GetFileAttributes
            int32_t buffer = 0, name_pointer = 0;
            if (!pop(buffer) || !pop(name_pointer)) break;
            size_t name_offset = 0;
            std::string name;
            result = 0;
            if (!resolvePointer(name_pointer, name_offset) ||
                !dataString(name_offset, name)) {
                break;
            }
            const std::string path = resolvePath(name);
            bool is_file = false;
            bool is_dir = false;
            uint32_t file_size = 0;
            if (file_backend_ != nullptr) {
                bool directory = false;
                uint32_t size = 0;
                if (!file_backend_->statPath(path, directory, size)) break;
                is_dir = directory;
                is_file = !directory;
                file_size = size;
            } else {
                for (const VirtualFile& file : virtual_files_) {
                    if (file.name == path) {
                        is_file = true;
                        file_size = static_cast<uint32_t>(file.size());
                        break;
                    }
                }
                is_dir = !is_file && directoryExists(path);
            }
            if (!is_file && !is_dir) break;
            const int64_t address =
                static_cast<uint32_t>(buffer) & addressMask();
            if (address + 29 > static_cast<int64_t>(data_.size())) {
                fail("getfileattributes buffer out of range");
                break;
            }
            uint8_t out[29] = {};
            out[0] = static_cast<uint8_t>(is_dir ? 0x10 : 0x20);
            out[1] = static_cast<uint8_t>(file_size & 0xff);
            out[2] = static_cast<uint8_t>((file_size >> 8) & 0xff);
            out[3] = static_cast<uint8_t>((file_size >> 16) & 0xff);
            out[4] = static_cast<uint8_t>((file_size >> 24) & 0xff);
            const uint32_t elapsed = (hal_.millis() - time_origin_ms_) / 1000u;
            const uint32_t seconds = (time_base_seconds_ + elapsed) % 86400u;
            const uint8_t hour = static_cast<uint8_t>(seconds / 3600u);
            const uint8_t minute = static_cast<uint8_t>((seconds / 60u) % 60u);
            const uint8_t second = static_cast<uint8_t>(seconds % 60u);
            // WriteTime(): year word, month, day, hour, minute, second/2, 0
            // for last-write, creation and last-access timestamps.
            for (int stamp = 0; stamp < 3; ++stamp) {
                uint8_t* time_out = out + 5 + stamp * 8;
                time_out[0] = static_cast<uint8_t>(clock_year_ & 0xff);
                time_out[1] = static_cast<uint8_t>(clock_year_ >> 8);
                time_out[2] = clock_month_;
                time_out[3] = clock_day_;
                time_out[4] = hour;
                time_out[5] = minute;
                time_out[6] = static_cast<uint8_t>(second / 2);
                time_out[7] = 0;
            }
            data_.copyIn(static_cast<size_t>(address), out, sizeof(out));
            result = 1;
            break;
        }
        default:
            break;
        }
        if (!push(result)) break;
        ++eip_;
        break;
    }
    case 212: { // math: LavaXVM c_math (float arguments as bit patterns)
        int32_t function;
        if (!pop(function)) break;
        int32_t result = 0;
        if (function == 0) {
            result = 0x100;
        } else if (function == 7 || function == 8 || function == 9 ||
                   function == 10 || function == 11 || function == 12 ||
                   function == 13 || function == 14 || function == 15 ||
                   function == 19) {
            int32_t bits;
            if (!pop(bits)) break;
            float value = 0.0f;
            std::memcpy(&value, &bits, sizeof value);
            // LavaXVM calls the double-precision libm functions and casts the
            // result back to float (`t=(float)sin(t)`), so mirror that rather
            // than using the float overloads.
            const double wide = static_cast<double>(value);
            switch (function) {
            case 7: value = static_cast<float>(std::sin(wide)); break;
            case 8: value = static_cast<float>(std::cos(wide)); break;
            case 9: value = static_cast<float>(std::tan(wide)); break;
            case 10: value = static_cast<float>(std::asin(wide)); break;
            case 11: value = static_cast<float>(std::acos(wide)); break;
            case 12: value = static_cast<float>(std::atan(wide)); break;
            case 13: value = static_cast<float>(std::sqrt(wide)); break;
            case 14: value = static_cast<float>(std::exp(wide)); break;
            case 15: value = static_cast<float>(std::log(wide)); break;
            default: if (value < 0) value = -value; break;
            }
            std::memcpy(&result, &value, sizeof result);
        }
        if (!push(result)) break;
        ++eip_;
        break;
    }
    case 213: { // setpalette: LavaXVM c_setpalette/lav_setpalette
        int32_t address, count, start;
        if (!pop(address) || !pop(count) || !pop(start)) break;
        size_t offset;
        int32_t result = 0;
        if (resolvePointer(address, offset)) {
            start &= 0xff;
            count &= 0x7fff;
            if (start + count > 256) count = 256 - start;
            // Entries are R,G,B,X quads; the reference palette stores them as
            // B,G,R triples.
            for (int32_t i = start; i < start + count; ++i) {
                const size_t at = offset + static_cast<size_t>(i - start) * 4;
                if (at + 3 >= data_.size()) break;
                palette_[i * 3] = data_[at + 2];
                palette_[i * 3 + 1] = data_[at + 1];
                palette_[i * 3 + 2] = data_[at];
            }
            pushPalette();
            result = count;
        }
        if (!push(result)) break;
        ++eip_;
        break;
    }
    case 214: { // getcmdline: LavaXVM copies CMDLINE into VM memory
        int32_t pointer;
        if (!pop(pointer)) break;
        size_t address;
        if (!resolvePointer(pointer, address)) break;
        // LavaXVM CheckAddr(a1, a1+255, 0): the buffer must hold 256 bytes.
        if (address + 256 > data_.size()) {
            fail("getcmdline buffer out of range");
            break;
        }
        const size_t length = std::min<size_t>(command_line_.size(), 255);
        data_.copyIn(address, command_line_.data(), length);
        data_[address + length] = 0;
        ++eip_;
        break;
    }
    case 174: { // fopen: LavaXVM judge_mode() + open flags
        int32_t mode_pointer;
        if (!pop(mode_pointer)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        size_t path_offset, mode_offset;
        std::string path, mode;
        if (!resolvePointer(stack_[esp_ - 1], path_offset) ||
            !dataString(path_offset, path) ||
            !resolvePointer(mode_pointer, mode_offset) ||
            !dataString(mode_offset, mode)) break;
        static const char* const kModes[] = {"r",  "rb",  "r+",  "rb+",
                                             "w",  "wb",  "w+",  "wb+",
                                             "a",  "ab",  "a+",  "ab+"};
        int mode_index = -1;
        for (int i = 0; i < 12; ++i) {
            if (mode == kModes[i]) {
                mode_index = i;
                break;
            }
        }
        int32_t selected = 0;
        if (mode_index >= 0) {
            const char open_mode = kModes[mode_index][0];
            const bool plus = mode.find('+') != std::string::npos;
            const bool readable = open_mode == 'r' || plus;
            const bool writable = open_mode == 'w' || open_mode == 'a' || plus;
            const std::string resolved_path = resolvePath(path);
            if (file_backend_ != nullptr) {
                // Real filesystem (SD): the backend owns the file position;
                // the VM only tracks the slot and access rights.
                for (size_t i = 1; i <= 3 && i < file_handles_.size(); ++i) {
                    if (file_handles_[i].open) continue;
                    const int32_t backend_handle = file_backend_->open(resolved_path, mode);
                    if (backend_handle <= 0) break;
                    file_handles_[i].open = true;
                    file_handles_[i].backend = true;
                    file_handles_[i].backend_handle = backend_handle;
                    file_handles_[i].backend_path = resolved_path;
                    file_handles_[i].writable = writable;
                    file_handles_[i].readable = readable;
                    selected = static_cast<int32_t>(i);
                    break;
                }
                stack_[esp_ - 1] = selected;
                ++eip_;
                break;
            }
            int32_t index = fileIndex(resolved_path);
            if (open_mode == 'w' || open_mode == 'a') {
                if (index < 0) {
                    VirtualFile file;
                    file.name = resolved_path;
                    file.writable = true;
                    virtual_files_.push_back(std::move(file));
                    index = static_cast<int32_t>(virtual_files_.size()) - 1;
                } else if (!promoteWritable(static_cast<size_t>(index))) {
                    index = -1;
                }
                if (index >= 0 && open_mode == 'w') {
                    virtual_files_[static_cast<size_t>(index)].owned.clear();
                }
            }
            if (index >= 0) {
                // LavaXVM has three file slots (fhave[3], handles 0x80|0..2).
                for (size_t i = 1; i <= 3 && i < file_handles_.size(); ++i) {
                    if (file_handles_[i].open) continue;
                    file_handles_[i].open = true;
                    file_handles_[i].file = static_cast<size_t>(index);
                    file_handles_[i].writable = writable;
                    file_handles_[i].readable = readable;
                    file_handles_[i].position =
                        open_mode == 'a'
                            ? virtual_files_[static_cast<size_t>(index)].size()
                            : 0;
                    selected = static_cast<int32_t>(i);
                    break;
                }
            }
        }
        stack_[esp_ - 1] = selected;
        ++eip_;
        break;
    }
    case 175: { // fclose
        int32_t id;
        if (!pop(id)) break;
        if (id > 0 && id < static_cast<int32_t>(file_handles_.size())) {
            if (file_handles_[id].backend && file_backend_ != nullptr) {
                file_backend_->close(file_handles_[id].backend_handle);
            }
            file_handles_[id] = FileHandle{};
        }
        ++eip_;
        break;
    }
    case 176: // fread
    case 177: { // fwrite (arguments: destination, element size, count, id)
        int32_t id, count, element_size;
        if (!pop(id) || !pop(count) || !pop(element_size)) break;
        (void)element_size; // GVM1 ignores the element size and uses count bytes
        if (esp_ == 0) { fail("stack underflow"); break; }
        size_t buffer;
        if (!resolvePointer(stack_[esp_ - 1], buffer)) break;
        int32_t result = 0;
        if (id > 0 && id < static_cast<int32_t>(file_handles_.size()) &&
            file_handles_[id].open && count >= 0) {
            FileHandle& handle = file_handles_[id];
            if (handle.backend) {
                if (file_backend_ != nullptr &&
                    static_cast<size_t>(count) <= data_.size() - buffer) {
                    size_t done = 0;
                    while (done < static_cast<size_t>(count)) {
                        uint8_t* span = nullptr;
                        size_t avail = 0;
                        if (!data_.span(buffer + done, static_cast<size_t>(count) - done,
                                        span, avail)) {
                            break;
                        }
                        const int32_t got =
                            opcode == 176
                                ? file_backend_->read(handle.backend_handle, span, avail)
                                : file_backend_->write(handle.backend_handle, span, avail);
                        if (got <= 0) break;
                        done += static_cast<size_t>(got);
                    }
                    result = static_cast<int32_t>(done);
                }
                stack_[esp_ - 1] = result;
                ++eip_;
                break;
            }
            VirtualFile& file = virtual_files_[handle.file];
            if (opcode == 176 && handle.readable) {
                const int64_t available = static_cast<int64_t>(file.size()) -
                                          static_cast<int64_t>(handle.position);
                if (available <= 0) {
                    stack_[esp_ - 1] = 0;
                    ++eip_;
                    break;
                }
                size_t amount = static_cast<size_t>(count) < static_cast<size_t>(available)
                                    ? static_cast<size_t>(count) : static_cast<size_t>(available);
                if (amount > data_.size() - buffer) {
                    fail("fread out of range");
                    break;
                }
                data_.copyIn(buffer, file.bytes() + handle.position, amount);
                handle.position += amount;
                result = static_cast<int32_t>(amount);
            } else if (opcode == 177 && handle.writable) {
                const size_t end = handle.position + static_cast<size_t>(count);
                if (end > file.owned.size()) file.owned.resize(end);
                if (static_cast<size_t>(count) > data_.size() - buffer) {
                    fail("fwrite out of range");
                    break;
                }
                data_.copyOut(buffer, file.owned.data() + handle.position,
                              static_cast<size_t>(count));
                handle.position = end;
                result = count;
            }
        }
        stack_[esp_ - 1] = result;
        ++eip_;
        break;
    }
    case 178: { // fseek: LavaXVM c_fseek (returns the NEW position)
        int32_t base, offset;
        if (!pop(base) || !pop(offset)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        int32_t result = -1;
        const int32_t id = stack_[esp_ - 1];
        // LavaXVM casts the whence byte and rejects anything above 2.
        const uint8_t whence = static_cast<uint8_t>(base);
        if (id > 0 && id < static_cast<int32_t>(file_handles_.size()) &&
            file_handles_[id].open && whence <= 2) {
            FileHandle& handle = file_handles_[id];
            if (handle.backend) {
                if (file_backend_ != nullptr) {
                    result = file_backend_->seek(handle.backend_handle, offset,
                                                 static_cast<int32_t>(whence));
                }
            } else {
                const int64_t size = static_cast<int64_t>(virtual_files_[handle.file].size());
                int64_t position = offset;
                if (whence == 1) position += static_cast<int64_t>(handle.position);
                else if (whence == 2) position += size;
                if (position >= 0 && position <= size) {
                    handle.position = static_cast<size_t>(position);
                    result = static_cast<int32_t>(position);
                }
            }
        }
        stack_[esp_ - 1] = result;
        if (seek_hook_) seek_hook_(id, offset, base, result);
        ++eip_;
        break;
    }
    case 179: // ftell
    case 180: // feof: LavaXVM returns -1 at EOF, 0 otherwise, -1 on bad handle
        if (esp_ == 0) { fail("stack underflow"); break; }
        {
            const int32_t id = stack_[esp_ - 1];
            int32_t result = -1;
            if (id > 0 && id < static_cast<int32_t>(file_handles_.size()) &&
                file_handles_[id].open) {
                const FileHandle& handle = file_handles_[id];
                if (handle.backend) {
                    if (file_backend_ != nullptr) {
                        if (opcode == 179) {
                            result = file_backend_->tell(handle.backend_handle);
                        } else {
                            result = file_backend_->eof(handle.backend_handle) ? -1 : 0;
                        }
                    }
                } else if (opcode == 179) {
                    result = static_cast<int32_t>(handle.position);
                } else {
                    const size_t size = virtual_files_[handle.file].size();
                    result = handle.position == size ? -1 : 0;
                }
            }
            stack_[esp_ - 1] = result;
        }
        ++eip_;
        break;
    case 181: { // rewind
        int32_t id;
        if (!pop(id)) break;
        if (id > 0 && id < static_cast<int32_t>(file_handles_.size()) &&
            file_handles_[id].open) {
            if (file_handles_[id].backend) {
                if (file_backend_ != nullptr) {
                    file_backend_->seek(file_handles_[id].backend_handle, 0, 0);
                }
            } else {
                file_handles_[id].position = 0;
            }
        }
        ++eip_;
        break;
    }
    case 182: // getc
        if (esp_ == 0) { fail("stack underflow"); break; }
        {
            const int32_t id = stack_[esp_ - 1];
            int32_t result = -1;
            if (id > 0 && id < static_cast<int32_t>(file_handles_.size()) &&
                file_handles_[id].open) {
                FileHandle& handle = file_handles_[id];
                if (handle.backend) {
                    uint8_t byte = 0;
                    if (handle.readable && file_backend_ != nullptr &&
                        file_backend_->read(handle.backend_handle, &byte, 1) == 1) {
                        result = byte;
                    }
                } else {
                    const VirtualFile& file = virtual_files_[handle.file];
                    if (handle.readable && handle.position < file.size()) {
                        result = file.bytes()[handle.position++];
                    }
                }
            }
            stack_[esp_ - 1] = result;
        }
        ++eip_;
        break;
    case 183: { // putc
        int32_t id;
        if (!pop(id)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        int32_t result = -1;
        if (id > 0 && id < static_cast<int32_t>(file_handles_.size()) &&
            file_handles_[id].open && file_handles_[id].writable) {
            FileHandle& handle = file_handles_[id];
            const uint8_t byte = static_cast<uint8_t>(stack_[esp_ - 1] & 0xff);
            if (handle.backend) {
                if (file_backend_ != nullptr &&
                    file_backend_->write(handle.backend_handle, &byte, 1) == 1) {
                    result = byte;
                }
            } else {
                VirtualFile& file = virtual_files_[handle.file];
                if (handle.position >= file.owned.size()) {
                    file.owned.resize(handle.position + 1);
                }
                file.owned[handle.position] = byte;
                ++handle.position;
                result = byte;
            }
        }
        stack_[esp_ - 1] = result;
        ++eip_;
        break;
    }
    case 128: { // putchar: write one character through the LavaX console
        int32_t value;
        if (!pop(value)) break;
        consolePut(static_cast<uint8_t>(value & 0xff));
        redrawTextLayer(0);
        syncGraphicsBuffer(true);
        ++eip_;
        break;
    }
    case 130: { // printf: format arguments and print to the text layer
        if (esp_ == 0) { fail("stack underflow"); break; }
        const size_t count = static_cast<size_t>(stack_[esp_ - 1]) & 0xffu;
        if (count < 1 || count + 1 > esp_) { fail("bad printf count"); break; }
        size_t format = 0;
        if (!resolvePointer(stack_[esp_ - count - 1], format)) break;
        std::string out;
        std::vector<ConsoleOp> ops;
        if (!formatArguments(format, esp_ - count, esp_ - 1, out, &ops)) break;
        esp_ -= count + 1;
        printStringToTextLayer(out, &ops);
        ++eip_;
        break;
    }
    case 184: { // sprintf(dest, format, args..., count)
        if (esp_ == 0) { fail("stack underflow"); break; }
        const size_t count = static_cast<size_t>(stack_[esp_ - 1]) & 0xffu;
        if (count < 2 || count + 1 > esp_) { fail("bad sprintf count"); break; }
        const size_t base = esp_ - count - 1;
        size_t destination = 0, format = 0;
        if (!resolvePointer(stack_[base], destination)) break;
        if (!resolvePointer(stack_[base + 1], format)) break;
        std::string out;
        if (!formatArguments(format, base + 2, esp_ - 1, out, nullptr)) break;
        if (out.size() >= data_.size() - destination) {
            fail("sprintf destination out of range");
            break;
        }
        data_.copyIn(destination, out.data(), out.size());
        data_[destination + out.size()] = 0;
        esp_ -= count + 1;
        ++eip_;
        break;
    }
    case 144: { // rand
        rnd_seed_ = rnd_seed_ * 22695477u + 1u;
        if (!push(static_cast<int32_t>((rnd_seed_ >> 16) & 0x7fffu))) break;
        ++eip_;
        break;
    }
    case 145: { // srand
        int32_t seed;
        if (!pop(seed)) break;
        rnd_seed_ = static_cast<uint32_t>(seed);
        ++eip_;
        break;
    }
    case 146: { // locate: LavaXVM c_locate: x then y, clamped to the grid
        int32_t x, y;
        if (!pop(x) || !pop(y)) break;
        int32_t column = static_cast<uint8_t>(x);
        int32_t row = static_cast<uint8_t>(y);
        if (column >= curr_cpr_) column = curr_cpr_ - 1;
        if (row >= curr_rps_) row = curr_rps_ - 1;
        scr_x_ = static_cast<uint8_t>(column);
        scr_y_ = static_cast<uint8_t>(row);
        scr_off_ = static_cast<uint16_t>(scr_y_ * curr_cpr_ + scr_x_);
        ++eip_;
        break;
    }
    case 147: { // inkey: non-blocking key read
        int32_t pending = 0;
        if (takePendingKey(pending)) {
            if (!push(pending)) break;
            key_state_[pending] = 2;
            getchar_consumed_ = false;
        } else if (!push(0)) {
            break;
        }
        ++eip_;
        break;
    }
    case 188: { // checkkey: LavaXVM c_checkkey semantics
        if (esp_ == 0) { fail("stack underflow"); break; }
        const int32_t argument = stack_[esp_ - 1];
        last_checkkey_arg_ = argument;
        // LavaXVM: codes below 0x80 return LTRUE while the key is held
        // (Getchar consumption does not clear the held state); the 0x80 form
        // returns the first held key's code (0 when nothing is held).
        if (argument & 0x80) {
            int32_t found = 0;
            for (size_t code = 1; code < key_state_.size(); ++code) {
                if (key_state_[code] != 0) {
                    found = static_cast<int32_t>(code);
                    break;
                }
            }
            stack_[esp_ - 1] = found;
        } else {
            const size_t code = static_cast<size_t>(argument) & 0xffu;
            stack_[esp_ - 1] =
                (code < key_state_.size() && key_state_[code] != 0) ? -1 : 0;
        }
        last_checkkey_result_ = stack_[esp_ - 1];
        ++eip_;
        break;
    }
    case 134: { // updatelcd: redraw the GVM1 text-layer rows
        int32_t mode;
        if (!pop(mode)) break;
        redrawTextLayer(mode);
        syncGraphicsBuffer(true);
        ++eip_;
        break;
    }
    case 135: { // delay: LavaXVM keeps a 1/256s countdown (cal_delay)
        int32_t milliseconds;
        if (!pop(milliseconds)) break;
        // delay = (a1 & 0x7fff) * 256 / 1000 units of 1/256 s; the PC main
        // loop decrements it every FREQ256 ticks. Sub-unit values wait 0.
        const int32_t units = (milliseconds & 0x7fff) * 256 / 1000;
        if (units > 0) hal_.delayMs(units * 1000 / 256);
        ++eip_;
        break;
    }
    case 194: { // gettime: virtual clock; date fixed, time advances with uptime
        int32_t pointer;
        if (!pop(pointer)) break;
        size_t address;
        if (!resolvePointer(pointer, address)) break;
        if (address + 8 > data_.size()) {
            fail("gettime destination out of range");
            break;
        }
        const uint32_t elapsed = (hal_.millis() - time_origin_ms_) / 1000u;
        const uint32_t seconds = (time_base_seconds_ + elapsed) % 86400u;
        data_[address] = static_cast<uint8_t>(clock_year_ & 0xff);
        data_[address + 1] = static_cast<uint8_t>(clock_year_ >> 8);
        data_[address + 2] = clock_month_;
        data_[address + 3] = clock_day_;
        data_[address + 4] = static_cast<uint8_t>(seconds / 3600u);
        data_[address + 5] = static_cast<uint8_t>((seconds / 60u) % 60u);
        data_[address + 6] = static_cast<uint8_t>(seconds % 60u);
        data_[address + 7] = clock_weekday_;
        ++eip_;
        break;
    }
    case 195: { // settime: LavaXVM stores the full SYSTEMTIME locally
        int32_t pointer;
        if (!pop(pointer)) break;
        size_t address;
        if (!resolvePointer(pointer, address)) break;
        if (address + 8 > data_.size()) {
            fail("settime source out of range");
            break;
        }
        clock_year_ = static_cast<uint16_t>(data_[address] |
                                            (data_[address + 1] << 8));
        clock_month_ = data_[address + 2];
        clock_day_ = data_[address + 3];
        const uint32_t hours = data_[address + 4];
        const uint32_t minutes = data_[address + 5];
        const uint32_t seconds = data_[address + 6];
        // Windows recomputes the weekday from the date; do the same.
        uint32_t year = clock_year_;
        uint32_t month = clock_month_;
        if (month < 3) {
            month += 12;
            year = year >= 1 ? year - 1 : 0;
        }
        const uint32_t k = year % 100;
        const uint32_t j = year / 100;
        const uint32_t h =
            (static_cast<uint32_t>(clock_day_) + 13 * (month + 1) / 5 + k + k / 4 +
             j / 4 + 5 * j) %
            7;
        clock_weekday_ = static_cast<uint8_t>((h + 6) % 7);
        time_base_seconds_ = (hours * 3600u + minutes * 60u + seconds) % 86400u;
        time_origin_ms_ = hal_.millis();
        ++eip_;
        break;
    }
    case 136: { // writeblock: copy VM memory to the canvas
        int32_t address, mode, height, width, y, x;
        if (!pop(address) || !pop(mode) || !pop(height) || !pop(width) ||
            !pop(y) || !pop(x)) break;
        if (width <= 0 || height <= 0) { ++eip_; break; }
        // MyGVM's pWriteBlock does not align x or w (only pGetBlock does).
        // Shenzhou pastes scroll strips at x=148, so masking x here shifted
        // the strips to 144 and broke the map scroll.
        size_t offset;
        if (!resolvePointer(address, offset)) break;
        // Source packing depends on the graph mode: 1bpp bits, 4bpp nibbles
        // or one byte per pixel.
        const size_t row_bytes =
            graph_mode_ == 1 ? static_cast<size_t>((width + 7) / 8)
                             : (graph_mode_ == 4 ? static_cast<size_t>((width + 1) / 2)
                                                 : static_cast<size_t>(width));
        const size_t bytes = row_bytes * static_cast<size_t>(height);
        if (bytes > data_.size() - offset) {
            fail("writeblock out of range");
            break;
        }
        if (!data_.paged()) {
            hal_.writeBlock(x, y, width, height, mode, data_.data() + offset);
        } else {
            data_block_.resize(bytes);
            data_.copyOut(offset, data_block_.data(), bytes);
            hal_.writeBlock(x, y, width, height, mode, data_block_.data());
        }
        ++eip_;
        break;
    }
    case 199: { // getblock: copy the canvas into VM memory
        int32_t address, mode, height, width, y, x;
        if (!pop(address) || !pop(mode) || !pop(height) || !pop(width) ||
            !pop(y) || !pop(x)) break;
        if (width <= 0 || height <= 0) { ++eip_; break; }
        size_t offset;
        if (!resolvePointer(address, offset)) break;
        // c_getblock(): the destination size depends on the graph mode.
        size_t row_bytes = 0;
        if (graph_mode_ == 1) {
            row_bytes = static_cast<size_t>(static_cast<uint16_t>(width) >> 3);
        } else if (graph_mode_ == 4) {
            row_bytes = static_cast<size_t>(
                (static_cast<uint16_t>(width) & 0xfff8u) >> 1);
        } else {
            row_bytes = static_cast<size_t>(static_cast<uint16_t>(width));
        }
        const size_t bytes = row_bytes * static_cast<size_t>(height);
        if (bytes > data_.size() - offset) {
            fail("getblock out of range");
            break;
        }
        if (!data_.paged()) {
            hal_.getBlock(x, y, width, height, mode, data_.data() + offset);
        } else {
            data_block_.resize(bytes);
            hal_.getBlock(x, y, width, height, mode, data_block_.data());
            data_.copyIn(offset, data_block_.data(), bytes);
        }
        ++eip_;
        break;
    }
    case 132: { // strlen
        if (esp_ == 0) { fail("stack underflow"); break; }
        size_t offset, length;
        last_strlen_pointer_ = stack_[esp_ - 1];
        if (!resolvePointer(stack_[esp_ - 1], offset) ||
            !stringLength(offset, length)) break;
        last_strlen_result_ = static_cast<int32_t>(length);
        stack_[esp_ - 1] = static_cast<int32_t>(length);
        ++eip_;
        break;
    }
    case 155: case 156: case 157: case 158: case 159: case 160:
    case 161: case 162: case 163: case 164: case 165: { // isXXXXX
        if (esp_ == 0) { fail("stack underflow"); break; }
        const int value = static_cast<unsigned char>(stack_[esp_ - 1] & 0xff);
        int result = 0;
        switch (opcode) {
        case 155: result = std::isalnum(value); break;
        case 156: result = std::isalpha(value); break;
        case 157: result = std::iscntrl(value); break;
        case 158: result = std::isdigit(value); break;
        case 159: result = std::isgraph(value); break;
        case 160: result = std::islower(value); break;
        case 161: result = std::isprint(value); break;
        case 162: result = std::ispunct(value); break;
        case 163: result = std::isspace(value); break;
        case 164: result = std::isupper(value); break;
        case 165: result = std::isxdigit(value); break;
        default: break;
        }
        stack_[esp_ - 1] = result;
        ++eip_;
        break;
    }
    case 187: { // getms: milliseconds scaled to 0..255
        const uint32_t value = (hal_.millis() << 8) / 1000u;
        if (!push(static_cast<int32_t>(value & 0xffu))) break;
        ++eip_;
        break;
    }
    case 197: { // xdraw: shift/mirror the viewport
        int32_t mode;
        if (!pop(mode)) break;
        hal_.xdraw(mode);
        syncGraphicsBuffer(false);
        ++eip_;
        break;
    }
    case 166: { // strcat
        int32_t source_pointer, destination_pointer;
        if (!pop(source_pointer) || !pop(destination_pointer)) break;
        size_t source, destination, source_length, destination_length;
        if (!resolvePointer(source_pointer, source) ||
            !resolvePointer(destination_pointer, destination) ||
            !stringLength(source, source_length) ||
            !stringLength(destination, destination_length)) break;
        if (source_length + 1 > data_.size() - destination - destination_length) {
            fail("strcat destination out of range");
            break;
        }
        data_.move(destination + destination_length, source, source_length + 1);
        ++eip_;
        break;
    }
    case 167: { // strchr
        int32_t character;
        if (!pop(character)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        size_t offset, length;
        if (!resolvePointer(stack_[esp_ - 1], offset) || !stringLength(offset, length)) break;
        int32_t found = 0;
        for (size_t i = 0; i <= length; ++i) {
            if (data_[offset + i] == static_cast<uint8_t>(character & 0xff)) {
                found = static_cast<int32_t>(offset + i);
                break;
            }
        }
        stack_[esp_ - 1] = found;
        ++eip_;
        break;
    }
    case 168: { // strcmp
        int32_t other_pointer;
        if (!pop(other_pointer)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        size_t other, mine, other_length, my_length;
        if (!resolvePointer(other_pointer, other) ||
            !resolvePointer(stack_[esp_ - 1], mine) ||
            !stringLength(other, other_length) || !stringLength(mine, my_length)) break;
        const size_t common = my_length < other_length ? my_length : other_length;
        const int raw = data_.compare(mine, other, common);
        // LavaXVM c_strcmp() normalises the result to -1/0/1.
        stack_[esp_ - 1] =
            raw != 0 ? (raw < 0 ? -1 : 1)
                     : (my_length < other_length ? -1 : (my_length > other_length ? 1 : 0));
        ++eip_;
        break;
    }
    case 169: { // strstr
        int32_t needle_pointer;
        if (!pop(needle_pointer)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        size_t needle, haystack, needle_length, haystack_length;
        if (!resolvePointer(needle_pointer, needle) ||
            !resolvePointer(stack_[esp_ - 1], haystack) ||
            !stringLength(needle, needle_length) ||
            !stringLength(haystack, haystack_length)) break;
        int32_t found = 0;
        for (size_t i = 0; i + needle_length <= haystack_length; ++i) {
            if (data_.compare(haystack + i, needle, needle_length) == 0) {
                found = static_cast<int32_t>(haystack + i);
                break;
            }
        }
        stack_[esp_ - 1] = found;
        ++eip_;
        break;
    }
    case 170: // tolower
    case 171: { // toupper
        if (esp_ == 0) { fail("stack underflow"); break; }
        const int value = static_cast<unsigned char>(stack_[esp_ - 1] & 0xff);
        stack_[esp_ - 1] = opcode == 170 ? std::tolower(value) : std::toupper(value);
        ++eip_;
        break;
    }
    case 172: { // memset
        int32_t count, value, destination_pointer;
        if (!pop(count) || !pop(value) || !pop(destination_pointer)) break;
        size_t destination;
        if (!resolvePointer(destination_pointer, destination)) break;
        if (count < 0 || static_cast<size_t>(count) > data_.size() - destination) {
            fail("memset out of range");
            break;
        }
        data_.fill(destination, static_cast<uint8_t>(value & 0xff),
                   static_cast<size_t>(count));
        ++eip_;
        break;
    }
    case 173: // memcpy
    case 189: { // memmove
        int32_t count, source_pointer, destination_pointer;
        if (!pop(count) || !pop(source_pointer) || !pop(destination_pointer)) break;
        size_t source, destination;
        if (!resolvePointer(source_pointer, source) ||
            !resolvePointer(destination_pointer, destination)) break;
        if (count < 0 || static_cast<size_t>(count) > data_.size() - source ||
            static_cast<size_t>(count) > data_.size() - destination) {
            fail("memcpy out of range");
            break;
        }
        data_.move(destination, source, static_cast<size_t>(count));
        ++eip_;
        break;
    }
    case 152: { // circle(x, y, r, fill, mode)
        int32_t mode, fill, radius, y, x;
        if (!pop(mode) || !pop(fill) || !pop(radius) || !pop(y) || !pop(x)) break;
        // c_circle flips bit 64: set means the offscreen buffer.
        hal_.ellipse(x, y, radius, radius, fill, mode ^ 64);
        syncGraphicsBuffer((mode & 64) != 0);
        ++eip_;
        break;
    }
    case 153: { // ellipse(x, y, rx, ry, fill, mode)
        int32_t mode, fill, ry, rx, y, x;
        if (!pop(mode) || !pop(fill) || !pop(ry) || !pop(rx) || !pop(y) || !pop(x)) break;
        hal_.ellipse(x, y, rx, ry, fill, mode ^ 64);
        syncGraphicsBuffer((mode & 64) != 0);
        ++eip_;
        break;
    }
    case 148: { // point(x, y, mode)
        int32_t mode, y, x;
        if (!pop(mode) || !pop(y) || !pop(x)) break;
        // c_point flips bit 64: set means the offscreen buffer.
        hal_.point(x, y, mode ^ 64);
        syncGraphicsBuffer((mode & 64) != 0);
        ++eip_;
        break;
    }
    case 154: { // beep: LavaXVM/MyGVM consume no argument
        ++eip_;
        break;
    }
    case 151: { // box(x1,y1,x2,y2,fill,mode)
        // LavaXVM c_box: no_buf is forced to the visible buffer and only the
        // low two mode bits are used; any nonzero fill value fills.
        int32_t mode, fill, y2, x2, y1, x1;
        if (!pop(mode) || !pop(fill) || !pop(y2) || !pop(x2) || !pop(y1) || !pop(x1)) break;
        const int32_t target_mode = mode | 64; // c_box forces the visible buffer
        if (fill != 0) {
            hal_.fillRect(x1, y1, x2, y2, target_mode);
        } else {
            hal_.rect(x1, y1, x2, y2, target_mode);
        }
        syncGraphicsBuffer(true);
        ++eip_;
        break;
    }
    case 198: { // releasekey: LavaXVM c_releasekey
        int32_t key;
        if (!pop(key)) break;
        if (key & 0x80) {
            // LavaXVM clears lav_key and every cur_keyb bit. The next input
            // poll compares the cleared state with the physical keyboard and
            // therefore latches keys that are still held as fresh key-downs.
            pending_key_ = 0;
            for (size_t code = 1; code < key_state_.size(); ++code) {
                key_state_[code] = 0;
                key_reported_[code] = 0;
                key_physical_[code] = 0;
            }
        } else if (key > 0 && key < static_cast<int32_t>(key_state_.size())) {
            key_state_[key] = 0;
            key_reported_[key] = 0;
            if (pending_key_ == key) pending_key_ = 0;
            key_physical_[key] = 0;
        }
        ++eip_;
        break;
    }
    case 150: { // Line; low mode bits: 0 erase, 1 draw, 2 invert, 3 no-op
        int32_t mode, y1, x1, y0, x0;
        if (!pop(mode) || !pop(y1) || !pop(x1) || !pop(y0) || !pop(x0)) break;
        // c_line flips bit 64: set means the offscreen buffer.
        hal_.line(x0, y0, x1, y1, mode ^ 64);
        syncGraphicsBuffer((mode & 64) == 0); // pDrawLine updates GRAPH when bit 64 is clear
        ++eip_;
        break;
    }
    case 26: // push_text
    case 27: // push_graph
    case 66: { // push_gbuf: LavaX 3.x no longer supports these memory views
        // LavaXVM pushes 0, then bad_exit() (exit code -1).
        exit_code_ = -1;
        closeAllFiles();
        status_ = VmStatus::kFinished;
        break;
    }
    case 67: { // secret: inline secret byte
        if (!requireBytes(2)) break;
        secret_ = code_[eip_ + 1];
        eip_ += 2;
        break;
    }
    case 68: // loadall: no-op
        ++eip_;
        break;
    case 84: { // int -> float
        int32_t value;
        if (!pop(value)) break;
        if (!push(floatToBits(static_cast<float>(value)))) break;
        ++eip_;
        break;
    }
    case 85: { // float -> int
        int32_t bits;
        if (!pop(bits)) break;
        if (!push(static_cast<int32_t>(bitsToFloat(bits)))) break;
        ++eip_;
        break;
    }
    case 86: // float op float
    case 87: // float op int
    case 88: // int op float
    case 89:
    case 90:
    case 91:
    case 92:
    case 93:
    case 94:
    case 95:
    case 96:
    case 97: {
        if (esp_ < 2) { fail("stack underflow"); break; }
        const int32_t left = stack_[esp_ - 2];
        const int32_t right = stack_[esp_ - 1];
        const float left_float = bitsToFloat(left);
        const float right_float = bitsToFloat(right);
        float result = 0.0f;
        switch (opcode) {
        case 86: result = left_float + right_float; break;
        case 87: result = left_float + static_cast<float>(right); break;
        case 88: result = static_cast<float>(left) + right_float; break;
        case 89: result = left_float - right_float; break;
        case 90: result = left_float - static_cast<float>(right); break;
        case 91: result = static_cast<float>(left) - right_float; break;
        case 92: result = left_float * right_float; break;
        case 93: result = left_float * static_cast<float>(right); break;
        case 94: result = static_cast<float>(left) * right_float; break;
        case 95:
            if (right == 0) { badExit("division by zero"); break; }
            result = left_float / right_float;
            break;
        case 96:
            if (right == 0) { badExit("division by zero"); break; }
            result = left_float / static_cast<float>(right);
            break;
        case 97:
            if (right == 0) { badExit("division by zero"); break; }
            result = static_cast<float>(left) / right_float;
            break;
        default: break;
        }
        if (status_ != VmStatus::kRunning) break;
        --esp_;
        stack_[esp_ - 1] = floatToBits(result);
        ++eip_;
        break;
    }
    case 98: { // negate float
        int32_t bits;
        if (!pop(bits)) break;
        if (!push(floatToBits(0.0f - bitsToFloat(bits)))) break;
        ++eip_;
        break;
    }
    case 99: // float comparisons
    case 100:
    case 101:
    case 102:
    case 103:
    case 104: {
        if (esp_ < 2) { fail("stack underflow"); break; }
        const float left = bitsToFloat(stack_[esp_ - 2]);
        const float right = bitsToFloat(stack_[esp_ - 1]);
        bool value = false;
        switch (opcode) {
        case 99: value = left < right; break;
        case 100: value = left > right; break;
        case 101: value = left == right; break;
        case 102: value = left != right; break;
        case 103: value = left <= right; break;
        default: value = left >= right; break;
        }
        --esp_;
        stack_[esp_ - 1] = value ? -1 : 0;
        ++eip_;
        break;
    }
    case 105: { // f0: clear the float sign bit
        if (esp_ == 0) { fail("stack underflow"); break; }
        stack_[esp_ - 1] &= 0x7fffffff;
        ++eip_;
        break;
    }
    case 106: { // add 2-byte tag (LavaXVM c_ciptr)
        if (esp_ == 0) { fail("stack underflow"); break; }
        stack_[esp_ - 1] = static_cast<int32_t>(
            (static_cast<uint32_t>(stack_[esp_ - 1]) & addressMask()) | wordTag());
        ++eip_;
        break;
    }
    case 107: { // add 4-byte tag (LavaXVM c_clptr)
        if (esp_ == 0) { fail("stack underflow"); break; }
        stack_[esp_ - 1] = static_cast<int32_t>(
            (static_cast<uint32_t>(stack_[esp_ - 1]) & addressMask()) | longTag());
        ++eip_;
        break;
    }
    case 108: { // cast to char
        if (esp_ == 0) { fail("stack underflow"); break; }
        stack_[esp_ - 1] &= 0xff;
        ++eip_;
        break;
    }
    case 109: { // cast to signed int16
        if (esp_ == 0) { fail("stack underflow"); break; }
        int32_t value = stack_[esp_ - 1] & 0xffff;
        if ((value & 0x8000) != 0) value |= static_cast<int32_t>(0xffff0000u);
        stack_[esp_ - 1] = value;
        ++eip_;
        break;
    }
    case 110: { // letx: store with an inline size tag
        if (!requireBytes(2)) break;
        if (esp_ < 2) { fail("stack underflow"); break; }
        int32_t tag = code_[eip_ + 1];
        if ((tag & 0x80) != 0) {
            stack_[esp_ - 2] += ebp_;
        }
        tag &= 0x7f;
        const uint8_t size = tag == 1 ? 1 : (tag == 2 ? 2 : 4);
        int32_t address = stack_[esp_ - 2];
        const int32_t value = stack_[esp_ - 1];
        if (address < 0 || static_cast<size_t>(address) >= data_.size() ||
            static_cast<size_t>(size) > data_.size() - static_cast<size_t>(address)) {
            fail("letx address out of range");
            break;
        }
        if (!storeData(static_cast<size_t>(address), size, value)) break;
        stack_[esp_ - 2] = value;
        --esp_;
        eip_ += 2;
        break;
    }
    case 111: { // push_ax: top = index + inline address (LavaXVM get_gaddr)
        const size_t ab = addressBytes();
        if (!requireBytes(1 + ab)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        uint32_t immediate = 0;
        readAddressOperand(eip_ + 1, immediate);
        stack_[esp_ - 1] = static_cast<int32_t>(
            ((static_cast<uint32_t>(stack_[esp_ - 1]) & addressMask()) + immediate) &
            addressMask());
        eip_ += 1 + ab;
        break;
    }
    case 112: { // idx: pre/post increment and decrement in memory
        if (!requireBytes(2)) break;
        if (esp_ == 0) { fail("stack underflow"); break; }
        int32_t address = stack_[esp_ - 1];
        const int32_t tag = code_[eip_ + 1];
        if ((tag & 0x80) != 0) address += ebp_;
        const uint8_t size = static_cast<uint8_t>(tag & 0x1f);
        const uint8_t step = static_cast<uint8_t>((tag >> 5) & 3);
        const uint8_t real_size = size == 1 ? 1 : (size == 2 ? 2 : 4);
        if (address < 0 || static_cast<size_t>(address) >= data_.size() ||
            static_cast<size_t>(real_size) > data_.size() - static_cast<size_t>(address)) {
            fail("idx address out of range");
            break;
        }
        int32_t value = 0;
        if (!loadData(static_cast<size_t>(address), real_size, value)) break;
        // LavaXVM cal_idx(): step 0/1 push the incremented value (pre), step
        // 2/3 push the old value (post); all four write the incremented or
        // decremented value back.
        int32_t stored = value;
        if (step == 0 || step == 2) {
            ++stored;
        } else {
            --stored;
        }
        stack_[esp_ - 1] = (step <= 1) ? stored : value;
        if (!storeData(static_cast<size_t>(address), real_size, stored)) break;
        eip_ += 2;
        break;
    }
    case 113: { // pass: skip one inline byte
        if (!requireBytes(2)) break;
        eip_ += 2;
        break;
    }
    case 114: // void: no-op
        ++eip_;
        break;
    case 115: // debug: inline line number, no runtime effect
    case 116: { // funcid: inline function id, no runtime effect
        if (!requireBytes(4)) break;
        eip_ += 4;
        break;
    }
    default: {
        std::ostringstream message;
        message << "unsupported opcode " << static_cast<unsigned>(opcode);
        fail(message.str());
        break;
    }
    }
    return status_;
}

} // namespace lava
