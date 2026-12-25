#include "hw/soc/msif.h"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <utility>

namespace vitaemu {
namespace {

// Status: what happened, and that eight bytes can go through the FIFO.
constexpr std::uint16_t kTimeout = 0x0100, kChecksum = 0x0200, kReady = 0x1000, kStickCalls = 0x2000, kFifoReady = 0x4000,
                        kEvents = kTimeout | kChecksum | kReady | kStickCalls;
// Its control register.
constexpr std::uint16_t kEight = 0x0040, kSerial = 0x0080, kCallsOn = 0x2000, kReadClears = 0x4000, kReset = 0x8000,
                        kControlAtReset = 0x20A5;
// How long it waits for "ready": four times these bits, and 2 clocks (docs/STANDINS.md, 378).
constexpr std::uint16_t kPatienceBits = 7;
// The slot's lines between packets: the bus state is low and nobody drives the data.
constexpr Pins kAtRest{1 << SlotAdapter::kBusState, 0};
// The programs' control register: start, done, and taking note of it.
constexpr std::uint16_t kStart = 1, kDone = 4, kSeen = 8, kMode = 0xF0;
// How a program ended. The upper byte is what a console showed after a program of each mode.
constexpr std::uint16_t kEnded = 0x4000, kHalted = 0x0040, kPacketFailed = 0x0020;
constexpr std::uint16_t ended(std::uint16_t mode) { return mode == 0xE0 ? 0x5000 : mode == 0x60 ? 0x4200 : kEnded; }

constexpr std::uint32_t kValid = 0x8000'0000, kMore = 0x4000'0000;  // of a DMA piece
constexpr Picoseconds kSecond = 1'000'000'000'000;
constexpr Picoseconds kTick = 100'000'000;      // of a program's delay
constexpr Picoseconds kSectorDma = 24'200'000;  // no sector by DMA is faster
constexpr unsigned kPatience = 10'000;          // instructions without a wait

// The FIFO moves two words at a time, however few bytes there are left.
constexpr std::size_t rounded(std::size_t size) { return (size + 7) / 8 * 8; }

std::string hex4(std::uint32_t v) {
    char buf[12];
    std::snprintf(buf, sizeof buf, "%04x", v);
    return buf;
}

}  // namespace

Msif::Msif(Bus& bus, Diagnostics& diag, Scheduler& scheduler, std::function<Picoseconds()> now, std::function<void()> alarm_set)
    : bus_(bus), diag_(diag), scheduler_(scheduler), now_(std::move(now)), alarm_set_(std::move(alarm_set)) {
    reset();
}

unsigned Msif::clock_of(std::uint32_t select) {
    constexpr unsigned kClocks[2][4] = {{12'000'000, 24'000'000, 48'000'000, 12'000'000}, {18'500'000, 37'000'000, 55'500'000, 12'000'000}};
    return kClocks[select >> 16 & 1][select & 3];
}

void Msif::after(std::uint64_t& event, Picoseconds time, std::function<void()> then) {
    drop(event);
    const Picoseconds clock = scheduler_.now(), ends = now_() + time;
    event = scheduler_.schedule(std::max(ends, clock) - clock, [&event, then = std::move(then)] {
        event = 0;
        then();
    });
    alarm_set_();
}

void Msif::drop(std::uint64_t& event) {
    if (event)
        scheduler_.cancel(std::exchange(event, 0));
}

void Msif::bad(const std::string& what) { diag_.stop("msif", what); }

// The slot.

void Msif::plug(MemoryStick* stick) {
    if (stick_ == stick)
        return;
    drop(stick_event_);
    if (stick_)
        stick_->set_power(false);
    stick_ = stick;
    if (stick_) {
        stick_->set_power(power_);
        stick_works();
    }
}

void Msif::plug_adapter(SlotAdapter* adapter) {
    if (adapter_ == adapter)
        return;
    if (adapter_)
        adapter_->set_power(false);
    adapter_ = adapter;
    if (adapter_)
        adapter_->set_power(power_);
}

void Msif::set_power(bool on) {
    if (std::exchange(power_, on) == on)
        return;
    if (adapter_)
        adapter_->set_power(on);
    if (!stick_)
        return;
    drop(stick_event_);
    stick_->set_power(on);
    stick_works();
}

// What the last packet set the stick to do. It calls when that is done.
void Msif::stick_works() {
    const std::optional<Picoseconds> time = stick_->begun();
    if (!time)
        return;
    after(stick_event_, *time, [this] {
        if (!stick_->finish())
            return;
        if (running_) {
            stick_called_ = true;  // the program takes note of it, the status does not
            if (std::exchange(waits_, false))
                run_program();
        } else if (control_ & kCallsOn) {
            events_ |= kStickCalls;
        }
        line();
    });
}

// The host part.

unsigned Msif::width() const { return control_ & kEight ? 8 : control_ & kSerial ? 1 : 4; }

// The packet's kind, its bytes and their checksum, and the pauses in which the bus turns round.
Picoseconds Msif::on_the_bus(std::size_t size) const {
    return (8 * (1 + size + 2) / width() + 8) * (kSecond / 1000) / (card_clock() / 1000);
}

Picoseconds Msif::period() const { return (kSecond / 1000) / (card_clock() / 1000); }

std::uint8_t Msif::calls() const {
    if (width() == 1)
        return 0;
    if (adapter_) {  // DATA0 to DATA3 are bits 7, 6, 5 and 0
        const unsigned lines = power_ ? adapter_->levels(kAtRest) : 0;
        return static_cast<std::uint8_t>((lines & 1) << 7 | (lines & 2) << 5 | (lines & 4) << 3 | (lines >> 3 & 1));
    }
    return stick_ ? stick_->interrupt() : 0;
}

bool Msif::fifo_ready() const {
    if (!packet_.active || (!packet_.to_stick && !packet_.arrived))
        return false;
    return packet_.moved < rounded(packet_.size);
}

void Msif::start_packet(std::uint32_t word, bool by_program) {
    const unsigned kind = word >> 12, size = word & 0x7FF;
    if (packet_.active)
        return bad("packet " + hex4(word) + " while another is on its way");
    const bool to_stick = kind == tpc::set_registers || kind == tpc::long_command || kind == tpc::write_register ||
                          kind == tpc::write_short_data || kind == tpc::write_long_data || kind == tpc::command;
    if (!to_stick && kind != tpc::read_long_data && kind != tpc::read_short_data && kind != tpc::read_register && kind != tpc::get_interrupt)
        return bad("packet " + hex4(word) + " is of no known kind");
    if (!size)
        return bad("packet " + hex4(word) + " without data");
    if (!card_clock())
        return bad("packet " + hex4(word) + ": the card has no clock");
    packet_.kind = kind;
    packet_.size = size;
    packet_.active = true;
    packet_.to_stick = to_stick;
    packet_.arrived = false;
    packet_.sound = true;
    packet_.moved = 0;
    if (!to_stick && !by_program)
        send();
}

void Msif::send() {
    if (adapter_) {
        const PacketResult passed = pass_lines();
        if (diag_.stopped())
            return;
        after(packet_event_, passed.clocks * period(), [this, passed] {
            packet_.sound = passed.sound;
            if (passed.ready && !packet_.to_stick)
                packet_.arrived = true;
            else
                packet_over(passed.ready);
        });
        return;
    }
    after(packet_event_, on_the_bus(packet_.size), [this] {
        const bool answered = exchange();
        if (diag_.stopped())
            return;
        if (answered && !packet_.to_stick)
            packet_.arrived = true;  // it is over when the last of it has been read
        else
            packet_over(answered);
    });
}

bool Msif::exchange() {
    if (!stick_ || stick_->bus_width() != width())
        return false;  // nobody understands it
    const std::span<std::uint8_t> data(packet_.data.data(), packet_.size);
    const bool answered = packet_.to_stick ? stick_->take(packet_.kind, data) : stick_->give(packet_.kind, data);
    stick_works();
    return answered;
}

PacketResult Msif::pass_lines() {
    const unsigned patience = control_ & kPatienceBits;
    if (width() == 8 || !power_) {  // nobody there
        PacketResult nobody;
        nobody.clocks = on_the_bus(packet_.size) / period();
        return nobody;
    }
    if (!patience) {
        bad("a packet that waits for the card without end");
        return {};
    }
    const PacketResult passed =
        pass(*adapter_, {packet_.kind, packet_.to_stick, width(), 4 * patience + 2, std::span(packet_.data).first(packet_.size)}, now_(), period());
    if (diag_.wants(vitaemu::Channel::Emmc))
        diag_.event(vitaemu::Channel::Emmc, "sd adapter: packet " + hex4(packet_.kind << 12 | packet_.size) + (width() == 1 ? " on one line, " : " on four lines, ") +
                                       std::to_string(passed.clocks) + " clocks: " + (passed.ready ? "ready" : "nobody is ready"));
    return passed;
}

void Msif::packet_over(bool answered) {
    packet_.active = false;
    events_ |= answered ? kReady : kTimeout;
    if (answered && !packet_.sound)
        events_ |= kChecksum;
    // Between packets a stick calls by pulling DATA0 up, which an adapter's resistor does all the time.
    if (adapter_ && (control_ & kCallsOn) && adapter_->levels(kAtRest) & 1)
        events_ |= kStickCalls;
    line();
}

std::uint32_t Msif::fifo_read() {
    if (packet_.to_stick || !fifo_ready())
        throw UnmappedOffset(name(), 0x34);  // nothing to read: a guest error
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; i++, packet_.moved++)
        if (packet_.moved < packet_.size)
            value |= std::uint32_t{packet_.data[packet_.moved]} << 8 * i;
    return value;
}

