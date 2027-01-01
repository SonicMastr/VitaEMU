#include "hw/radio/radio_mac.h"

#include <map>

namespace vitaemu {

namespace {
enum Register : Addr {
    kHold = 0x254,  // a bit for each queue
    kHeld = 0x258,
    kTableCommand = 0x310,  // bits 0 to 7 which entry
    kTableLow = 0x314,
    kTableHigh = 0x318,
    kClockLow = 0x600,
    kClockHigh = 0x604,
    kStop = 0x650,
    kStopped = 0x658,
};

constexpr std::uint32_t kReadEntry = 1u << 9, kWriteEntry = 1u << 10;
constexpr std::uint32_t kStopBoth = 3;      // of kStop: it shall neither send nor receive
constexpr std::uint32_t kStands = 3u << 4;  // of kStopped
constexpr std::uint64_t kPicosecondsPerMicrosecond = 1'000'000, kLowWord = 0xFFFF'FFFF;

// Those that the program uses
constexpr std::array<Addr, 147> kSettings = {
    0x000, 0x004, 0x008, 0x010, 0x014, 0x028, 0x02C, 0x040, 0x044, 0x048, 0x04C, 0x050, 0x054, 0x058, 0x05C,
    0x060, 0x064, 0x068, 0x06C, 0x070, 0x074, 0x078, 0x07C, 0x088, 0x090, 0x0E0, 0x138, 0x13C, 0x194, 0x1A0,
    0x1A8, 0x1AC, 0x1C8, 0x1CC, 0x1D0, 0x254, 0x2A0, 0x2A4, 0x2C0, 0x2D0, 0x2D4, 0x2E0, 0x2E4, 0x2E8, 0x2F4,
    0x2FC, 0x300, 0x314, 0x318, 0x35C, 0x360, 0x364, 0x368, 0x36C, 0x370, 0x380, 0x390, 0x3A0, 0x3A4, 0x3A8,
    0x3C0, 0x3E0, 0x3F0, 0x3F4, 0x410, 0x414, 0x418, 0x41C, 0x420, 0x424, 0x468, 0x46C, 0x470, 0x474, 0x47C,
    0x4C8, 0x4D4, 0x500, 0x510, 0x514, 0x528, 0x52C, 0x530, 0x534, 0x540, 0x544, 0x548, 0x5F8, 0x608, 0x60C,
    0x610, 0x618, 0x61C, 0x620, 0x628, 0x62C, 0x634, 0x640, 0x644, 0x648, 0x650, 0x654, 0x700, 0x708, 0x70C,
    0x710, 0x730, 0x78C, 0x790, 0x79C, 0x7A0, 0x7AC, 0x7E0, 0x7E4, 0x7E8, 0x7EC, 0x7F4, 0x800, 0x814, 0x824,
    0x828, 0x830, 0x834, 0x838, 0x840, 0x844, 0x848, 0x84C, 0x868, 0x874, 0x890, 0x8C0, 0x8D8, 0x8E4, 0x8FC,
    0x928, 0xAC0, 0xAC8, 0xACC, 0xAD0, 0xBC4, 0xDD0, 0xDD4, 0xE00, 0xE08, 0xE58, 0xE80};

std::map<Addr, RegisterList::Kind> registers() {
    std::map<Addr, RegisterList::Kind> out;
    for (const Addr at : kSettings)
        out[at] = RegisterList::Kind::ReadWrite;
    return out;
}
}  // namespace

RadioMac::RadioMac(RadioWires& wires) : RegisterList("radio chip MAC", registers()), wires_(wires) {}

std::uint64_t RadioMac::clock() const { return wires_.now() / kPicosecondsPerMicrosecond + ahead_; }

std::uint32_t RadioMac::read(Addr offset, unsigned size) {
    if (size != 4)
        return RegisterList::read(offset, size);
    switch (offset) {
    case kHeld: return peek(kHold);
    case kTableCommand: return 0;  // it is never busy
    case kClockLow: return static_cast<std::uint32_t>(clock());
    case kClockHigh: return static_cast<std::uint32_t>(clock() >> 32);
    case kStopped: return (peek(kStop) & kStopBoth) == kStopBoth ? kStands : 0;
    default: return RegisterList::read(offset, size);
    }
}

void RadioMac::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size != 4) {
        RegisterList::write(offset, size, value);
        return;
    }
    switch (offset) {
    case kTableCommand: {
        Entry& entry = table_[value % kEntries];
        if (value & kWriteEntry)
            entry = {peek(kTableLow), peek(kTableHigh)};
        if (value & kReadEntry) {
            RegisterList::write(kTableLow, 4, entry.low);
            RegisterList::write(kTableHigh, 4, entry.high);
        }
        return;
    }
    case kClockLow: set_clock((clock() & ~kLowWord) | value); return;
    case kClockHigh: set_clock((clock() & kLowWord) | std::uint64_t{value} << 32); return;
    case kStopped: return;  // the program clears it, and it says again how it is
    default: RegisterList::write(offset, size, value); return;
    }
}

void RadioMac::reset() {
    RegisterList::reset();
    table_ = {};
    ahead_ = 0;
}

}  // namespace vitaemu
