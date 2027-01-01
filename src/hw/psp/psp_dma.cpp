#include "hw/psp/psp_dma.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace vitaemu {
namespace {

constexpr Addr kPhysical = 0x1FFFFFFF;  // drivers may leave an address's segment bits on
constexpr std::uint32_t kCount = 0xFFF, kSourceStep = 1u << 26, kDestinationStep = 1u << 27, kTell = 1u << 31;
constexpr unsigned kLongestList = 0x10000;
// A channel's configuration word.
constexpr std::uint32_t kEnable = 1u << 0, kFlow = 7u << 11, kTellDone = 1u << 15, kHalt = 1u << 18;

// 160ths of a clock of the bus for a byte, by whether it comes from the video RAM and goes there: large copies, as they
// were timed on a PSP (126, 222, 308 and 240 MB a second at 111 MHz).
constexpr std::uint64_t kSpent[2][2] = {{141, 80}, {58, 74}};

bool in_video(Addr addr) { return addr >= pspmap::edram && addr < pspmap::main; }

void words_only(Diagnostics& diag, const Device& device, Addr offset, unsigned size) {
    if (size != 4)
        psp_refuse(diag, "unknown access", device.name(), offset, "only words are known");
}

}  // namespace

// ---------------------------------------------------------------- the transfer itself

void PspDmaEngine::copy(const PspDmaBlock& block, unsigned widest, const char* device, Addr offset) {
    const unsigned source = block.attr >> 18 & 7;
    const unsigned destination = block.attr >> 21 & 7;
    if (source > widest || destination > widest)
        psp_refuse(diag_, "unknown value", device, offset, "a transfer width it does not have");
    const std::uint32_t read = 1u << source;
    const std::uint32_t write = 1u << destination;
    const std::uint32_t bytes = (block.attr & kCount) << source;
    const std::uint32_t step = std::max(read, write);
    const Addr from = block.src & kPhysical;
    const Addr to = block.dst & kPhysical;
    if (bytes % write || (from & (read - 1)) || (to & (write - 1)) || (bytes % step))
        psp_refuse(diag_, "unknown value", device, offset, "a transfer not aligned to its widths");
    if (!bytes)
        return;
    spent_ += bytes * kSpent[in_video(from)][in_video(to)];
    std::uint8_t piece[16];  // the widest step
    for (std::uint32_t at = 0; at < bytes; at += step) {
        const bool still_source = !(block.attr & kSourceStep);
        const bool still_destination = !(block.attr & kDestinationStep);
        // An address that stays is read, or written, over and over.
        const std::uint8_t* s = bus_.ram(still_source ? from : from + at, still_source ? read : step);
        std::uint8_t* d = bus_.ram(still_destination ? to : to + at, still_destination ? write : step);
        if (!s || !d)
            psp_refuse(diag_, "unmapped access", device, offset, "a transfer outside memory");
        if (still_source) {
            for (std::uint32_t i = 0; i < step; i += read)
                std::memcpy(piece + i, s, read);
        } else {
            std::memcpy(piece, s, step);
        }
        if (still_destination) {
            std::memcpy(d, piece + step - write, write);
        } else {
            std::memcpy(d, piece, step);
        }
    }
    if (on_written)
        on_written(to, (block.attr & kDestinationStep) ? bytes : write);
}

bool PspDmaEngine::run(PspDmaBlock& block, unsigned widest, const char* device, Addr offset) {
    bool tell = false;
    spent_ = 0;
    for (unsigned n = 0;; n++) {
        if (n == kLongestList)
            psp_refuse(diag_, "unknown value", device, offset, "a list that does not end");
        copy(block, widest, device, offset);
        tell = tell || (block.attr & kTell);
        const std::uint32_t bytes = (block.attr & kCount) << (block.attr >> 18 & 7);
        if (block.attr & kSourceStep)
            block.src += bytes;
        if (block.attr & kDestinationStep)
            block.dst += bytes;
        block.attr &= ~kCount;
        const Addr next = block.next & kPhysical & ~3u;  // bit 0 names a bus master
        if (!next)
            return tell;
        const std::uint8_t* at = bus_.ram(next, sizeof(PspDmaBlock));
        if (!at)
            psp_refuse(diag_, "unmapped access", device, offset, "a list outside memory");
        std::memcpy(&block, at, sizeof block);  // the host is little-endian, as the guest is
    }
}