void Msif::fifo_write(std::uint32_t value) {
    if (!packet_.active || !packet_.to_stick || packet_.moved >= rounded(packet_.size))
        throw UnmappedOffset(name(), 0x34);  // nobody wants it: a guest error
    for (unsigned i = 0; i < 4; i++, packet_.moved++)
        if (packet_.moved < packet_.size)
            packet_.data[packet_.moved] = static_cast<std::uint8_t>(value >> 8 * i);
    if (packet_.moved == rounded(packet_.size))
        send();
}

std::uint32_t Msif::status() {
    const std::uint32_t value = calls() | events_ | (fifo_ready() ? kFifoReady : 0);
    if (control_ & kReadClears)
        events_ = 0;
    return value;
}

void Msif::line() {
    const bool level = done_ || events_;
    if (level != std::exchange(level_, level) && on_interrupt)
        on_interrupt(level);
}

void Msif::reset_host() {
    drop(packet_event_);
    packet_.active = false;
    events_ = 0;
    control_ = kControlAtReset;
}

void Msif::reset_program() {
    drop(program_event_);
    if (std::exchange(running_, false)) {
        drop(packet_event_);
        packet_.active = false;
    }
    done_ = equal_ = stick_called_ = waits_ = false;
    address_ = mode_ = result_ = count_ = media_ = code_ = latch_ = answer_ = lines_ = 0;
    configuration_ = 0;
    long_command_size_ = 0;
    interface_ = 0;
}

