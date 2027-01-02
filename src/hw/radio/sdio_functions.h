// What is between the radio chip's processor and the SD controller (0x80000000): for each of the card's three functions
// a set of registers that both sides see (0x100, 0x200, 0x300), and the way of the packets. The processor says where in
// its memories each port's next packet is, or shall go, and offers the port; the kernel reads or writes it.
// At 0x800 is what the card says of itself, which the ROM writes there.
// The names of what the kernel looks at are those of Linux's driver for the family (mwifiex, SD8787).
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <utility>

#include "common/bytes.h"
#include "core/bus.h"
#include "core/device.h"
#include "hw/radio/radio_wires.h"

namespace vitaemu {

class SdioFunctions final : public Device {
public:
    static constexpr Addr kSize = 0xA00;
    static constexpr unsigned kFunctions = 3;

    // `wake`: the kernel wants a function to be awake, as the chip sleeps whenever it can
    SdioFunctions(RadioWires& wires, Bus& memories, std::function<void(unsigned function)> wake)
        : wires_(wires), bus_(memories), wake_(std::move(wake)) {}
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
    std::uint8_t describes(unsigned function, std::uint32_t at) const;  // here 0 is the card itself

private:
    static constexpr unsigned kPorts = 16, kRegisters = 0x80, kDescription = 0x80;
    struct Function {
        std::array<std::uint8_t, kRegisters> regs{};
        std::array<std::uint32_t, kPorts> send{}, receive{};  // where in the chip's memories
    };

    static std::uint8_t load(const Function& function, Addr at);
    static void store(Function& function, Addr at, std::uint8_t value);
    static std::uint32_t& buffer(Function& function, Addr at);
    static bool offers(const Function& function, unsigned port, Addr offered, std::uint8_t ready);
    void done(Function& function, unsigned port, Addr offered, std::uint8_t what);
    void line() const;
    Function& function_at(Addr offset, unsigned size);  // or it is UnmappedOffset
    std::uint8_t* plain(Addr offset, unsigned size);    // a byte that only keeps what it gets

    RadioWires& wires_;
    Bus& bus_;
    const std::function<void(unsigned function)> wake_;
    std::array<std::uint8_t, kRegisters> card_{};
    std::array<std::uint8_t, std::size_t{kDescription} * (kFunctions + 1)> descriptions_{};
    std::array<Function, kFunctions> functions_{};
};

}  // namespace vitaemu
