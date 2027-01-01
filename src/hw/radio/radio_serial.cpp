#include "hw/radio/radio_serial.h"

namespace vitaemu {

namespace {
enum Register : Addr {
    kControl = 0x00,
    kConfiguration = 0x04,
    kTransfer = 0x08,
    kEnds = 0x10,
    kStatus = 0x1C,
    kData = 0x24,
    kAddress = 0x28,
    kMode = 0x30,
};

// In the configuration: whom it is for, and whether it is for the memory of a processor
constexpr std::uint16_t kWifi = 1u << 3, kAnalog = 1u << 11, kBluetooth = 1u << 12, kMemory = 1u << 14;

constexpr std::uint16_t kNobody = 1u << 3;  // in the status
constexpr std::uint8_t kFloating = 0xFF;    // what a wire reads as that nobody drives
}  // namespace

SerialUnit* RadioSerial::unit() const {
    const std::uint16_t configuration = registers_[kConfiguration / 4];
    if (configuration & kBluetooth)
        return &units_.bluetooth;
    if (configuration & kAnalog)
        return &units_.analog;
    return configuration & kWifi ? &units_.wifi : nullptr;
}

// A transfer is over at once: what it takes is not known.
std::uint32_t RadioSerial::read(Addr offset, unsigned /*size*/) {
    SerialUnit* const with = unit();
    switch (offset) {
    case kControl:
    case kConfiguration:
    case kTransfer:
    case kAddress:
    case kMode: return registers_[offset / 4];
    case kStatus: return with ? 0 : kNobody;
    case kData: return with ? with->read(registers_[kAddress / 4]) : kFloating;
    default: throw UnmappedOffset(name(), offset);
    }
}

void RadioSerial::write(Addr offset, unsigned /*size*/, std::uint32_t value) {
    SerialUnit* const with = unit();
    switch (offset) {
    case kControl:
    case kConfiguration:
    case kTransfer:
    case kEnds:
    case kAddress:
    case kMode: registers_[offset / 4] = static_cast<std::uint16_t>(value); return;
    case kData:
        if (!with)
            return;
        if (registers_[kConfiguration / 4] & kMemory) {
            with->load(registers_[kAddress / 4], static_cast<std::uint16_t>(value));
        } else {
            with->write(registers_[kAddress / 4], static_cast<std::uint8_t>(value));
        }
        return;
    default: throw UnmappedOffset(name(), offset);
    }
}

}  // namespace vitaemu