void Msif::reset() {
    reset_program();
    reset_host();
    program_.fill(0);
    dma_ = {};
    command_ = reset_ = 0;
    line();
}

// Programs.

void Msif::Channel::begin(std::uint32_t value) {
    control = value;
    left = 4 * (value & 0xFFFF ? value & 0xFFFF : 0x10000);
}

bool Msif::by_dma(std::size_t size, const std::function<bool(Addr, std::size_t, std::size_t)>& piece) {
    Channel& c = dma_[1];
    for (std::size_t done = 0; done < size;) {
        if (!(c.control & kValid)) {
            bad("a program's data have no place: DMA channel 1 is not set");
            return false;
        }
        if (!c.left) {
            std::uint8_t next[12];
            if (!(c.control & kMore)) {
                bad("a program's data are longer than DMA channel 1's memory");
                return false;
            }
            if (!bus_.read_block(c.next, next)) {
                bad("a DMA descriptor is not in memory");
                return false;
            }
            c.address = rd32(next, 0);
            c.next = rd32(next, 4);
            c.begin(rd32(next, 8));
            continue;
        }
        const std::size_t now = std::min<std::size_t>(c.left, size - done);
        if (!piece(c.address, done, now)) {
            bad("DMA channel 1 leaves the memory");
            return false;
        }
        c.address += static_cast<std::uint32_t>(now);
        c.left -= static_cast<std::uint32_t>(now);
        done += now;
    }
    return true;
}

