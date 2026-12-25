// What both cores of the VIP have on their control bus: interrupts that are kept until they
// are acknowledged, the DMA engine, and a timer (docs/hardware/vip.md).
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>

#include "core/bus.h"
#include "cpu/mep/mep.h"

namespace vitaemu {

class VipControl : public MepCpu::ControlRegisters {
public:
    // What each core has of its own beside this.
    struct Units : MepCpu::ControlRegisters {
        // The DMA is about to take what is at `local` of bank 1 to `external`.
        virtual void before_sending(std::uint32_t external, std::uint32_t local) = 0;
    };

    // Local RAM as the cores have it on their bus. Part of the first core's bank 1 is there a
    // second time, 400 higher, with each 8 bytes turned round.
    static constexpr Addr kBank0 = 0x0020'0000, kBank1 = 0x0060'0000;
    static constexpr Addr kTurned = 0x1600, kTurnedSize = 0x400, kTurnedView = kTurned + 0x400;

    // `work`: where the two spaces of the work memory begin, which its users address by
    // columns of 8 bytes and rows of 8 KB.
    VipControl(unsigned core, Bus& bus, Ram& bank0, Ram& bank1, std::array<Addr, 2> work);

    std::function<void(unsigned interrupt, bool level)> on_interrupt;
    std::function<std::uint64_t()> clock;
    std::function<void()> on_due;  // due() is another now
    Units* units = nullptr;  // asked for what is not here

    void raise(unsigned interrupt);
    // A source that stays for as long as it asks. Its interrupt follows it where register 3 has a
    // 0; with a 1 there each rise counts as a raise().
    void set_line(unsigned interrupt, bool level);
    // When the timer's interrupt is due, on `clock`; tick() raises it once that is reached.
    std::optional<std::uint64_t> due() const { return due_; }
    void tick(std::uint64_t now);
    bool read(std::uint32_t reg, std::uint32_t& value) override;
    bool write(std::uint32_t reg, std::uint32_t value) override;

    static constexpr Addr linear(Addr at) { return (at >> 16 & 0x1FF8) | (at << 10 & 0x1FFF'E000) | (at & 7); }

private:
    enum { kFlags, kExternal, kLocal, kPiece, kStep, kDmaRegisters };

    bool transfer();
    bool move(std::uint32_t external, std::uint32_t local, std::uint32_t length);
    // 8 bytes, or nullptr. `turned`: they are to be read from the last to the first.
    std::uint8_t* external_at(std::uint32_t at, bool& turned);
    std::uint8_t* local_at(std::uint32_t at, bool bank1, bool& turned);
    // In the first core's bank 1 a place in the view, which is changed to what it shows.
    bool in_view(std::uint32_t& at) const;
    bool timer_runs() const;
    std::uint32_t timer() const;

    unsigned core_;
    Bus& bus_;
    std::span<std::uint8_t> bank_[2];
    std::array<Addr, 2> work_;
    void update();  // on_interrupt for what has changed
    std::uint32_t asking() const { return pending_ | (held_ & ~kept_.at(kEdges)); }

    static constexpr std::uint32_t kEdges = 3;
    std::uint32_t pending_ = 0;  // raised, and kept
    std::uint32_t held_ = 0, sources_ = 0;  // lines that are high, and all that ever were set
    std::uint32_t told_ = 0;
    std::array<std::uint32_t, kDmaRegisters> dma_ = {};
    bool dma_tells_ = false;
    std::map<std::uint32_t, std::uint32_t> kept_;
    std::uint32_t count_ = 0;        // the timer, when it last began or was written
    std::uint64_t counts_from_ = 0;
    std::optional<std::uint64_t> due_;
};

}  // namespace vitaemu
