#include "hw/soc/pervasive.h"

#include <utility>

namespace vitaemu {

namespace {
std::string hex32(std::uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08x", v);
    return text;
}
}  // namespace

Pervasive::Pervasive(Diagnostics& diag, EventSink events, std::uint32_t revision, std::uint32_t cache_status)
    : diag_(diag), events_(std::move(events)), revision_(revision), cache_status_(cache_status) {
    reset();
}

namespace {
// Bus operations: 1 written to one of the four words (the GPU's, Venezia's, the PSP's RAM
// and its bus) starts it, and it is over when its bit in the status word is set. Writing
// ones to the status word clears those bits. Bit 0 is set from the start; what sets it is
// not known.
constexpr Addr kBusOperations = 0x54, kBusStatus = 0xC0;
constexpr std::uint32_t kStatusAtReset = 1;
constexpr bool is_bus_operation(Addr o) { return o >= kBusOperations && o < kBusOperations + 0x10 && !(o & 3); }
constexpr std::uint32_t bus_status_bit(Addr o) { return 2u << (o - kBusOperations) / 4; }
}  // namespace

void Pervasive::reset() {
    regs_.clear();
    regs_[kPspReset] = 1;  // the PSP is held until somebody lets it go
    bus_status_ = kStatusAtReset;
    vbus_events_ = 0;  // the cable stays where it is
    tell_vbus();
    if (std::exchange(card_events_, 0) && on_memory_card)
        on_memory_card(false);
    if (venezia)
        venezia->reset();
    if (vip)
        vip->reset();
    if (vip_locks)
        vip_locks->reset();
    if (on_psp)
        on_psp();
}

namespace {
// Words SKBL reads, that read 0 here and are not known to be written (STANDINS).
bool is_zero(Addr o) {
    switch (o) {
    case 0x02F0: case 0x0300: case 0x0304: case 0x0308:
        return true;
    default:
        return false;
    }
}
// Resets at 0x1000 and gates at 0x2000 of blocks SKBL starts, by their common offset.
bool is_skbl_block(Addr o) {
    switch (o) {
    case 0x024: case 0x028: case 0x040: case 0x044: case 0x048:  // 0x044: the debug SDIO's function 1
    case 0x050: case 0x054: case 0x058: case 0x05C: case 0x060: case 0x064: case 0x068:  // the DMA controllers
    case 0x154: case 0x158: case 0x164: case 0x170: case 0x174:
        return true;
    default:
        return false;
    }
}
// The same for the blocks the kernel starts.
bool is_kernel_block(Addr o) {
    return (o >= 0x070 && o <= 0x0F0 && o != 0x078 && o != 0x07C && o != 0x09C && !(o >= 0x0B4 && o <= 0x0BC) && o != 0x0EC)
           || (o >= 0x100 && o <= 0x114) || o == 0x010 || o == 0x030 || o == 0x034 || (o >= 0x178 && o <= 0x180);
}
// Says which of the USB ports' analogue parts became ready (they always are). Ones written clear it.
bool is_quiet_state(Addr o) { return o == 0x10F34; }
constexpr Addr kCard = 0x10F40, kCardEvents = 0x10F44, kMsifReset = 0x10B0;
constexpr Addr kUsbReady = 0x10F30, kUsbReset = 0x1090, kUsbGate = 0x2090, kVbus = 0x10F50, kVbusEvents = 0x10F54, kVbusMask = 0x10F58;
constexpr unsigned kUsbPorts = 3;
constexpr Addr kVeneziaReset = 0x1030, kVeneziaDoorbells = 0x6000;
constexpr Addr kArmClock = 0x3000, kArmDivider = 0x3004, kVipReset = 0x1034, kVipClock = 0x3030, kLocks = 0x8000, kLocksEnd = 0x10000;
constexpr unsigned kVipLevels = 6;
constexpr Addr kVeneziaClock = 0x3020;
constexpr unsigned kVeneziaMhz[] = {0, 41, 55, 83, 111, 166, 222, 333};
// The GPU's clock: one half for its cores, one for what they share. In MHz; 0: not known.
constexpr Addr kGpuClock = 0x3010;
constexpr unsigned kGpuMhz[] = {41, 55, 83, 111, 0, 166, 0, 222};
// What the ARM's clock register selects, in MHz; 0: not known.
constexpr unsigned arm_mhz(std::uint32_t selector) {
    switch (selector) {
    case 1: return 41;
    case 3: return 83;
    case 4: return 111;
    case 5: return 166;
    case 6: return 222;
    case 7: case 10: return 333;
    case 8: case 14: return 444;
    case 9: case 15: return 500;
    case 12: return 125;
    case 13: return 250;  // on the way from 333 to 444
    default: return 0;
    }
}
// From its cores, taken, to its cores: a word each. The rest of the page is Venezia's.
bool is_vip_mail(Addr o) { return o >= 0x6050 && o < 0x6158 && ((o - 0x6050) & 0x7F) < 8; }
// Voltage calibration words (sl/pervasive_clk.c): read-only.
bool is_calibration(Addr o) {
    return !(o & 3) && ((o >= 0x4000 && o <= 0x4014) || (o >= 0x4040 && o <= 0x404C) || (o >= 0x4060 && o <= 0x406C) || (o >= 0x40A4 && o <= 0x40AC));
}
}  // namespace

// The registers the loaders are known to use (docs/hardware/pervasive.md). Each is
// plain storage that reads back what was written; nothing else exists.
bool Pervasive::is_storage(Addr o) {
    switch (o) {
    case 0x0020:  // misc: bit 31, by the kernel, before the cores stop for good
    case 0x0030: case 0x0044: case 0x0050: case 0x0124: case 0x0180: case 0x0194:  // misc
    case 0x1000: case 0x1004: case 0x10A0: case 0x1100: case 0x1104: case 0x1160: case 0x1184: case 0x1190:  // resets
    case 0x2000: case 0x2004: case 0x20A0: case 0x2100: case 0x2104: case 0x2160: case 0x2180:               // gates
    case 0x3000: case 0x3040: case 0x3050: case 0x3090:                            // clocks
    case 0x10C00:
    // The PSP's core.
    case kPspHold: case kPspReset: case kPspGate: case kPspClockOn:
    // SKBL, after 0x83:
    case 0x003C: case 0x0040: case 0x0048: case 0x00B0: case 0x00B4: case 0x02F8:  // misc
    case 0x3010: case 0x3094: case 0x30C0: case 0x30C4:                            // clocks
    case 0x10FC0:
    // NSKBL, for the SD controllers: a setting each for two of them, resets, clock gates.
    case 0x0110: case 0x0114:
    // The kernel: the camera's, by the wiki; the memory stick controller's clock.
    // 0x0188: the motion sensors' SPI, off or on.
    case 0x0144: case 0x0188: case 0x30B0:
    // The divider of the ARM cores' clock. A switch for each DSI head, set as it is started.
    case 0x3004: case 0x0140: case 0x0148:
    // What the GPU, Venezia and the USB ports are set up with; the audio's mode and clocks.
    // (0x0180: the access to the VIP's registers.)
    case 0x0034: case 0x0038: case 0x0084: case 0x0088: case 0x008C: case 0x017C: case 0x0190: case 0x10F58:
    case 0x3020: case 0x3030: case 0x3044: case 0x3060: case 0x3064: case 0x3068: case 0x3070: case 0x30A4:
    case 0x31D0: case 0x31E0: case 0x31F0: case 0x3210: case 0x3214:
        return true;
    default:
        break;
    }
    if (o & 3)
        return false;
    if ((o >= 0x10300 && o <= 0x10310) || o == 0x10380 || (o >= 0x10390 && o <= 0x103BC) || o == 0x10400 || o == 0x10E08 || o == 0x10E44)
        return true;  // Venezia's windows on the memory, its interrupts and its start
    // The VIP: its image and memory, a window and two ranges, what was refused (nothing is),
    // and where the IFTUs find its pictures.
    if (o == 0x10100 || (o >= 0x10110 && o <= 0x10120) || (o >= 0x10200 && o <= 0x10210) || (o >= 0x10248 && o <= 0x10268) || (o >= 0x10F60 && o <= 0x10F70))
        return true;
    if ((o >= 0x1000 && o < 0x3000) && (is_skbl_block(o & 0xFFF) || is_kernel_block(o & 0xFFF)))
        return true;
    return (o >= 0x1120 && o <= 0x113C)     // UART resets
           || (o >= 0x2120 && o <= 0x213C)  // UART gates
           || (o >= 0x3100 && o <= 0x31C8)  // the pixel clocks of the two displays
           || (o >= 0x5000 && o <= 0x501C); // UART clock generators
}

bool Pervasive::poke(Addr offset, std::uint32_t value) {
    if (!is_storage(offset))
        return false;
    regs_[offset] = value;
    return true;
}

std::uint32_t Pervasive::peek(Addr offset) const {
    const auto it = regs_.find(offset);
    return it == regs_.end() ? 0 : it->second;
}

std::uint32_t Pervasive::read(Addr offset, unsigned size) {
    if (vip && is_vip_mail(offset))
        return vip->read(offset - kVeneziaDoorbells, size);
    if (vip_locks && offset >= kLocks && offset < kLocksEnd)
        return vip_locks->read(offset - kLocks, size);
    if (venezia && offset - kVeneziaDoorbells < 0x1000)
        return venezia->read(offset - kVeneziaDoorbells, size);
    if (size != 4)
        throw UnmappedOffset(name(), offset);
    if (offset == kRevision)
        return revision_;
    if (offset == kCacheStatus)
        return cache_status_;  // read-only, like the revision
    if (offset == kBusStatus)
        return bus_status_;
    if (is_bus_operation(offset) || is_zero(offset) || is_quiet_state(offset))
        return 0;
    if (offset == kUsbReady) {  // a port is ready once its clock runs
        std::uint32_t ports = 0;
        for (unsigned n = 0; n < kUsbPorts; n++)
            ports |= (peek(kUsbGate + 4 * n) != 0) << n;
        return ports;
    }
    if (offset == kVbus)
        return vbus_;
    if (offset == kVbusEvents)
        return vbus_events_;
    if (offset == kCard)
        return card_;
    if (offset == kCardEvents)
        return card_events_;
    if (is_calibration(offset))
        return 0;  // not calibrated: the loader then leaves the rails alone (STANDINS)
    if (!is_storage(offset))
        throw UnmappedOffset(name(), offset);
    return peek(offset);
}

void Pervasive::write(Addr offset, unsigned size, std::uint32_t value) {
    if (vip && is_vip_mail(offset))
        return vip->write(offset - kVeneziaDoorbells, size, value);
    if (vip_locks && offset >= kLocks && offset < kLocksEnd)
        return vip_locks->write(offset - kLocks, size, value);
    if (venezia && offset - kVeneziaDoorbells < 0x1000)
        return venezia->write(offset - kVeneziaDoorbells, size, value);
    if (size == 4 && offset == kBusStatus) {
        bus_status_ &= ~value;
        return;
    }
    if (size == 4 && is_quiet_state(offset))
        return;
    if (size == 4 && offset == kVbusEvents) {
        vbus_events_ &= ~value;
        return tell_vbus();
    }
    if (size == 4 && offset == kCardEvents) {
        const bool was = card_events_ != 0;
        card_events_ &= ~value;
        if (was && !card_events_ && on_memory_card)
            on_memory_card(false);
        return;
    }
    if (size == 4 && is_bus_operation(offset)) {
        if (value != 1) {
            diag_.stop("unknown bus operation", hex32(static_cast<std::uint32_t>(offset)) + " of pervasive written with " + hex32(value) +
                                                    ": only 1 is modelled");
            return;
        }
        bus_status_ |= bus_status_bit(offset);  // done as it starts
        return;
    }
    if (size != 4 || !is_storage(offset))
        throw UnmappedOffset(name(), offset);
    if (offset == kCmepClock) {
        // The low nibble selects the clock the control-bus timer counts at.
        unsigned mhz = 0;
        switch (value & 0xF) {
        case 4: mhz = 56; break;
        case 6: mhz = 111; break;
        default:
            diag_.stop("unknown clock setting", "Cmep clock register written with " + hex32(value));
            return;
        }
        regs_[offset] = value;
        if (on_cmep_clock)
            on_cmep_clock(mhz);
        return;
    }
    if ((offset == kArmClock || offset == kArmDivider) && on_arm_clock) {
        const unsigned mhz = arm_mhz(offset == kArmClock ? value : regs_[kArmClock]);
        const std::uint32_t divider = offset == kArmDivider ? value : regs_[kArmDivider];
        if (!mhz || divider > 15)
            return diag_.stop("unknown clock setting", "the ARM's clock register " + hex32(offset) + " written with " + hex32(value));
        regs_[offset] = value;
        return on_arm_clock(mhz * (16 - divider) * 62'500);
    }
    if (offset == kVipClock && value > kVipLevels)
        return diag_.stop("unknown clock setting", "the VIP's clock register written with " + hex32(value));
    if (offset == kGpuClock && on_gpu_clock) {
        const std::uint32_t cores = value >> 16;
        if (cores != (value & 0xFFFF) || cores >= std::size(kGpuMhz) || !kGpuMhz[cores])
            return diag_.stop("unknown clock setting", "the GPU's clock register written with " + hex32(value));
        on_gpu_clock(kGpuMhz[cores]);
    }
    if (offset == kVeneziaClock && value >= std::size(kVeneziaMhz))
        return diag_.stop("unknown clock setting", "Venezia's clock register written with " + hex32(value));
    regs_[offset] = value;
    if (offset == kVbusMask)
        tell_vbus();
    for (unsigned n = 0; n < kUsbPorts; n++)
        if (offset == kUsbReset + 4 * n || offset == kUsbGate + 4 * n)
            tell_usb_device(n);
    if (offset == kVipReset && on_vip_reset)
        on_vip_reset(value & 1);
    if (offset == kVipClock && on_vip_clock)
        on_vip_clock(value);
    if (offset == kVeneziaClock && on_venezia_clock)
        on_venezia_clock(kVeneziaMhz[value]);
    if (offset == kMsifReset && on_msif_reset)
        on_msif_reset(value & 1);
    if (offset == kVeneziaReset && on_venezia_reset)
        on_venezia_reset(value & 1);
    if ((offset == kPspHold || offset == kPspReset || offset == kPspGate || offset == kPspClockOn ||
         offset == kPspBusClockOn || offset == kCompatClock || offset == kRegbusReset) && on_psp)
        on_psp();
    if (offset == kArmReset && events_)
        events_("arm reset", hex32(value));
}

void Pervasive::set_vbus(unsigned port, bool on) {
    if (port >= kUsbPorts)
        throw std::out_of_range("Pervasive::set_vbus");
    if ((vbus_ >> port & 1) == static_cast<std::uint32_t>(on))
        return;
    vbus_ ^= 1u << port;
    vbus_events_ |= 1u << (4 * port + !on);
    tell_vbus();
}

void Pervasive::set_memory_card(bool in) {
    if (std::exchange(card_, in) == static_cast<std::uint32_t>(in))
        return;
    card_events_ |= in ? 2 : 1;
    if (on_memory_card)
        on_memory_card(true);
}

void Pervasive::tell_vbus() {
    for (unsigned n = 0; n < kUsbPorts; n++) {
        const std::uint32_t line = (vbus_events_ & ~peek(kVbusMask)) >> 4 * n & 3 ? 1u << n : 0;
        if ((vbus_lines_ & 1u << n) == line)
            continue;
        vbus_lines_ ^= 1u << n;
        if (on_vbus_interrupt)
            on_vbus_interrupt(n, line != 0);
    }
}

void Pervasive::tell_usb_device(unsigned port) {  // bit 1; bits 0 and 3 are the host's and the analogue part's
    if (on_usb_device)
        on_usb_device(port, peek(kUsbReset + 4 * port) & 2, peek(kUsbGate + 4 * port) & 2);
    if (on_usb_host)
        on_usb_host(port, peek(kUsbReset + 4 * port) & 1);
}

}  // namespace vitaemu
