#include "hw/syscon/k0r_serial.h"

#include "hw/syscon/k0r_timers.h"

namespace vitaemu {
namespace {

constexpr std::uint32_t kSsr = 0xF0104, kSir = 0xF010C, kSmr = 0xF0114, kScr = 0xF011C, kSps = 0xF0126, kSdr = 0xFFF44;
constexpr std::uint16_t kBusy = 0x40, kFull = 0x20;
constexpr std::uint16_t kSmrModelled = 0x0020, kScrModelled = 0xC007;  // master, interrupt at the end of a byte; 8 bits, high bit first
constexpr std::uint16_t kEndOfByte = 0x24;

}  // namespace

K0rSerial::K0rSerial(K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler, Diagnostics& diagnostics)
    : registers_(registers), interrupts_(interrupts), scheduler_(scheduler) {
    registers_.add(kSsr, {.name = "SSR02", .size = 2, .read = [this] { return static_cast<std::uint16_t>((busy_ ? kBusy : 0) | (full_ ? kFull : 0)); },
                          .write = [this](std::uint16_t, std::uint16_t) { registers_.unsupported(kSsr, "it is a status and cannot be written"); }});
    registers_.add(kSir, {.name = "SIR02", .size = 2, .read = [] { return std::uint16_t{0}; }});  // clears errors, and there are none
    registers_.add(kSmr, {.name = "SMR02", .size = 2});
    registers_.add(kScr, {.name = "SCR02", .size = 2});
    registers_.add(kSdr, {.name = "SDR02", .size = 2, .whole = true, .read_low = [this] {
                              full_ = false;
                              return received_;
                          }, .write_low = [this](std::uint8_t value) { send(value); }});
    diagnostics.mask_range(kSdr, 2);
}

void K0rSerial::enable(bool on) {
    on_ = on;
    if (on)
        return;
    busy_ = false;
    scheduler_.cancel(event_);
}

void K0rSerial::state(State& s) {
    s.rest(!busy_, "a byte is on its way to a touch panel");
    s.value(on_);
    s.value(full_);
    s.value(received_);
}

void K0rSerial::send(std::uint8_t value) {
    if (!on_ || registers_.value(kSmr) != kSmrModelled || registers_.value(kScr) != kScrModelled)
        return registers_.unsupported(kSdr, "a byte to send, and the channel is off or set up in a way that is not modelled");
    if (busy_)
        return registers_.unsupported(kSdr, "a byte to send while the last one is on its way");
    if (!on_byte)
        return registers_.unsupported(kSdr, "a byte to send, and nothing at the other end");
    busy_ = true;
    sending_ = value;
    const std::uint64_t bit = 2 * ((registers_.value(kSdr) >> 9) + 1ull) << (registers_.value(kSps) & 15);
    event_ = scheduler_.schedule(8 * bit * kK0rClock, [this] { finished(); });
}

void K0rSerial::finished() {
    busy_ = false;
    received_ = on_byte(sending_);
    full_ = true;
    interrupts_.request(kEndOfByte);
}

}  // namespace vitaemu
