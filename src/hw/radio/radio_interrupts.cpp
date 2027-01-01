#include "hw/radio/radio_interrupts.h"

namespace vitaemu {

namespace {
enum Register : Addr {
    kPending = 0x00,
    kEnable = 0x08,
    kDisable = 0x0C,
    kAcknowledge = 0x10,  // for lines that remember, which none here does
    kLines = 0x100,
    kFast = 0x108,
};
}  // namespace

std::uint32_t RadioInterrupts::read(Addr offset, unsigned size) {
    if (size == 4) {
        switch (offset) {
        case kPending: return pending();
        case kEnable: return enabled_;
        case kLines: return lines_;
        case kFast: return fast_;
        default: break;
        }
    }
    throw UnmappedOffset(name(), offset);
}

void RadioInterrupts::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size != 4)
        throw UnmappedOffset(name(), offset);
    switch (offset) {
    case kEnable: enabled_ |= value; break;
    case kDisable: enabled_ &= ~value; break;
    case kAcknowledge: break;
    case kFast: fast_ = value; break;
    default: throw UnmappedOffset(name(), offset);
    }
    tell();
}

void RadioInterrupts::reset() {
    lines_ = enabled_ = fast_ = 0;
    tell();
}

void RadioInterrupts::set_line(unsigned line, bool level) {
    lines_ = (lines_ & ~(1u << line)) | (level ? 1u << line : 0);
    tell();
}

}  // namespace vitaemu
