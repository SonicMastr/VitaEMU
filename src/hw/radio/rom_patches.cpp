#include "hw/radio/rom_patches.h"

#include <algorithm>

namespace vitaemu {

namespace {
enum Register : Addr {
    kAddress = 0x00,  // one for each patch
    kWord = 0x80,     // likewise
    kHit = 0xB0,
    kEnable = 0xB8,
    kArmTrap = 0xBC,
    kThumbTrap = 0xC0,
};
constexpr std::uint32_t kInUse = 0xC000'0000, kWithin = 0x000F'FFFC;  // of an address
}  // namespace

// The patch that the last SWI came from.
std::uint32_t RomPatches::hit() const {
    const auto found = std::ranges::find_if(patches_, [at = last_trap_()](const Patch& patch) {
        return (patch.address & kInUse) == kInUse && (patch.address & kWithin) == (at & kWithin);
    });
    return found == patches_.end() ? 0 : static_cast<std::uint32_t>(found - patches_.begin());
}

void RomPatches::apply() {
    std::ranges::copy(rom_, code_.begin());
    if (!(enabled_ & 1))
        return;
    for (const Patch& patch : patches_) {
        const std::uint32_t at = patch.address & kWithin;
        if ((patch.address & kInUse) != kInUse || at + 4 > code_.size())
            continue;
        for (unsigned n = 0; n < 4; n++)
            code_[at + n] = static_cast<std::uint8_t>(patch.word >> 8 * n);
    }
}

std::uint32_t RomPatches::read(Addr offset, unsigned size) {
    if (size == 4 && offset % 4 == 0) {
        if (offset < kAddress + 4 * kPatches)
            return patches_[offset / 4].address;
        if (offset >= kWord && offset < kWord + 4 * kPatches)
            return patches_[(offset - kWord) / 4].word;
        switch (offset) {
        case kHit: return hit();
        case kEnable: return enabled_;
        case kArmTrap: return arm_trap_;
        case kThumbTrap: return thumb_trap_;
        default: break;
        }
    }
    throw UnmappedOffset(name(), offset);
}

void RomPatches::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size != 4 || offset % 4)
        throw UnmappedOffset(name(), offset);
    if (offset < kAddress + 4 * kPatches) {
        patches_[offset / 4].address = value;
    } else if (offset >= kWord && offset < kWord + 4 * kPatches) {
        patches_[(offset - kWord) / 4].word = value;
    } else {
        switch (offset) {
        case kEnable: enabled_ = value; break;
        case kArmTrap: arm_trap_ = value; break;
        case kThumbTrap: thumb_trap_ = value; break;
        default: throw UnmappedOffset(name(), offset);
        }
    }
    apply();
}

void RomPatches::reset() {
    patches_ = {};
    enabled_ = arm_trap_ = thumb_trap_ = 0;
    apply();
}

}  // namespace vitaemu
