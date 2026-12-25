#include "hw/syscon/k0r_host_link.h"

#include "cpu/rl78/k0r.h"
#include "hw/syscon/k0r_timers.h"

namespace vitaemu {
namespace {

constexpr std::uint32_t kSsr = 0xF0100, kSmr = 0xF0110, kScr = 0xF0118, kSs = 0xF0122, kSt = 0xF0124, kSps = 0xF0126, kSdr = 0xFFF10;
constexpr std::uint16_t kBusy = 0x40, kFull = 0x20;
constexpr std::uint16_t kSmrModelled = 0x0020, kScrModelled = 0xF087;  // master, interrupt at the end of a byte; 8 bits, low bit first
constexpr std::uint32_t kDsa[2] = {0xFFFB0, 0xFFFB1}, kDra[2] = {0xFFFB2, 0xFFFB4}, kDbc[2] = {0xFFFB6, 0xFFFB8};
constexpr std::uint32_t kDmc[2] = {0xFFFBA, 0xFFFBB}, kDrc[2] = {0xFFFBC, 0xFFFBD};
constexpr std::uint16_t kTrigger = 0x80, kToRegister = 0x40, kLinkTrigger = 6;  // DMC
constexpr std::uint16_t kEnabled = 0x80, kStarted = 0x01;                       // DRC

}  // namespace

K0rHostLink::K0rHostLink(std::span<std::uint8_t> ram, K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler, Diagnostics& diagnostics)
    : ram_(ram), registers_(registers), interrupts_(interrupts), scheduler_(scheduler) {
    registers_.add(kSsr, {.name = "SSR00", .size = 2, .read = [this] { return static_cast<std::uint16_t>((busy_ ? kBusy : 0) | (full_ ? kFull : 0)); },
                          .write = [this](std::uint16_t, std::uint16_t) { registers_.unsupported(kSsr, "it is a status and cannot be written"); }});
    registers_.add(kSmr, {.name = "SMR00", .size = 2});
    registers_.add(kScr, {.name = "SCR00", .size = 2});
    registers_.add(kSps, {.name = "SPS0", .size = 2});
    const auto zero = [] { return std::uint16_t{0}; };
    registers_.add(kSs, {.name = "SS0", .size = 2, .read = zero, .write = [this](std::uint16_t bits, std::uint16_t) {
                             if (bits & 1)
                                 on_ = true;
                             if (bits & 4 && on_channel2)
                                 on_channel2(true);
                         }});
    registers_.add(kSt, {.name = "ST0", .size = 2, .read = zero, .write = [this](std::uint16_t bits, std::uint16_t) {
                             if (bits & 4 && on_channel2)
                                 on_channel2(false);
                             if (!(bits & 1))
                                 return;
                             on_ = busy_ = false;
                             scheduler_.cancel(event_);
                         }});
    registers_.add(kSdr, {.name = "SDR00", .size = 2, .whole = true, .read_low = [this] { return receive(); }, .write_low = [this](std::uint8_t value) { send(value); }});
    diagnostics.mask_range(kSdr, 2);

    static constexpr const char* kNames[2][5] = {{"DSA0", "DRA0", "DBC0", "DMC0", "DRC0"}, {"DSA1", "DRA1", "DBC1", "DMC1", "DRC1"}};
    for (unsigned n = 0; n < 2; ++n) {
        registers_.add(kDsa[n], {.name = kNames[n][0]});
        registers_.add(kDra[n], {.name = kNames[n][1], .size = 2});
        registers_.add(kDbc[n], {.name = kNames[n][2], .size = 2});
        registers_.add(kDmc[n], {.name = kNames[n][3], .write = [this, n](std::uint16_t value, std::uint16_t) {
                                     registers_.set(kDmc[n], value & ~kTrigger);
                                     if (value & kTrigger)
                                         move(n);
                                 }});
        registers_.add(kDrc[n], {.name = kNames[n][4], .write = [this, n](std::uint16_t value, std::uint16_t old) { start(n, value, old); }});
    }
}

void K0rHostLink::state(State& s) {
    s.rest(!busy_, "a byte is on its way to the SoC");
    s.value(on_);
    s.value(full_);
    s.value(received_);
}

void K0rHostLink::send(std::uint8_t value) {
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

std::uint8_t K0rHostLink::receive() {
    full_ = false;
    return received_;
}

void K0rHostLink::finished() {
    busy_ = false;
    received_ = on_byte(sending_);
    full_ = true;
    interrupts_.request(kEndOfByte);
    for (unsigned n = 0; n < 2; ++n)  // the lower channel goes first: it takes the byte before the other sends one
        if ((registers_.value(kDmc[n]) & 0x0F) == kLinkTrigger)
            move(n);
}

void K0rHostLink::start(unsigned n, std::uint16_t value, std::uint16_t old) {
    if (value & ~(kEnabled | kStarted))
        return registers_.unsupported(kDrc[n], "bits nobody knows");
    if (!(value & kEnabled))
        registers_.set(kDrc[n], 0);
    if (!(value & kStarted) || !(value & kEnabled) || old & kStarted)
        return;
    const std::uint16_t mode = registers_.value(kDmc[n]);
    if (registers_.value(kDsa[n]) != (kSdr & 0xFF) || (mode & ~kToRegister) != kLinkTrigger)
        registers_.unsupported(kDmc[n], "only single bytes between RAM and the link are modelled");
}

// One byte, if the channel is running.
void K0rHostLink::move(unsigned n) {
    if (registers_.value(kDrc[n]) != (kEnabled | kStarted))
        return;
    const std::uint32_t at = 0xF0000u + registers_.value(kDra[n]);
    if (at < K0rCpu::kRamBase || at - K0rCpu::kRamBase >= ram_.size())
        return registers_.unsupported(kDra[n], "an address outside RAM");
    std::uint8_t& byte = ram_[at - K0rCpu::kRamBase];
    if (registers_.value(kDmc[n]) & kToRegister)
        send(byte);
    else
        byte = receive();
    registers_.set(kDra[n], static_cast<std::uint16_t>(at + 1));
    const std::uint16_t left = (registers_.value(kDbc[n]) - 1) & 0x3FF;  // 0 stands for 1024
    registers_.set(kDbc[n], left);
    if (left)
        return;
    registers_.set(kDrc[n], kEnabled);
    interrupts_.request(kDmaDone[n]);
}

}  // namespace vitaemu
