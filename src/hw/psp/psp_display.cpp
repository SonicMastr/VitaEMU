#include "hw/psp/psp_display.h"

#include <array>
#include <cstring>

namespace vitaemu {
namespace {

void words_only(Diagnostics& diag, const Device& device, Addr offset, unsigned size) {
    if (size != 4)
        psp_refuse(diag, "unknown access", device.name(), offset, "only words are known");
}

// A PSP pixel, red lowest, as four bytes red first.
std::uint32_t expand(std::uint32_t pixel, std::uint32_t format) {
    const auto wide = [](std::uint32_t v, unsigned bits) {  // the high bits again below
        return bits == 4 ? v * 17 : v << (8 - bits) | v >> (2 * bits - 8);
    };
    std::uint32_t r;
    std::uint32_t g;
    std::uint32_t b;
    switch (format) {
    case 0:  // 5-6-5
        r = wide(pixel & 31, 5);
        g = wide(pixel >> 5 & 63, 6);
        b = wide(pixel >> 11 & 31, 5);
        break;
    case 1:  // 5-5-5-1
        r = wide(pixel & 31, 5);
        g = wide(pixel >> 5 & 31, 5);
        b = wide(pixel >> 10 & 31, 5);
        break;
    case 2:  // 4-4-4-4
        r = wide(pixel & 15, 4);
        g = wide(pixel >> 4 & 15, 4);
        b = wide(pixel >> 8 & 15, 4);
        break;
    default:
        r = pixel & 255;
        g = pixel >> 8 & 255;
        b = pixel >> 16 & 255;
        break;
    }
    return r | g << 8 | b << 16 | 0xFF000000u;  // the display has no use for an alpha
}

}  // namespace

// ---------------------------------------------------------------- the LCD controller
//
// 0x00 bit 0 on; 0x10-0x1C and 0x20-0x2C the parts of a line and of a frame; 0x30, 0x34
// where the beam is; 0x40-0x4C the window; 0x50 a vertical blank has begun; 0x70 the output;
// from 0x180 the scaler of later chips, which must stay off.

namespace {
constexpr std::array<Addr, 25> kLcdcWords = {0x00,  0x04,  0x08,  0x10,  0x14,  0x18,  0x1C, 0x20,  0x24,
                                             0x28,  0x2C,  0x40,  0x44,  0x48,  0x4C,  0x70, 0x180, 0x184,
                                             0x188, 0x18C, 0x190, 0x194, 0x198, 0x1A0, 0x1B0};
constexpr Addr kCounterH = 0x30, kCounterV = 0x34, kBlank = 0x50, kScaler = 0x180, kLater = 0x200;

bool lcdc_word(Addr offset) {
    for (const Addr a : kLcdcWords) {
        if (a == offset)
            return true;
    }
    return offset == kLater;
}
}  // namespace

std::uint64_t PspLcdc::line_dots() const { return std::uint64_t{reg(0x10)} + reg(0x14) + reg(0x18) + reg(0x1C); }
std::uint64_t PspLcdc::lines() const { return std::uint64_t{reg(0x20)} + reg(0x24) + reg(0x28) + reg(0x2C); }

Picoseconds PspLcdc::time_of(std::uint64_t dot) const {
    return started_ + (dot * 1'000'000 + kDotHz / 1'000'000 - 1) / (kDotHz / 1'000'000);
}

// A frame begins with the lines that are shown; the blank follows them.
void PspLcdc::schedule() {
    if (!line_dots() || !lines() || !reg(0x2C) || line_dots() > 0x10000 || lines() > 0x1000)
        psp_refuse(diag_, "unknown value", name(), 0, "switched on without a picture's timing");
    event_ = clock_.at(time_of(frame_ + std::uint64_t{reg(0x2C)} * line_dots()), [this] {
        event_ = 0;
        blank_seen_ = true;
        irq_.latch(pspirq::vblank);
        if (on_vblank)
            on_vblank();
        // The next frame begins at the end of this one.
        const std::uint64_t dots = line_dots();
        const std::uint64_t count = lines();
        frame_ += dots * count;
        schedule();
    });
}

std::uint64_t PspLcdc::count_at(bool sync) const {
    if (!(reg(0) & 1) || !line_dots() || !lines())
        return sync ? sync_before_ : lines_before_;
    const std::uint64_t line = (clock_.now() - started_) * (kDotHz / 1'000'000) / 1'000'000 / line_dots();
    // Kept where the sync ends, before the line that begins there counts: the driver takes count - kept - 1 + 4 for
    // the line in the blank, whose first four are the front porch and the sync.
    const std::uint64_t first = std::uint64_t{reg(0x2C)} + reg(0x20) + reg(0x24);
    if (!sync)
        return lines_before_ + line;
    return line < first ? sync_before_ : lines_before_ + line - (line - first) % lines() - 1;
}

std::uint32_t PspLcdc::read(Addr offset, unsigned size) {
    words_only(diag_, *this, offset, size);
    if (offset == kBlank)
        return blank_seen_;
    if (offset == kCounterH || offset == kCounterV) {
        if (!(reg(0) & 1) || !line_dots() || !lines())
            return 0;
        const std::uint64_t dot = (clock_.now() - started_) * (kDotHz / 1'000'000) / 1'000'000;
        const std::uint64_t line = line_dots();
        const std::uint64_t count = lines();
        const std::uint64_t in_frame = dot % (line * count);
        return static_cast<std::uint32_t>(offset == kCounterH ? in_frame % line : in_frame / line);
    }
    if (lcdc_word(offset))
        return reg(offset);
    psp_refuse(diag_, "unknown register", name(), offset, "read");
}

void PspLcdc::write(Addr offset, unsigned size, std::uint32_t value) {
    words_only(diag_, *this, offset, size);
    if (offset == kBlank) {
        if (value & 1)
            blank_seen_ = false;
        return;
    }
    if (!lcdc_word(offset))
        psp_refuse(diag_, "unknown register", name(), offset, "write");
    if (offset == kScaler && value)
        psp_refuse(diag_, "unknown value", name(), offset, "the scaler is not modelled");
    const bool was = reg(0) & 1;
    if (offset == 0 && was && !(value & 1)) {
        const std::uint64_t at = line_count();
        const std::uint64_t at_sync = line_count_at_sync();
        lines_before_ = at;
        sync_before_ = at_sync;
    }
    words_[offset / 4] = value;
    if (offset != 0)
        return;
    if (!was && (value & 1)) {
        started_ = clock_.now();
        frame_ = 0;
        schedule();
    } else if (was && !(value & 1)) {
        if (event_)
            clock_.cancel(event_);
        event_ = 0;
    }
}

void PspLcdc::reset() {
    if (event_)
        clock_.cancel(event_);
    event_ = 0;
    words_ = {};
    blank_seen_ = false;
    lines_before_ = sync_before_ = 0;
}

// ---------------------------------------------------------------- the line timer
//
// 0x00 the mode, 0x04 the count, 0x08 the count at the last sync, 0x0C the largest count,
// 0x10 and 0x14 what it is compared with, 0x20 whether a write is still on its way (never),
// 0x24 go.

std::uint32_t PspLineTimer::read(Addr offset, unsigned size) {
    words_only(diag_, *this, offset, size);
    switch (offset) {
    case 0x00: return control_;
    case 0x04: return running_ ? static_cast<std::uint32_t>(lcdc_.line_count() - base_) : 0;
    case 0x08: {
        const std::uint64_t at = lcdc_.line_count_at_sync();
        return running_ && at > base_ ? static_cast<std::uint32_t>(at - base_) : 0;
    }
    case 0x0C: return limit_;
    case 0x20: return 0;
    default: psp_refuse(diag_, "unknown register", name(), offset, "read");
    }
}

void PspLineTimer::write(Addr offset, unsigned size, std::uint32_t value) {
    words_only(diag_, *this, offset, size);
    const auto only = [&](bool known) {
        if (!known)
            psp_refuse(diag_, "unknown value", name(), offset, "not the display driver's use of it");
    };
    switch (offset) {
    case 0x00:
        only(value == 0 || value == kMode);
        control_ = value;
        running_ = running_ && value;
        break;
    case 0x04: only(value == 0 && !running_); break;
    case 0x0C:
        only(value == 0xFFFFFFFF);
        limit_ = value;
        break;
    case 0x10:
    case 0x14: only(value == 0); break;
    case 0x24:
        only(value == 1 && control_ == kMode && source_() == kLines);
        running_ = true;
        base_ = lcdc_.line_count();
        break;
    default: psp_refuse(diag_, "unknown register", name(), offset, "write");
    }
}

void PspLineTimer::reset() {
    control_ = limit_ = 0;
    base_ = 0;
    running_ = false;
}

// ---------------------------------------------------------------- the LCD DMA
//
// The words the ARM's driver writes. 0x00 stops, 0x08 says whether something is still on its
// way (never), 0x30 whether it is busy (never, a picture is taken at once), 0x4C the
// buffer, 0x50 its stride in bytes, 0x94 the format, 0x98 enable, 0xBC the stop sequence,
// 0xC0 bit 24 starts.

namespace {
constexpr Addr kStop = 0x00, kAck = 0x04, kActive = 0x08, kStatus = 0x30, kBuffer = 0x4C, kStride = 0x50,
               kFormat = 0x94, kEnable = 0x98, kStopControl = 0xBC, kStart = 0xC0;
constexpr std::uint32_t kGo = 1u << 24, kResetAll = 0x11100000;
constexpr std::array<Addr, 15> kDmaWords = {0x24, 0x28, 0x34, 0x38, 0x3C,         0x40,   0x4C, 0x50,
                                            0x78, 0x84, 0x94, 0x98, kStopControl, kStart, kAck};
}  // namespace

std::uint32_t PspLcdDma::reg(Addr offset) const {
    const auto it = words_.find(offset);
    return it == words_.end() ? 0 : it->second;
}

std::uint32_t PspLcdDma::read(Addr offset, unsigned size) {
    words_only(diag_, *this, offset, size);
    if (offset == kActive || offset == kStatus || offset == kStop)
        return 0;
    if (offset == kStart)
        return running_ ? kGo : 0;
    for (const Addr a : kDmaWords) {
        if (a == offset)
            return reg(offset);
    }
    psp_refuse(diag_, "unknown register", name(), offset, "read");
}

void PspLcdDma::write(Addr offset, unsigned size, std::uint32_t value) {
    words_only(diag_, *this, offset, size);
    if (offset == kStop) {
        if (value & 1)
            running_ = false;
        return;
    }
    bool known = false;
    for (const Addr a : kDmaWords)
        known = known || a == offset;
    if (!known)
        psp_refuse(diag_, "unknown register", name(), offset, "write");
    if (offset == kStopControl && value == kResetAll) {
        running_ = false;
        words_[offset] = 0;
        return;
    }
    words_[offset] = value;
    if (offset == kStart && (value & kGo)) {
        if (!(reg(kEnable) & 1))
            psp_refuse(diag_, "unknown value", name(), offset, "started without being enabled");
        running_ = true;
    }
}

void PspLcdDma::capture(const PspFrame& frame) {
    if (!running_)
        return;
    const std::uint32_t stride = reg(kStride);
    const std::uint32_t address = reg(kBuffer);
    if (reg(0x34) != kWidth || reg(0x3C) != kHeight || reg(0x38) || reg(0x40) || reg(kFormat) != 2 ||
        stride < kWidth * 4)
        psp_refuse(diag_, "unknown value", name(), kStart, "a buffer of another kind than the driver's");
    const std::size_t size = std::size_t{stride} * (kHeight - 1) + kWidth * 4;
    std::uint8_t* out = nullptr;
    for (const PspBus::Memory& m : memory_) {
        if (address >= m.base && std::uint64_t{address} - m.base + size <= m.ram->bytes().size())
            out = m.ram->bytes().data() + (address - m.base);
    }
    if (!out)
        psp_refuse(diag_, "unmapped access", name(), kBuffer, "the buffer is not in memory");
    if (frame.enabled && frame.width != kWidth)
        psp_refuse(diag_, "unknown value", name(), kStart, "the display is fed with another width than 480");
    const std::uint32_t bytes = frame.format == 3 ? 4 : 2;
    std::array<std::uint32_t, kWidth> line{};
    for (std::uint32_t y = 0; y < kHeight; y++, out += stride) {
        line.fill(0xFF000000u);  // with the channel off, black
        if (frame.enabled) {
            // A stride of 0 shows the same line all the way down: the driver's blank buffer.
            const std::uint8_t* in = bus_.ram(frame.address + y * frame.stride * bytes, kWidth * bytes);
            if (!in)
                psp_refuse(diag_, "unmapped access", "PSP DMACplus", 0x100, "the picture is not in memory");
            for (std::uint32_t x = 0; x < kWidth; x++) {
                std::uint32_t pixel = 0;
                std::memcpy(&pixel, in + x * bytes, bytes);  // little-endian, as the guest is
                line[x] = expand(pixel, frame.format);
            }
        }
        std::memcpy(out, line.data(), kWidth * 4);
    }
    if (on_picture)
        on_picture();
}

void PspLcdDma::reset() {
    words_.clear();
    running_ = false;
}

}  // namespace vitaemu
