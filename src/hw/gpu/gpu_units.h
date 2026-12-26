// The GPU as its microkernel sees it, which runs here: the registers, the events that start its tasks
// and the units that it sets to work. docs/hardware/gpu.md (The microkernel).
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "core/bus.h"
#include "core/scheduler.h"
#include "hw/gpu/event_core.h"
#include "hw/gpu/gpu_memory.h"
#include "hw/gpu/gpu_parts.h"
#include "hw/gpu/renderer.h"

namespace vitaemu {

class GpuUnits final : private EventCore::World {
public:
    GpuUnits(Bus& bus, Scheduler& scheduler, GpuParts& parts, Renderer& renderer, std::function<Picoseconds()> now);
    ~GpuUnits() { reset(); }

    void reset();
    void set_clock(std::uint64_t hz);

    // The driver's side. Writing may run the microkernel: throws GpuUnknown and GpuFault then.
    std::uint32_t read(Addr offset) const;
    void write(Addr offset, std::uint32_t value);
    bool interrupt() const;

    // Something that ends later went wrong, or something has changed: whoever holds this is to look
    std::function<void(std::function<void()> work)> on_later = [](std::function<void()> work) { work(); };

    std::uint64_t instructions() const { return instructions_; }

private:
    std::uint32_t read_register(std::uint32_t offset) override;
    void write_register(std::uint32_t offset, std::uint32_t value) override;
    std::uint32_t word(std::uint32_t at) override;
    void set_word(std::uint32_t at, std::uint32_t value) override;
    std::uint64_t instruction(std::uint32_t at) override;

    void raise(std::uint32_t first, std::uint32_t second);  // events, by their bits in the two words of the PDS
    void deliver();
    void set_timer(std::uint32_t value);
    void timer();
    bool work(std::uint32_t offset, std::uint32_t value);  // what a write of the microkernel's sets off; false: nothing
    void draw_geometry();
    void draw_picture();
    void copy();
    CodeBases code_bases() const;
    // The end of what a part did: bits of a status, and an event
    void begin(GpuPart part, std::uint64_t clocks, Addr status, std::uint32_t bits, std::uint32_t event);
    std::uint32_t& reg(Addr offset) { return regs_[offset / 4]; }
    std::uint32_t reg(Addr offset) const { return regs_[offset / 4]; }
    Addr directory(unsigned which) const;  // of its number in the registers of the memory unit
    GpuView& view();
    void forget_pages();

    Bus& bus_;
    Scheduler& scheduler_;
    GpuParts& parts_;
    Renderer& renderer_;
    std::function<Picoseconds()> now_;
    EventCore core_{*this};
    std::vector<std::uint32_t> regs_;
    std::vector<bool> known_;  // the registers that something is known of
    // As the microkernel sees the memory. Like the chip it goes by the pages that it has found until it
    // is told that the tables have changed.
    std::vector<std::unique_ptr<GpuView>> views_;  // one for each directory
    GpuView* view_ = nullptr;                      // the one that it uses now
    const std::uint8_t* code_ = nullptr;  // the page with the last instruction, and its number
    std::uint32_t code_page_ = 0;
    std::array<std::uint32_t, 2> pending_{};
    std::vector<std::uint32_t> copy_;  // what the unit that copies was told so far
    bool fresh_ = false;               // the next geometry is the first of its scene
    bool running_ = false, inside_ = false;
    std::uint64_t hz_ = 111'000'000, timer_ = 0, events_ = 0, instructions_ = 0;
};

}  // namespace vitaemu
