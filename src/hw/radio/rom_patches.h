// The radio chip's patch unit (0x80003800): four words of the ROM that the processor fetches as something else. The
// program puts a jump or a SWI there; for a SWI the unit says which of the four it was.
#pragma once

#include <array>
#include <cstdint>
#include <functional>

#include "common/bytes.h"
#include "core/device.h"

namespace vitaemu {

class RomPatches final : public Device {
public:
    // `code` is what the processor fetches, `rom` what is in the ROM; both must outlive it.
    RomPatches(ByteSpan rom, std::span<std::uint8_t> code, std::function<std::uint32_t()> last_trap)
        : rom_(rom), code_(code), last_trap_(std::move(last_trap)) {}
    const char* name() const override { return "radio chip ROM patches"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    static constexpr unsigned kPatches = 4;
    struct Patch {
        std::uint32_t address = 0, word = 0;
    };

    std::uint32_t hit() const;
    void apply();

    ByteSpan rom_;
    std::span<std::uint8_t> code_;
    std::function<std::uint32_t()> last_trap_;
    std::array<Patch, kPatches> patches_{};
    std::uint32_t enabled_ = 0, arm_trap_ = 0, thumb_trap_ = 0;
};

}  // namespace vitaemu
