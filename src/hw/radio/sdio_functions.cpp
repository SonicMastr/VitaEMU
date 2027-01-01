#include "hw/radio/sdio_functions.h"

#include <algorithm>
#include <string>
#include <utility>

#include "common/numbers.h"

namespace vitaemu {

namespace {
// Both sides see them all; who uses them stands behind
enum Register : Addr {
    kHostMask = 0x02,
    kHostAsks = 0x03,  // the kernel: why it was interrupted; gone once it is read
    kSendPorts = 0x04,
    kReceivePorts = 0x06,
    kSendLength = 0x08,  // two bytes for each port
    kCardStatus = 0x30,  // the chip sets bits here to have the kernel's attention
    kMask = 0x34,        // the chip: which of the next it wants to know
    kStatus = 0x38,
    kSendBuffer = 0x40,  // windows: what they show is the port of the two registers behind
    kReceiveBuffer = 0x44,
    kSendSlot = 0x48,
    kReceiveSlot = 0x49,
    kPortAddress = 0x78,  // where the packets go: 0x10000
};
// What is ready: in kCardStatus, and the other way round in kHostAsks
constexpr std::uint8_t kMayWrite = 0x01, kMayRead = 0x02, kIoReady = 0x08;
// What the kernel has done, in kStatus
constexpr std::uint8_t kWrote = 0x01, kRead = 0x02;

void or_bits(std::uint8_t& reg, unsigned bits) { reg = static_cast<std::uint8_t>(reg | bits); }
void clear_bits(std::uint8_t& reg, unsigned bits) { reg = static_cast<std::uint8_t>(reg & ~bits); }
}  // namespace

std::uint32_t& SdioFunctions::buffer(Function& function, Addr at) {
    return at < kReceiveBuffer ? function.send[function.regs[kSendSlot] % kPorts]
                               : function.receive[function.regs[kReceiveSlot] % kPorts];
}

std::uint8_t SdioFunctions::load(const Function& function, Addr at) {
    if (at >= kSendBuffer && at < kSendSlot) {
        const bool send = at < kReceiveBuffer;
        const auto& buffers = send ? function.send : function.receive;
        return static_cast<std::uint8_t>(buffers[function.regs[send ? kSendSlot : kReceiveSlot] % kPorts] >>
                                         8 * (at % 4));
    }
    return function.regs[at];
}

// Of the ports in both registers, more are offered; 0 takes them all back.
void SdioFunctions::offer(Function& function, Addr at, std::uint32_t ports) {
    for (unsigned n = 0; n < 2; n++)
        function.regs[at + n] = static_cast<std::uint8_t>(ports ? function.regs[at + n] | ports >> 8 * n : 0);
}

// Anything else that the chip's processor writes.
void SdioFunctions::store(Function& function, Addr at, std::uint8_t value) {
    std::uint8_t& reg = function.regs[at];
    switch (at) {
    case kCardStatus:
        or_bits(reg, value);
        or_bits(function.regs[kHostAsks], (value & kMayRead ? 1u : 0) | (value & kMayWrite ? 2u : 0));
        break;
    case kStatus: reg &= value; break;
    default:
        if (at >= kSendBuffer && at < kSendSlot) {
            std::uint32_t& address = buffer(function, at);
            address = (address & ~(0xFFu << 8 * (at % 4))) | std::uint32_t{value} << 8 * (at % 4);
        } else {
            reg = value;
        }
        break;
    }
}

std::uint32_t SdioFunctions::read(Addr offset, unsigned size) {
    if (offset / kEach >= kFunctions || offset % kEach + size > kRegisters)
        throw UnmappedOffset(name(), offset);
    std::uint32_t value = 0;
    for (unsigned n = 0; n < size; n++)
        value |= std::uint32_t{load(functions_[offset / kEach], offset % kEach + n)} << 8 * n;
    return value;
}

void SdioFunctions::write(Addr offset, unsigned size, std::uint32_t value) {
    const Addr at = offset % kEach;
    const bool ports = at >= kSendPorts && at < kSendLength;
    if (offset / kEach >= kFunctions || at + size > kRegisters || (ports && (size != 2 || at % 2)))
        throw UnmappedOffset(name(), offset);
    Function& function = functions_[offset / kEach];
    if (ports) {
        offer(function, at, value);
        return;
    }
    for (unsigned n = 0; n < size; n++)
        store(function, at + n, static_cast<std::uint8_t>(value >> 8 * n));
    line();
}

void SdioFunctions::reset() {
    functions_ = {};
    for (Function& function : functions_)
        function.regs[kPortAddress + 2] = 1;
    functions_[0].regs[kCardStatus] = kIoReady;
    line();
}

void SdioFunctions::line() const {
    wires_.irq(static_cast<unsigned>(RadioLine::Card), std::ranges::any_of(functions_, [](const Function& function) {
                   return (function.regs[kStatus] & function.regs[kMask]) != 0;
               }));
}

// ---------------------------------------------------------------- the kernel's side

std::uint8_t SdioFunctions::host_read(unsigned function, std::uint32_t at) {
    if (at >= kRegisters)
        return 0;
    Function& f = functions_[function];
    return at == kHostAsks ? std::exchange(f.regs[at], std::uint8_t{0}) : load(f, at);
}

void SdioFunctions::host_write(unsigned function, std::uint32_t at, std::uint8_t value) {
    if (at < kRegisters && (at < kSendPorts || at >= kSendSlot))
        functions_[function].regs[at] = value;
}

bool SdioFunctions::asks_host(unsigned function) const {
    return functions_[function].regs[kHostAsks] & functions_[function].regs[kHostMask];
}

void SdioFunctions::done(Function& function, unsigned port, Addr offered, std::uint8_t what) {
    clear_bits(function.regs[offered + port / 8], 1u << port % 8);
    clear_bits(function.regs[kCardStatus], what == kWrote ? kMayWrite : kMayRead);
    or_bits(function.regs[kStatus], what);
    line();
}

std::uint32_t SdioFunctions::offered(unsigned function, unsigned port) const {
    return rd16(functions_[function].regs, kSendLength + 2 * port);
}

Bytes SdioFunctions::host_takes(unsigned function, unsigned port, std::size_t size) {
    Function& f = functions_[function];
    Bytes out(size);
    if (!(f.regs[kSendPorts + port / 8] >> port % 8 & 1)) {
        wires_.diag.stop("radio chip", "the kernel reads port " + std::to_string(port) + " of function " +
                                           std::to_string(function + 1) + ", where nothing waits");
        return out;
    }
    if (!bus_.read_block(f.send[port], out))
        wires_.diag.stop("radio chip", "a packet for the kernel at " + hex_number(f.send[port]) + ", no memory");
    done(f, port, kSendPorts, kRead);
    return out;
}

void SdioFunctions::host_gives(unsigned function, unsigned port, ByteSpan data) {
    Function& f = functions_[function];
    if (!(f.regs[kReceivePorts + port / 8] >> port % 8 & 1)) {
        wires_.diag.stop("radio chip", "the kernel writes to port " + std::to_string(port) + " of function " +
                                           std::to_string(function + 1) + ", which is not free");
        return;
    }
    if (!bus_.write_block(f.receive[port], data))
        wires_.diag.stop("radio chip", "a packet of the kernel's to " + hex_number(f.receive[port]) + ", no memory");
    done(f, port, kReceivePorts, kWrote);
}

void SdioFunctions::ask_for_program(std::uint32_t size) {
    Function& wifi = functions_[0];
    wifi.send[0] = size;  // the kernel reads the number there
    or_bits(wifi.regs[kCardStatus], kMayWrite | kIoReady);
}

void SdioFunctions::end_of_program() {
    functions_[0].send[0] = 0;
    clear_bits(functions_[0].regs[kCardStatus], kMayWrite);
}

}  // namespace vitaemu