bool Msif::to_memory(ByteSpan data) {
    return by_dma(data.size(), [&](Addr at, std::size_t done, std::size_t size) {
        return bus_.write_block(at, data.subspan(done, size));
    });
}

bool Msif::from_memory(std::span<std::uint8_t> data) {
    return by_dma(data.size(), [&](Addr at, std::size_t done, std::size_t size) {
        return bus_.read_block(at, data.subspan(done, size));
    });
}

void Msif::end_program(std::uint16_t result) {
    drop(program_event_);
    if (packet_event_) {  // it was told to end
        drop(packet_event_);
        packet_.active = false;
    }
    running_ = waits_ = false;
    done_ = true;
    result_ = result;
    line();
}

void Msif::run_program() {
    for (unsigned n = 0; instruction(); n++)
        if (n == kPatience)
            return bad("a program that never waits and never ends");
}

// A packet of the program's own, `words` long with its instruction; `then` takes what came.
void Msif::run_packet(unsigned words, std::function<void()> then) {
    const std::uint16_t word = program_[address_ + 1 & 0xFF];
    address_ = static_cast<std::uint16_t>(address_ + words);
    // It learns from the status that a packet is over by reading it away.
    if (!(control_ & kReadClears))
        return end_program(kEnded | kPacketFailed);
    start_packet(word, true);
    if (diag_.stopped())
        return;
    stick_called_ = false;
    const std::optional<PacketResult> passed = adapter_ ? std::optional(pass_lines()) : std::nullopt;
    if (diag_.stopped())
        return;
    Picoseconds time = passed ? passed->clocks * period() : on_the_bus(packet_.size);
    if (packet_.kind == tpc::read_long_data || packet_.kind == tpc::write_long_data)
        time = std::max(time, kSectorDma);
    after(packet_event_, time, [this, passed, then = std::move(then)] {
        const bool answered = passed ? passed->ready && passed->sound : exchange();
        packet_.active = false;
        if (diag_.stopped())
            return;
        if (!answered)
            return end_program(kEnded | kPacketFailed);
        then();
        if (!diag_.stopped())
            run_program();
    });
}

