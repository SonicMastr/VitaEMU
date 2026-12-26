// Pervasive: the SoC's clock, reset and gate registers. docs/hardware/pervasive.md.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>

#include "core/device.h"
#include "core/diagnostics.h"
#include "hw/event_sink.h"

namespace vitaemu {

class Pervasive : public Device {  // 0xE3100000, size 0x11000
public:
    static constexpr Addr kRevision = 0x0000, kCacheStatus = 0x0004, kArmReset = 0x1000, kCmepClock = 0x3040;
    // The PSP side's core: the flag beside its reset, its reset, its clock gate, its two
    // clocks on, and the clock it shares with the GPU's crossbar (0: 333 MHz, 2: 222).
    static constexpr Addr kPspHold = 0x02FC, kPspReset = 0x1020, kPspGate = 0x2020, kPspClockOn = 0x30A0,
                          kPspBusClockOn = 0x30C0, kCompatClock = 0x30C4;
    static constexpr Addr kRegbusReset = 0x1024;  // of the SonyRegbus, which holds who may reach the PSP's SRAM

    // cache_status is what +0x0004 reads: bit 1 says the level 2 cache is defective.
    Pervasive(Diagnostics& diag, EventSink events, std::uint32_t revision, std::uint32_t cache_status = 0);

    const char* name() const override { return "pervasive"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

    // Called with the Cmep's clock in MHz when the guest changes it.
    std::function<void(unsigned mhz)> on_cmep_clock;

    // Venezia: who is behind its doorbells (0x6000-0x6FFF), and its reset line.
    std::shared_ptr<Device> venezia;
    std::function<void(bool held)> on_venezia_reset;
    // The VIP: its six words among the doorbells, the locks (0x8000-0xFFFF), its reset line,
    // and its clock's level (0: none).
    std::shared_ptr<Device> vip, vip_locks;
    std::function<void(bool held)> on_vip_reset;
    std::function<void(unsigned level)> on_vip_clock;
    std::function<void(unsigned mhz)> on_gpu_clock, on_venezia_clock;  // 0: it has none
    std::function<void(unsigned hz)> on_arm_clock;

    // The USB ports, 0 to 2: a host's 5 V come or go; what the CPU is told of it (a level);
    // and the reset line and the clock of a port's device controller.
    void set_vbus(unsigned port, bool on);
    std::function<void(unsigned port, bool level)> on_vbus_interrupt;
    std::function<void(unsigned port, bool held, bool clocked)> on_usb_device;
    std::function<void(unsigned port, bool held)> on_usb_host;  // and of its host controller
    // The memory card slot: a card goes in or comes out, and what the CPU is told of it (a level).
    void set_memory_card(bool in);
    std::function<void(bool level)> on_memory_card;
    std::function<void(bool held)> on_msif_reset;  // of its controller
    // One of the PSP's words was written, or this device was reset.
    std::function<void()> on_psp;

    // Host access (stage 0, tests): no events, no callbacks. False for an unlisted offset.
    bool poke(Addr offset, std::uint32_t value);
    std::uint32_t peek(Addr offset) const;

private:
    static bool is_storage(Addr offset);
    void tell_vbus();
    void tell_usb_device(unsigned port);
    Diagnostics& diag_;
    EventSink events_;
    std::uint32_t bus_status_;  // set by the constructor and reset
    std::uint32_t revision_, cache_status_;
    std::map<Addr, std::uint32_t> regs_;
    std::uint32_t vbus_ = 0, vbus_events_ = 0;  // a bit a port; bits 4n (it came) and 4n + 1 (it went)
    std::uint32_t vbus_lines_ = 0;
    std::uint32_t card_ = 0, card_events_ = 0;  // bit 0: one is in; bit 0: it went, bit 1: it came
};

}  // namespace vitaemu