void PspDmaEngine::take_time(PspClock& clock, std::function<std::uint64_t()> bus_hz) {
    clock_ = &clock;
    bus_hz_ = std::move(bus_hz);
}

std::uint64_t PspDmaEngine::when_over(std::function<void()> over) {
    if (!clock_) {
        over();
        return 0;
    }
    const std::uint64_t khz = std::max<std::uint64_t>(bus_hz_() / 1000, 1);
    return clock_->at(clock_->now() + (spent_ + 159) / 160 * 1'000'000'000 / khz, std::move(over));
}

// ---------------------------------------------------------------- DMACplus
//
// 0x04 ends seen, 0x08 writes them off; 0x0C, 0x10 the same for errors, of which there are
// none here; 0x14, 0x18 both before the channel's say whether to interrupt.

PspFrame PspDmacPlus::frame() const {
    // The register's 0 is 8-8-8-8 and 1 to 3 the formats of 16 bits, one more than everywhere else:
    // display.prx turns its own number n into 57 >> 2n & 3.
    const std::uint32_t format = (lcd_[1] + 3) & 3;
    return {(lcd_[4] & 1) != 0, lcd_[0] & kPhysical, format, lcd_[2], lcd_[3]};
}

void PspDmacPlus::update() { irq_.set(pspirq::dmacplus, (done_ & telling_) != 0); }

std::uint32_t PspDmacPlus::read(Addr offset, unsigned size) {
    words_only(diag_, *this, offset, size);
    switch (offset) {
    case 0x04: return done_ & telling_;
    case 0x0C:
    case 0x18: return 0;
    case 0x14: return done_;
    case 0x100:
    case 0x104:
    case 0x108:
    case 0x10C:
    case 0x110: return lcd_[(offset - 0x100) / 4];
    case 0x1C0: return copy_.src;
    case 0x1C4: return copy_.dst;
    case 0x1C8: return copy_.next;
    case 0x1CC: return copy_.attr;
    case 0x1D0: return config_;
    default: break;
    }
    if (offset >= 0x120 && offset < 0x1C0)
        psp_refuse(diag_, "unknown register", name(), offset, "channels 1 to 3 are calls to the ARM, not hardware");
    psp_refuse(diag_, "unknown register", name(), offset, "read");
}

void PspDmacPlus::write(Addr offset, unsigned size, std::uint32_t value) {
    words_only(diag_, *this, offset, size);
    switch (offset) {
    case 0x08: done_ &= ~value; break;
    case 0x10: break;
    case 0x104:
        if (value > 3)
            psp_refuse(diag_, "unknown value", name(), offset, "a picture format");
        lcd_[1] = value;
        break;
    case 0x110:
        if (value & ~3u)
            psp_refuse(diag_, "unknown value", name(), offset, "the display's channel");
        lcd_[4] = value;
        break;
    case 0x100:
    case 0x108:
    case 0x10C: lcd_[(offset - 0x100) / 4] = value; break;
    case 0x1C0: copy_.src = value; break;
    case 0x1C4: copy_.dst = value; break;
    case 0x1C8: copy_.next = value; break;
    case 0x1CC: copy_.attr = value; break;
    case 0x1D0:
        if (busy_)
            engine_.cancel(std::exchange(busy_, 0));  // whoever writes here no longer waits for its end
        config_ = value;
        if (value & kEnable) {
            if (value & kFlow)
                psp_refuse(diag_, "unknown value", name(), offset, "channel 4 copies memory to memory only");
            const bool tell = engine_.run(copy_, 4, name(), offset);
            busy_ = engine_.when_over([this, tell] { over(tell); });
        }
        break;
    default:
        if (offset >= 0x120 && offset < 0x1C0)
            psp_refuse(diag_, "unknown register", name(), offset, "channels 1 to 3 are calls to the ARM, not hardware");
        psp_refuse(diag_, "unknown register", name(), offset, "write");
    }
    update();
}

void PspDmacPlus::over(bool tell) {
    busy_ = 0;
    if (tell) {
        done_ |= 1u << 4;
        telling_ = (config_ & kTellDone) ? telling_ | 1u << 4 : telling_ & ~(1u << 4);
    }
    config_ &= ~kEnable;
    update();
}

void PspDmacPlus::reset() {
    if (busy_)
        engine_.cancel(std::exchange(busy_, 0));
    std::ranges::fill(lcd_, 0u);
    copy_ = {};
    config_ = done_ = telling_ = 0;
    update();
}

// ---------------------------------------------------------------- the general controllers

void PspDmac::update() { irq_.set(source_, (done_ & telling_) != 0); }

void PspDmac::start(unsigned n) {
    Channel& c = channels_[n];
    if (!(config_ & 1) || !(c.config & kEnable) || (c.config & kHalt) || c.busy)
        return;
    const Addr offset = 0x110 + n * 0x20;
    if (c.config & kFlow)
        psp_refuse(diag_, "unknown value", name_, offset, "a transfer with a peripheral");
    const bool tell = engine_.run(c.block, 2, name_, offset);
    c.busy = engine_.when_over([this, n, tell] { over(n, tell); });
}

void PspDmac::over(unsigned n, bool tell) {
    Channel& c = channels_[n];
    c.busy = 0;
    c.config &= ~kEnable;
    if (tell) {
        done_ |= 1u << n;
        telling_ = (c.config & kTellDone) ? telling_ | 1u << n : telling_ & ~(1u << n);
    }
    update();
}

std::uint32_t PspDmac::read(Addr offset, unsigned size) {
    words_only(diag_, *this, offset, size);
    switch (offset) {
    case 0x00:
    case 0x04: return done_ & telling_;
    case 0x0C:
    case 0x18: return 0;  // errors: a bad transfer stops the run instead
    case 0x14: return done_;
    case 0x1C: {  // those still at it
        std::uint32_t busy = 0;
        for (unsigned n = 0; n < kChannels; n++)
            busy |= (channels_[n].busy ? 1u : 0u) << n;
        return busy;
    }
    case 0x30: return config_;
    case 0x34: return sync_;
    default: break;
    }
    if (offset >= 0x100 && offset < 0x100 + kChannels * 0x20) {
        const Channel& c = channels_[(offset - 0x100) / 0x20];
        switch (offset & 0x1F) {
        case 0x00: return c.block.src;
        case 0x04: return c.block.dst;
        case 0x08: return c.block.next;
        case 0x0C: return c.block.attr;
        case 0x10: return c.config;
        default: break;
        }
    }
    psp_refuse(diag_, "unknown register", name_, offset, "read");
}

void PspDmac::write(Addr offset, unsigned size, std::uint32_t value) {
    words_only(diag_, *this, offset, size);
    switch (offset) {
    case 0x08: done_ &= ~value; break;
    case 0x10: break;
    case 0x30:
        if (value & ~1u)
            psp_refuse(diag_, "unknown value", name_, offset, "only the enable is known");
        config_ = value;
        for (unsigned n = 0; n < kChannels; n++)
            start(n);
        break;
    case 0x34: sync_ = value; break;
    default: {
        if (offset < 0x100 || offset >= 0x100 + kChannels * 0x20 || (offset & 0x1F) > 0x10)
            psp_refuse(diag_, "unknown register", name_, offset, "write");
        const unsigned n = (offset - 0x100) / 0x20;
        Channel& c = channels_[n];
        switch (offset & 0x1F) {
        case 0x00: c.block.src = value; break;
        case 0x04: c.block.dst = value; break;
        case 0x08: c.block.next = value; break;
        case 0x0C: c.block.attr = value; break;
        default:
            if (c.busy)
                engine_.cancel(std::exchange(c.busy, 0));
            c.config = value;
            start(n);
            break;
        }
    }
    }
    update();
}

void PspDmac::reset() {
    for (const Channel& c : channels_) {
        if (c.busy)
            engine_.cancel(c.busy);
    }
    channels_ = {};
    config_ = sync_ = done_ = telling_ = 0;
    update();
}

}  // namespace vitaemu
