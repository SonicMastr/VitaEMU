// What is between the radio chip's processor and the SD controller (0x80000100, 0x200 and 0x300): for each of the
// card's three functions a set of registers that both sides see, and the way of the packets. The processor says where
// in its memories each port's next packet is, or shall go, and offers the port; the kernel reads or writes it.
// The names of what the kernel looks at are those of Linux's driver for the family (mwifiex, SD8787).
#pragma once

#include <array>
#include <cstdint>

#include "common/bytes.h"
#include "core/bus.h"
#include "core/device.h"
#include "hw/radio/radio_wires.h"

namespace vitaemu {

class SdioFunctions final : public Device {
public:
    static constexpr unsigned kFunctions = 3;
    static constexpr Addr kEach = 0x100;  // bytes of registers of one

    SdioFunctions(RadioWires& wires, Bus& memories) : wires_(wires), bus_(memories) {}
    const char* name() const override { return "radio chip SDIO"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

    // The kernel's side; `function` from 0
    std::uint8_t host_read(unsigned function, std::uint32_t at);
    void host_write(unsigned function, std::uint32_t at, std::uint8_t value);
    Bytes host_takes(unsigned function, unsigned port, std::size_t size);
    void host_gives(unsigned function, unsigned port, ByteSpan data);
    std::uint32_t offered(unsigned function, unsigned port) const;  // how long the packet is that waits there
    bool asks_host(unsigned function) const;

    // The ROM's, as long as it asks for the program: so many bytes next
    void ask_for_program(std::uint32_t size);
    void end_of_program();

private:
    static constexpr unsigned kPorts = 16, kRegisters = 0x80;
    struct Function {
        std::array<std::uint8_t, kRegisters> regs{};
        std::array<std::uint32_t, kPorts> send{}, receive{};  // where in the chip's memories
    };

    static std::uint8_t load(const Function& function, Addr at);
    static void offer(Function& function, Addr at, std::uint32_t ports);
    static void store(Function& function, Addr at, std::uint8_t value);
    static std::uint32_t& buffer(Function& function, Addr at);
    void done(Function& function, unsigned port, Addr offered, std::uint8_t what);
    void line() const;

    RadioWires& wires_;
    Bus& bus_;
    std::array<Function, kFunctions> functions_{};
};

}  // namespace vitaemu
