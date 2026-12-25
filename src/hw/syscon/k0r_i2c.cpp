#include "hw/syscon/k0r_i2c.h"

#include <cstdio>

#include "hw/syscon/k0r_timers.h"

namespace vitaemu {
namespace {

constexpr std::uint32_t kIica = 0xFFF50, kIics = 0xFFF51, kControl = 0xF0230, kWidthLow = 0xF0232, kWidthHigh = 0xF0233;
constexpr std::uint16_t kOn = 0x80, kGoOn = 0x20, kStopInterrupt = 0x10, kNinthClock = 0x08, kAcknowledge = 0x04, kStart = 2, kStop = 1;
constexpr std::uint16_t kMaster = 0x80, kSending = 0x08, kAcknowledged = 0x04, kStartSeen = 0x02;

}  // namespace

K0rI2c::K0rI2c(K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler, Diagnostics& diagnostics)
    : registers_(registers), interrupts_(interrupts), scheduler_(scheduler), diag_(diagnostics) {
    registers_.add(kIica, {.name = "IICA", .write = [this](std::uint16_t v, std::uint16_t) { address(v); }});
    registers_.add(kIics, {.name = "IICS", .write = [this](std::uint16_t, std::uint16_t old) {
                               registers_.set(kIics, old);
                               registers_.unsupported(kIics, "it is a status and cannot be written");
                           }});
    registers_.add(0xFFF52, {.name = "IICF"});
    registers_.add(kControl, {.name = "IICCTL0", .write = [this](std::uint16_t v, std::uint16_t) { control(v); }});
    registers_.add(0xF0231, {.name = "IICCTL1"});
    registers_.add(kWidthLow, {.name = "IICWL", .reset = 0xFF});
    registers_.add(kWidthHigh, {.name = "IICWH", .reset = 0xFF});
    registers_.add(0xF0234, {.name = "SVA"});
}

void K0rI2c::attach(std::uint8_t address, I2cDevice& device) { devices_[address >> 1] = &device; }

void K0rI2c::cancel() {
    scheduler_.cancel(event_);
    event_ = 0;
}

void K0rI2c::state(State& s) {
    s.rest(state_ == Transfer::Idle, "a transfer is under way on the I2C bus");
    s.event(scheduler_, event_, [this] { interrupt(); });
}

void K0rI2c::interrupt() {
    event_ = 0;
    interrupts_.request(0x2A);
}

void K0rI2c::interrupt_after(unsigned bits) {
    cancel();
    const Picoseconds bit = (registers_.value(kWidthLow) + registers_.value(kWidthHigh)) * kK0rClock;
    event_ = scheduler_.schedule(bits * bit, [this] { interrupt(); });
}

void K0rI2c::control(std::uint16_t value) {
    // These three are orders, not settings: they read as 0.
    registers_.set(kControl, value & ~(kGoOn | kStart | kStop));
    if (!(value & kOn) || value & kStop) {
        if (device_)
            device_->stop();
        device_ = nullptr;
        state_ = Transfer::Idle;
        registers_.set(kIics, 0);
        cancel();
        if (value & kOn && value & kStopInterrupt)
            interrupt_after(1);
    } else if (value & kStart) {
        registers_.set(kIics, kMaster | kStartSeen);
        state_ = Transfer::Started;
    } else if (value & kGoOn) {
        release();
    }
}

// The wait is over: what comes next of a byte that is being received.
void K0rI2c::release() {
    const std::uint16_t control = registers_.value(kControl);
    if (state_ == Transfer::Receiving && !(control & kNinthClock))
        return receive(8);
    if (state_ == Transfer::Held) {
        // The ninth clock, with or without an acknowledge; then the next byte, or a wait.
        if (control & kNinthClock) {
            state_ = Transfer::Over;
            return interrupt_after(1);
        }
        if (control & kAcknowledge)
            return receive(9);
    }
    registers_.unsupported(kControl, "a transfer goes on in a way that is not modelled");
}

void K0rI2c::receive(unsigned bits) {
    registers_.set(kIica, device_->read());
    state_ = Transfer::Held;
    interrupt_after(bits);
}

void K0rI2c::address(std::uint16_t value) {
    const auto byte = static_cast<std::uint8_t>(value);
    bool acknowledged = true;
    if (state_ == Transfer::Started) {
        device_ = devices_[value >> 1];
        acknowledged = device_ != nullptr;
        if (device_) {
            device_->start(value & 1);
        } else {
            char text[40];
            std::snprintf(text, sizeof text, "I2C: no device at 0x%02X", static_cast<unsigned>(value));
            diag_.event(Channel::Syscon, text);
        }
        state_ = !device_ ? Transfer::Over : value & 1 ? Transfer::Receiving : Transfer::Sending;
    } else if (state_ == Transfer::Sending) {
        device_->write(byte);
    } else {
        return registers_.unsupported(kIica, "a byte without a start before it");
    }
    const bool sends = state_ == Transfer::Sending || (state_ == Transfer::Over && !(value & 1));
    registers_.set(kIics, kMaster | (sends ? kSending : 0) | (acknowledged ? kAcknowledged : 0));
    interrupt_after(9);
}

}  // namespace vitaemu
