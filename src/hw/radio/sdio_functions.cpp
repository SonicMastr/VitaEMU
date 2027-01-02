#include "hw/radio/sdio_functions.h"

#include <algorithm>
#include <string>
#include <utility>

#include "common/numbers.h"

namespace vitaemu {

namespace {
constexpr Addr kEach = 0x100;  // bytes of registers of one function, after those of the card
constexpr Addr kDescriptions = 0x800;
static_assert(SdioFunctions::kSize == kDescriptions + 0x200);

// Both sides see them all; who uses them stands behind
enum Register : Addr {
    kHostSays = 0x00,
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
    kRevision = 0x5C,
    kPortAddress = 0x78,  // where the packets go: 0x10000
};
// What is ready: in kCardStatus, and the other way round in kHostAsks
constexpr std::uint8_t kMayWrite = 0x01, kMayRead = 0x02;
constexpr std::uint8_t kWakeUp = 0x02;  // in kHostSays
constexpr std::uint8_t kStepB2 = 0x40;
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

// What the chip's processor writes. Of the ports in both registers it only offers more.
void SdioFunctions::store(Function& function, Addr at, std::uint8_t value) {
    std::uint8_t& reg = function.regs[at];
    switch (at) {
    case kCardStatus:
        or_bits(reg, value);
        or_bits(function.regs[kHostAsks], (value & kMayRead ? 1u : 0) | (value & kMayWrite ? 2u : 0));
        break;
    case kStatus: reg &= value; break;
    case kSendPorts:
    case kSendPorts + 1:
    case kReceivePorts:
    case kReceivePorts + 1: or_bits(reg, value); break;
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

SdioFunctions::Function& SdioFunctions::function_at(Addr offset, unsigned size) {
    if (offset < kEach || offset >= kEach * (kFunctions + 1) || offset % kEach + size > kRegisters)
        throw UnmappedOffset(name(), offset);
    return functions_[offset / kEach - 1];
}

std::uint8_t* SdioFunctions::plain(Addr offset, unsigned size) {
    if (offset + size <= card_.size())
        return &card_[offset];
    return offset >= kDescriptions && offset + size <= kSize ? &descriptions_[offset - kDescriptions] : nullptr;
}

std::uint32_t SdioFunctions::read(Addr offset, unsigned size) {
    const std::uint8_t* const bytes = plain(offset, size);
    const Function* const function = bytes ? nullptr : &function_at(offset, size);
    std::uint32_t value = 0;
    for (unsigned n = 0; n < size; n++)
        value |= std::uint32_t{bytes ? bytes[n] : load(*function, offset % kEach + n)} << 8 * n;
    return value;
}

void SdioFunctions::write(Addr offset, unsigned size, std::uint32_t value) {
    if (std::uint8_t* const bytes = plain(offset, size)) {
        for (unsigned n = 0; n < size; n++)
            bytes[n] = static_cast<std::uint8_t>(value >> 8 * n);
        return;
    }
    Function& function = function_at(offset, size);
    for (unsigned n = 0; n < size; n++)
        store(function, offset % kEach + n, static_cast<std::uint8_t>(value >> 8 * n));
    line();
}

void SdioFunctions::reset() {
    card_ = {};
    descriptions_ = {};
    functions_ = {};
    for (Function& function : functions_) {
        function.regs[kPortAddress + 2] = 1;
        function.regs[kRevision] = kStepB2;
    }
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
    if (at == kHostSays && (value & kWakeUp))
        wake_(function);
}

bool SdioFunctions::asks_host(unsigned function) const {
    return functions_[function].regs[kHostAsks] & functions_[function].regs[kHostMask];
}

std::uint8_t SdioFunctions::describes(unsigned function, std::uint32_t at) const {
    return at < kDescription ? descriptions_[function * kDescription + at] : 0;
}

// The ROM and Bluetooth's half, which have only port 0, say in the card's status alone that it is ready.
bool SdioFunctions::offers(const Function& function, unsigned port, Addr offered, std::uint8_t ready) {
    return (function.regs[offered + port / 8] >> port % 8 & 1) || (!port && (function.regs[kCardStatus] & ready));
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
    if (!offers(f, port, kSendPorts, kMayRead)) {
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
    if (!offers(f, port, kReceivePorts, kMayWrite)) {
        wires_.diag.stop("radio chip", "the kernel writes to port " + std::to_string(port) + " of function " +
                                           std::to_string(function + 1) + ", which is not free");
        return;
    }
    if (!bus_.write_block(f.receive[port], data))
        wires_.diag.stop("radio chip", "a packet of the kernel's to " + hex_number(f.receive[port]) + ", no memory");
    done(f, port, kReceivePorts, kWrote);
}

}  // namespace vitaemu
