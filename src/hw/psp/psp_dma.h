// The PSP's DMA: DMACplus, whose channel 0 feeds the display and channel 4 copies memory
// (channels 1 to 3 are calls to the ARM, not hardware), and two general controllers of
// eight channels, of which only memory to memory is here. A transfer is over at once, unless take_time.
#pragma once

#include <array>
#include <cstdint>
#include <functional>

#include "core/device.h"
#include "core/diagnostics.h"
#include "hw/psp/psp_bus.h"
#include "hw/psp/psp_system.h"

namespace vitaemu {

// A block and where the next is described: the channel registers, and the list in memory.
// The attribute word is a PL080's: count in units of the source, widths, increments, and
// bit 31 to tell of its end.
struct PspDmaBlock {
    std::uint32_t src = 0, dst = 0, next = 0, attr = 0;
};

class PspDmaEngine {
public:
    PspDmaEngine(PspBus& bus, Diagnostics& diag) : bus_(bus), diag_(diag) {}

    std::function<void(Addr, std::uint64_t)> on_written;  // memory changed behind the core

    // Runs the block and its list and leaves in `block` what the channel's registers show
    // afterwards. True if one of the blocks asked to be told of. `widest` is the largest
    // width code the controller has.
    bool run(PspDmaBlock& block, unsigned widest, const char* device, Addr offset);

    // From now on what `run` has copied is over only when the bus, at this clock, can have done it.
    void take_time(PspClock& clock, std::function<std::uint64_t()> bus_hz);
    // Calls `over` when what has just been run is: at once and 0, or later, with an id for `cancel`.
    std::uint64_t when_over(std::function<void()> over);
    void cancel(std::uint64_t id) { clock_->cancel(id); }

private:
    void copy(const PspDmaBlock& block, unsigned widest, const char* device, Addr offset);

    PspBus& bus_;
    Diagnostics& diag_;
    PspClock* clock_ = nullptr;
    std::function<std::uint64_t()> bus_hz_;
    std::uint64_t spent_ = 0;  // by the last `run`, in 160ths of a clock of the bus
};

// What the LCD controller is fed with.
struct PspFrame {
    bool enabled = false;
    // `format` as the graphics engine counts: 5-6-5, 5-5-5-1, 4-4-4-4, 8-8-8-8.
    std::uint32_t address = 0, format = 0, width = 0, stride = 0;
};

// 0xBC800000.
class PspDmacPlus : public Device {
public:
    PspDmacPlus(PspDmaEngine& engine, PspInterrupts& irq, Diagnostics& diag)
        : engine_(engine), irq_(irq), diag_(diag) {}

    PspFrame frame() const;

    const char* name() const override { return "PSP DMACplus"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    void update();
    void over(bool tell);

    PspDmaEngine& engine_;
    PspInterrupts& irq_;
    Diagnostics& diag_;
    std::uint64_t busy_ = 0;     // the event that ends channel 4's transfer; 0: none
    std::uint32_t lcd_[5] = {};  // address, format, width, stride, control
    PspDmaBlock copy_;
    std::uint32_t config_ = 0;
    std::uint32_t done_ = 0, telling_ = 0;  // by channel: finished; and allowed to interrupt
};

// 0xBC900000 and 0xBCA00000.
class PspDmac : public Device {
public:
    static constexpr unsigned kChannels = 8;

    PspDmac(PspDmaEngine& engine, PspInterrupts& irq, unsigned source, const char* name, Diagnostics& diag)
        : engine_(engine), irq_(irq), source_(source), name_(name), diag_(diag) {}

    const char* name() const override { return name_; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    struct Channel {
        PspDmaBlock block;
        std::uint32_t config = 0;
        std::uint64_t busy = 0;  // the event that ends its transfer; 0: none
    };
    void start(unsigned n);
    void over(unsigned n, bool tell);
    void update();

    PspDmaEngine& engine_;
    PspInterrupts& irq_;
    unsigned source_;
    const char* name_;
    Diagnostics& diag_;
    std::array<Channel, kChannels> channels_;
    std::uint32_t config_ = 0, sync_ = 0, done_ = 0, telling_ = 0;
};

}  // namespace vitaemu