bool Msif::instruction() {
    const auto word = [this](unsigned n) { return program_[address_ + n & 0xFF]; };
    const std::uint16_t code = word(0);
    const auto stop = [&] {
        bad("a program's instruction " + hex4(code) + " at " + std::to_string(address_ & 0xFF) + " is not known");
        return false;
    };
    const auto is = [&](unsigned wanted) {  // the packet that follows
        return static_cast<unsigned>(word(1) >> 12) == wanted;
    };
    if (diag_.stopped())
        return false;
    switch (code >> 8) {
    case 0x00:  // the end, with a code
        if (code > 0xF)
            return stop();
        address_++;
        end_program(ended(mode_) | kHalted | code);
        return false;
    case 0x02:
        address_++;
        after(program_event_, (code & 0xFF) * kTick, [this] { run_program(); });
        return false;
    case 0x03:
        if (code == 0x0301) {  // where the driver's programs go when something is wrong
            address_++;
            end_program(ended(mode_) | kHalted | (code_ & 0xF));
            return false;
        }
        // The programs that write wait with 030B. Its other two bits have to be things that are over
        // by the time the stick calls: the programs look at what it calls for right after.
        if (code != 0x0308 && code != 0x030B)
            return stop();
        if (!stick_called_) {
            waits_ = true;
            return false;
        }
        stick_called_ = false;
        lines_ = calls();
        address_++;
        return true;
    case 0x24:
        if (code != 0x24A1 || !is(tpc::get_interrupt) || (word(1) & 0x7FF) != 1)
            return stop();
        run_packet(2, [this] { answer_ = static_cast<std::uint16_t>(packet_.data[0] << 8); });
        return false;
    case 0x27:
        if (code == 0x2721 && is(tpc::long_command)) {
            if (long_command_size_ != (word(1) & 0x7FFu)) {
                bad("a program sends a command that was not written");
                return false;
            }
            std::copy(long_command_.begin(), long_command_.end(), packet_.data.begin());
            long_command_size_ = 0;
            run_packet(2, [] {});
            return false;
        }
        if (code == 0x27A4 && is(tpc::write_long_data)) {
            if (from_memory(std::span(packet_.data).first(word(1) & 0x7FF)))
                run_packet(2, [] {});
            return false;
        }
        if (code != 0x27A2 || !is(tpc::read_long_data))
            return stop();
        run_packet(2, [this] { to_memory(ByteSpan(packet_.data.data(), packet_.size)); });
        return false;
    case 0x34:
        if (code != 0x3421 || !is(tpc::long_command) || (word(1) & 0x7FF) != 7)
            return stop();
        for (unsigned i = 0; i < 7; i++)
            packet_.data[i] = static_cast<std::uint8_t>(word(2 + i / 2) >> (i & 1 ? 0 : 8));
        run_packet(6, [] {});
        return false;
    case 0x44:
        if (code != 0x4400)
            return stop();
        count_ = word(1);
        address_ += 2;
        return true;
    case 0x46:
        if (code != 0x4600 || word(2) != 0x62A9)
            return stop();
        media_ = word(1);
        address_ += 3;
        return true;
    case 0x47:
        if (code != 0x4700 || word(1) > 0xF)
            return stop();
        code_ = word(1);
        address_ += 2;
        return true;
    case 0x84:
        if (code != 0x8460)
            return stop();
        equal_ = --count_ == word(1);
        address_ += 2;
        return true;
    case 0x89:
    case 0x8A:
        switch (code & 0xFF) {
        case 0x00: break;
        case 0xB4: latch_ = answer_; break;
        case 0xB8: latch_ = lines_; break;
        default: return stop();
        }
        equal_ = !((latch_ ^ word(1)) & ~word(2));  // a bit set in the mask does not count
        address_ += 3;
        return true;
    case 0xA0:
    case 0xA1:
    case 0xA2: {
        if (!(code & 0x80))
            return stop();
        const unsigned when = code >> 8 & 3;
        const int way = (code & 0x40) ? static_cast<int>(code & 0x7F) - 0x80 : code & 0x7F;
        address_ = static_cast<std::uint16_t>(address_ + (when == 2 || equal_ == (when == 0) ? way : 1) & 0xFF);
        return true;
    }
    default: return stop();
    }
}

// The registers.

std::uint16_t Msif::half(Addr offset) const {
    switch (offset) {
    case 0x00: return mode_ | (running_ ? kStart : 0) | (done_ ? kDone : 0);
    case 0x02: return address_;
    case 0x04: return reset_;
    case 0x08: return result_;
    case 0x0C: return static_cast<std::uint16_t>(configuration_);
    case 0x0E: return static_cast<std::uint16_t>(configuration_ >> 16);
    case 0x10: return count_;
    case 0x16: return 0;  // why a command failed; only a refused one is known, and that has codes of its own
    case 0x28: return static_cast<std::uint16_t>(media_ >> 8 | media_ << 8);  // the upper byte comes first
    case 0x30: return command_;
    case 0x3C: return control_;
    // The driver writes these words down after an error. What the rest of them says is not known.
    case 0x06: case 0x0A: case 0x12: case 0x14: case 0x18: case 0x1A: case 0x1C: case 0x1E: case 0x2A: case 0x2C: case 0x2E:
    case 0x32: case 0x3E: case 0x40: case 0x42: case 0x44: case 0x46:
        return 0;
    default: throw UnmappedOffset("msif", offset);
    }
}

