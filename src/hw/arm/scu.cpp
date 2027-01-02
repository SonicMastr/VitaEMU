#include "hw/arm/scu.h"

#include <optional>

namespace vitaemu {

namespace {
// By the A9 MPCore's manual (docs/hardware/arm-mpcore.md). The filtering registers are not there: what they
// read depends on how the console's was built.
constexpr Addr kControl = 0x00, kConfiguration = 0x04, kPower = 0x08, kInvalidate = 0x0C, kDiagnostic = 0x30,
               kAccess = 0x50, kNonsecureAccess = 0x54;

// The configuration: four cores, and the tags of four first caches of 32 KB.
constexpr std::uint32_t kFourCores = 3, kTags = 0x5500;
constexpr unsigned kCoherent = 4;  // from this bit on, one for each core

// The bits of a register that stay as they are written, or nothing if it does not keep any.
std::optional<std::uint32_t> kept(Addr word) {
    switch (word) {
    case kControl:
    case kDiagnostic:
    case kAccess:
    case kNonsecureAccess: return ~0u;
    case kPower: return 0x0303'0303;  // two for each core
    default: return std::nullopt;
    }
}

// Words and bytes.
void check(const Device& scu, Addr offset, unsigned size) {
    if ((size != 4 && size != 1) || offset % size != 0)
        throw UnmappedOffset(scu.name(), offset);
}
}  // namespace

// As the manual has it: every core may use the unit, all else is 0.
void Scu::reset() { regs_ = {{kAccess, 0xF}}; }

std::uint32_t Scu::word(Addr offset) const {
    if (offset == kConfiguration)
        return kTags | (coherent_cores ? coherent_cores() & 0xF : 0) << kCoherent | kFourCores;
    if (offset == kInvalidate)  // write only
        return 0;
    if (!kept(offset))
        throw UnmappedOffset(name(), offset);
    const auto it = regs_.find(offset);
    return it == regs_.end() ? 0 : it->second;
}

std::uint32_t Scu::read(Addr offset, unsigned size) {
    check(*this, offset, size);
    const std::uint32_t value = word(offset & ~3u) >> offset % 4 * 8;
    return size == 4 ? value : value & 0xFF;
}

void Scu::write(Addr offset, unsigned size, std::uint32_t value) {
    check(*this, offset, size);
    const Addr at = offset & ~3u;
    if (at == kInvalidate)
        return;
    const std::optional<std::uint32_t> bits = kept(at);
    if (!bits)
        throw UnmappedOffset(name(), offset);
    const unsigned shift = offset % 4 * 8;
    const std::uint32_t written = size == 4 ? ~0u : 0xFFu << shift;
    regs_[at] = (word(at) & ~written) | (value << shift & written & *bits);
}

}  // namespace vitaemu