std::uint32_t Msif::read(Addr offset, unsigned size) {
    if (offset == 0x38 && size != 1) {
        const std::uint32_t value = status();
        line();
        return value;
    }
    if (size == 4 && offset < 0x48 && !(offset & 3) && offset != 0x34)
        return half(offset) | std::uint32_t{half(offset + 2)} << 16;
    if (size == 4 && offset == 0x34) {
        const std::uint32_t value = fifo_read();
        if (packet_.moved == rounded(packet_.size))
            packet_over(true);
        return value;
    }
    if (size == 4 && offset >= 0x80 && offset < 0xA0 && !(offset & 3)) {
        const Channel& c = dma_[offset >> 4 & 1];
        return std::array{c.address, c.next, c.control, c.unknown}[offset >> 2 & 3];
    }
    if (size == 4 && offset == 0xA0)
        return interface_;
    constexpr Addr kHalves[] = {0x00, 0x02, 0x04, 0x08, 0x10, 0x16, 0x30, 0x3C};
    if (size != 2 || std::find(std::begin(kHalves), std::end(kHalves), offset) == std::end(kHalves))
        throw UnmappedOffset(name(), offset);
    return half(offset);
}

void Msif::write(Addr offset, unsigned size, std::uint32_t value) {
    const auto need = [&](unsigned want) {
        if (size != want)
            throw UnmappedOffset(name(), offset);
    };
    const auto known = [&](std::uint32_t bits) {
        if (value & ~bits)
            bad("register " + hex4(offset) + " written with " + hex4(value) + ": unknown bits");
        return !(value & ~bits);
    };
    switch (offset) {
    case 0x00:
        need(2);
        if (!known(kMode | kStart | kDone | kSeen))
            return;
        if (value & kSeen)
            done_ = false;
        mode_ = value & kMode;
        if ((value & kStart) && !running_) {
            running_ = true;
            equal_ = stick_called_ = false;
            code_ = 0;
            run_program();
        } else if (!(value & kStart) && running_) {
            end_program(kEnded);  // told to end: neither halted nor failed
        }
        break;
    case 0x02:
        need(2);
        if (running_)
            return bad("a new address while a program runs");
        if (known(0xFF))
            address_ = static_cast<std::uint16_t>(value);
        break;
    case 0x04:
        need(2);
        if (!known(5))
            return;
        if (value & 1)
            reset_program();
        reset_ = value & 4;
        break;
    case 0x0C: need(4); configuration_ = value; break;
    case 0x10: need(2); count_ = static_cast<std::uint16_t>(value); break;
    case 0x20:
        need(2);
        if (running_)
            return bad("a program is written while one runs");
        program_[address_ & 0xFF] = static_cast<std::uint16_t>(value);
        address_ = address_ + 1 & 0xFF;
        break;
    case 0x24:
        need(1);
        if (long_command_size_ == long_command_.size())
            return bad("a command of more than 7 bytes for a program");
        long_command_[long_command_size_++] = static_cast<std::uint8_t>(value);
        break;
    case 0x30:
        need(2);
        if (running_)
            return bad("a packet while a program runs");
        command_ = static_cast<std::uint16_t>(value);
        start_packet(value, false);
        break;
    case 0x34: need(4); fifo_write(value); break;
    case 0x38: need(2); events_ &= static_cast<std::uint16_t>(~value); break;
    case 0x3C:
        need(2);
        if (value & kReset)
            reset_host();
        else
            control_ = static_cast<std::uint16_t>(value);
        break;
    case 0x80: case 0x84: case 0x88: case 0x8C: case 0x90: case 0x94: case 0x98: case 0x9C: {
        need(4);
        Channel& c = dma_[offset >> 4 & 1];
        switch (offset & 0xC) {
        case 0x0: c.address = value; break;
        case 0x4: c.next = value; break;
        case 0x8: c.begin(value); break;
        default: c.unknown = value; break;
        }
        break;
    }
    case 0xA0: need(4); interface_ = value; break;
    default: throw UnmappedOffset(name(), offset);
    }
    line();
}

}  // namespace vitaemu
