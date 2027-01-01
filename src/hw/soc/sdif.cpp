#include "hw/soc/sdif.h"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/numbers.h"

namespace vitaemu {

namespace {

// Normal status bits.
constexpr std::uint16_t kCommandComplete = 0x0001, kTransferComplete = 0x0002, kBufferWriteReady = 0x0010,
                        kBufferReadReady = 0x0020, kCardInterrupt = 0x0100;
constexpr std::uint16_t kErrorSummary = 0x8000;
// Error status bits.
constexpr std::uint16_t kCommandTimeout = 0x0001;
// Bits of the present state: no other command with data, the data lines are in use, and which way.
constexpr std::uint32_t kCommandInhibit = 0x0001, kDataInhibit = 0x0006, kWriting = 0x0100, kReading = 0x0200;
constexpr std::uint16_t kCardClock = 0x0004;  // of the clock register: the card gets it
constexpr std::uint64_t kBaseClock = 48'000'000;
constexpr unsigned kAskStatus = 13;
// Bits of a command and of a short answer, of a long one, clocks between the two (2 to 64 are allowed) and those
// after which the host waits no longer.
constexpr unsigned kCommandBits = 48, kLongBits = 136, kUntilAnswer = 8, kNoAnswer = 64;

// The data lines that the host control register chooses.
unsigned data_lines(std::uint32_t host_control) {
    if (host_control & 0x20)
        return 8;
    return host_control & 0x02 ? 4 : 1;
}

unsigned answer_bits(SdifCard::Kind kind) {
    if (kind == SdifCard::Kind::None)
        return 0;
    return kind == SdifCard::Kind::R2 ? kLongBits : kCommandBits;
}

}  // namespace

Sdif::Sdif(Bus& bus, Diagnostics& diag, const char* name) : bus_(bus), diag_(diag), name_(name) {}

void Sdif::take_time(Scheduler& scheduler, std::function<Picoseconds()> now, std::function<void()> alarm_set) {
    scheduler_ = &scheduler;
    now_ = std::move(now);
    alarm_set_ = std::move(alarm_set);
}

// Each block on the data lines: its bits, a start and an end bit and 16 of a checksum.
Picoseconds Sdif::on_the_bus(std::size_t size) const {
    const unsigned width = data_lines(host_control_);
    const std::size_t block = block_size_ & 0xFFF;
    const std::size_t blocks = block ? size / block : 0;
    return clocks(size * 8 / width + blocks * 18);
}

Picoseconds Sdif::clocks(std::uint64_t n) const {
    const unsigned divider = clock_ >> 8;  // 0: the base clock as it is, else over twice this
    return n * (divider ? 2 * divider : 1) * 1'000'000 / (kBaseClock / 1'000'000);
}

std::uint64_t Sdif::schedule(Picoseconds time, std::function<void()> then) {
    const Picoseconds clock = scheduler_->now();
    const Picoseconds ends = now_() + time;
    const std::uint64_t event = scheduler_->schedule(std::max(ends, clock) - clock, std::move(then));
    alarm_set_();
    return event;
}

void Sdif::finish_after(Picoseconds time, bool to_card, std::uint16_t status) {
    if (!scheduler_) {
        raise(status);
        return;
    }
    to_card_ = to_card;
    event_ = schedule(time, [this, status] {
        event_ = 0;
        raise(status);
    });
}

// What a command's answer brings: now, or once it is there.
void Sdif::answer_after(Picoseconds time, std::function<void()> then) {
    if (!time) {
        then();
        return;
    }
    command_ = schedule(time, [this, then = std::move(then)] {
        command_ = 0;
        then();
    });
}

void Sdif::give_up_data() {
    if (event_)
        scheduler_->cancel(std::exchange(event_, 0));
    if (command_)
        scheduler_->cancel(std::exchange(command_, 0));
    fifo_.clear();
    fifo_block_left_ = 0;
    outgoing_.clear();
    outgoing_wanted_ = 0;
}

void Sdif::reset() {
    block_size_ = block_count_ = transfer_mode_ = last_command_ = 0;
    argument_ = adma_address_ = 0;
    response_.fill(0);
    host_control_ = power_ = timeout_ = 0;
    clock_ = 0;
    normal_status_ = error_status_ = 0;
    enables_.fill(0);
    give_up_data();
    line();
}

// A status bit appears only if it is enabled; the line needs the other enable as well.
void Sdif::raise(std::uint16_t normal, std::uint16_t errors) {
    normal_status_ |= normal & enables_[0];
    error_status_ |= errors & enables_[1];
    line();
}

void Sdif::card_interrupt(bool level) {
    card_asks_ = level;
    line();
}

void Sdif::line() {
    // Unlike the others this one follows the card, and writing a one does not end it.
    normal_status_ &= static_cast<std::uint16_t>(~kCardInterrupt);
    if (card_asks_)
        normal_status_ |= kCardInterrupt & enables_[0];
    const bool level = (normal_status_ & enables_[2]) || (error_status_ & enables_[3]);
    if (level != std::exchange(level_, level) && on_interrupt)
        on_interrupt(level);
}

std::uint32_t Sdif::read(Addr offset, unsigned size) {
    const auto need = [&](unsigned want) {
        if (size != want)
            throw UnmappedOffset(name(), offset);
    };
    switch (offset) {
    case 0x04: need(2); return block_size_;
    case 0x06: need(2); return block_count_;
    case 0x08: need(4); return argument_;
    case 0x0C: need(2); return transfer_mode_;
    case 0x0E: need(2); return last_command_;
    case 0x10:
    case 0x14:
    case 0x18:
    case 0x1C: need(4); return response_[(offset - 0x10) / 4];
    case 0x20: {
        // The data port: as many bytes as the access is wide.
        if (event_ || fifo_.size() < size)
            throw UnmappedOffset(name(), offset);  // nothing to read: a guest error
        std::uint32_t value = 0;
        for (unsigned i = 0; i < size; i++) {
            value |= static_cast<std::uint32_t>(fifo_.front()) << (8 * i);
            fifo_.pop_front();
        }
        fifo_block_left_ -= size < fifo_block_left_ ? size : fifo_block_left_;
        if (fifo_block_left_ == 0) {
            if (fifo_.empty()) {
                raise(kTransferComplete);
            } else {
                const std::size_t block = block_size_ & 0xFFF;
                fifo_block_left_ = fifo_.size() < block ? fifo_.size() : block;
                raise(kBufferReadReady);
            }
        }
        return value;
    }
    case 0x24: {
        need(4);
        // Card state stable; card present; buffer read enable while PIO data waits.
        std::uint32_t state = 0x00020000;
        if (card_)
            state |= 0x00050000;
        if (command_)
            state |= kCommandInhibit;
        if (event_) {
            state |= kDataInhibit | (to_card_ ? kWriting : kReading);
        } else if (!fifo_.empty()) {
            state |= 0x00000800;
        }
        if (outgoing_wanted_)
            state |= 0x00000400;  // buffer write enable
        return state;
    }
    case 0x28: need(1); return host_control_;
    case 0x29: need(1); return power_;
    case 0x2C: need(2); return clock_;
    case 0x2E: need(1); return timeout_;
    case 0x2F: need(1); return 0;  // a reset is over as soon as it is asked for
    case 0x30: need(2); return normal_status_ | (error_status_ ? kErrorSummary : 0);
    case 0x32: need(2); return error_status_;
    case 0x34:
    case 0x36:
    case 0x38:
    case 0x3A: need(2); return enables_[(offset - 0x34) / 2];
    case 0x58: need(4); return adma_address_;
    // From here on: what a development kit's driver prints as well when nobody answers a command. None of it is used,
    // or ever set, and no error of these kinds is raised.
    case 0x2A:
    case 0x2B:
    case 0x54: need(1); return 0;
    case 0x3C:
    case 0x50:
    case 0x52:
    case 0x80: need(2); return 0;
    case 0x00:
    case 0x40:
    case 0x48: need(4); return 0;  // what the controller is capable of is not known: STANDINS.md, 430
    case 0xFC: need(2); return level_;
    default: throw UnmappedOffset(name(), offset);
    }
}

void Sdif::write(Addr offset, unsigned size, std::uint32_t value) {
    access(offset, size, value);
    line();
}

void Sdif::access(Addr offset, unsigned size, std::uint32_t value) {
    const auto need = [&](unsigned want) {
        if (size != want)
            throw UnmappedOffset(name(), offset);
    };
    switch (offset) {
    case 0x04:
        need(2);
        block_size_ = static_cast<std::uint16_t>(value);
        break;
    case 0x06:
        need(2);
        block_count_ = static_cast<std::uint16_t>(value);
        break;
    case 0x08:
        need(4);
        argument_ = value;
        break;
    case 0x0C:
        need(2);
        transfer_mode_ = static_cast<std::uint16_t>(value);
        break;
    case 0x0E:
        need(2);
        last_command_ = static_cast<std::uint16_t>(value);
        run_command(last_command_);
        break;
    case 0x20: {
        if (outgoing_.size() + size > outgoing_wanted_)
            throw UnmappedOffset(name(), offset);  // nobody wants it: a guest error
        for (unsigned i = 0; i < size; i++)
            outgoing_.push_back(static_cast<std::uint8_t>(value >> 8 * i));
        const std::size_t block = block_size_ & 0xFFF;
        if (outgoing_.size() == outgoing_wanted_) {
            const std::size_t all = std::exchange(outgoing_wanted_, 0);
            card_->take(std::exchange(outgoing_, {}));
            finish_after(std::max(outgoing_writing_, on_the_bus(all)), true, kTransferComplete);
        } else if (outgoing_.size() % block == 0) {
            raise(kBufferWriteReady);
        }
        break;
    }
    case 0x28:
        need(1);
        host_control_ = static_cast<std::uint8_t>(value);
        break;
    case 0x29:
        need(1);
        power_ = static_cast<std::uint8_t>(value);
        break;
    case 0x2C:
        need(2);
        // The internal clock is stable (bit 1) as soon as it is enabled (bit 0).
        clock_ = static_cast<std::uint16_t>((value & ~2u) | ((value & 1) ? 2 : 0));
        break;
    case 0x2E:
        need(1);
        timeout_ = static_cast<std::uint8_t>(value);
        break;
    case 0x2F:
        need(1);
        if (value & 1) {
            reset();  // the whole controller; the card is not touched
        } else if (value & 6) {
            give_up_data();  // the command or data line
        }
        break;
    case 0x30:
        need(2);
        normal_status_ &= static_cast<std::uint16_t>(~value);
        break;
    case 0x32:
        need(2);
        error_status_ &= static_cast<std::uint16_t>(~value);
        break;
    case 0x34:
    case 0x36:
    case 0x38:
    case 0x3A:
        need(2);
        enables_[(offset - 0x34) / 2] = static_cast<std::uint16_t>(value);
        break;
    case 0x58:
        need(4);
        adma_address_ = value;
        break;
    default: throw UnmappedOffset(name(), offset);
    }
}

void Sdif::run_command(std::uint16_t command) {
    commands_++;
    const unsigned index = command >> 8;
    const unsigned response_type = command & 3;  // 0 none, 1 long, 2 short, 3 short with busy
    const bool data_present = (command & 0x20) != 0;
    if (scheduler_ && !(clock_ & kCardClock)) {
        diag_.stop("sdif", "CMD" + std::to_string(index) + ": the card has no clock");
        return;
    }
    if (command_) {
        diag_.stop("sdif", "CMD" + std::to_string(index) + ": sent while another command is on its way");
        return;
    }
    const bool timed = scheduler_ && timed_commands_;
    if (!event_) {
        give_up_data();
    } else if (index != kAskStatus) {
        diag_.stop("sdif", "CMD" + std::to_string(index) + ": sent while data of another command are on their way");
        return;
    }

    SdifCard::Reply reply;
    if (!card_ || !card_->command(index, argument_, reply)) {
        answer_after(timed ? clocks(kCommandBits + kNoAnswer) : 0, [this] { raise(0, kCommandTimeout); });
        return;  // nobody answered
    }

    const unsigned bits = answer_bits(reply.kind);
    const Picoseconds answered = timed ? clocks(kCommandBits + (bits ? kUntilAnswer + bits : 0)) : 0;
    // The response registers. A long response arrives without its checksum byte, so it
    // sits eight bits down from where the card's register has it.
    std::array<std::uint32_t, 4> response = response_;
    if (reply.kind == SdifCard::Kind::R2) {
        for (unsigned i = 0; i < 4; i++) {
            std::uint32_t word = 0;
            for (unsigned k = 0; k < 4; k++) {
                const unsigned byte = 4 * i + k + 1;
                if (byte < 16)
                    word |= static_cast<std::uint32_t>(reply.wide[byte]) << (8 * k);
            }
            response[i] = word;
        }
    } else if (reply.kind != SdifCard::Kind::None) {
        response[0] = reply.word;
    }
    std::uint16_t raised = kCommandComplete;
    if (response_type == 3)
        raised |= kTransferComplete;  // the busy signal has ended

    const bool to_card = reply.wants != 0;
    const std::size_t size = to_card ? reply.wants : reply.data.size();
    if (data_present != (size != 0)) {
        diag_.stop("sdif",
                   "CMD" + std::to_string(index) + ": the host and the card disagree about whether data follows");
        return;
    }
    std::optional<Picoseconds> time;  // until the data are over
    std::uint16_t then = 0;
    std::size_t wanted = 0;  // by PIO
    if (data_present) {
        if (to_card != !(transfer_mode_ & 0x10)) {
            diag_.stop("sdif",
                       "CMD" + std::to_string(index) + ": the host and the card disagree about the way the data goes");
            return;
        }
        const std::size_t block = block_size_ & 0xFFF;
        const std::size_t blocks = (transfer_mode_ & 0x02) ? block_count_ : 1;
        if (block * blocks != size) {
            diag_.stop("sdif", "CMD" + std::to_string(index) + ": the host expects " + std::to_string(block * blocks) +
                                   " bytes, a different size from the card's " + std::to_string(size));
            return;
        }
        if (transfer_mode_ & 0x01) {
            if ((host_control_ & 0x18) != 0x10) {
                diag_.stop("sdif", "CMD" + std::to_string(index) + ": DMA other than 32-bit ADMA2 is not modelled");
                return;
            }
            Parts parts;
            if (!adma_parts(size, parts))
                return;
            Bytes& data = reply.data;
            data.resize(size);
            std::size_t offset = 0;
            for (const auto& [at, take] : parts) {
                const std::span<std::uint8_t> part(data.data() + offset, take);
                if (!(to_card ? bus_.read_block(at, part) : bus_.write_block(at, part))) {
                    diag_.stop("sdif", "an ADMA2 target at " + hex_digits(at) + " crosses out of its memory");
                    return;
                }
                offset += take;
            }
            if (to_card)
                card_->take(data);
            time = reply.access + std::max({reply.reading, reply.writing, on_the_bus(size)});
            then = kTransferComplete;
        } else if (to_card) {
            wanted = size;
            outgoing_writing_ = reply.writing;
            raised |= kBufferWriteReady;
        } else {
            fifo_.assign(reply.data.begin(), reply.data.end());
            fifo_block_left_ = block;
            time = reply.access + std::max(reply.reading, on_the_bus(size));
            then = kBufferReadReady;
        }
    }
    if (time && !scheduler_)
        raised |= then;
    answer_after(answered, [this, raised, response, wanted] {
        response_ = response;
        if (wanted)
            outgoing_wanted_ = wanted;
        raise(raised);
    });
    if (time && scheduler_)
        finish_after(answered + *time, to_card, then);
}

// Walks the ADMA2 descriptor table: where `size` bytes are, or go. Everything is checked
// before the first byte moves.
bool Sdif::adma_parts(std::size_t size, Parts& parts) {
    std::size_t covered = 0;
    Addr at = adma_address_;
    while (covered < size) {
        std::uint8_t d[8];
        if (!bus_.read_block(at, d)) {
            diag_.stop("sdif", "the ADMA2 table at " + hex_digits(at) + " is not in memory");
            return false;
        }
        const std::uint8_t attr = d[0];
        // Valid, and a transfer (act = 2). Links and reserved kinds are not modelled.
        if (!(attr & 0x01) || (attr & 0x30) != 0x20) {
            diag_.stop("sdif", "ADMA2 descriptor at " + hex_digits(at) + " is not a valid transfer descriptor");
            return false;
        }
        std::size_t length = d[2] | d[3] << 8;
        if (length == 0)
            length = 0x10000;
        const Addr target = d[4] | d[5] << 8 | d[6] << 16 | static_cast<Addr>(d[7]) << 24;
        const std::size_t take = length < size - covered ? length : size - covered;
        const std::uint64_t last = std::uint64_t{target} + take - 1;
        if (last > 0xFFFFFFFFu || !bus_.ram(target, 1) || !bus_.ram(static_cast<Addr>(last), 1)) {
            diag_.stop("sdif", "an ADMA2 descriptor's target, " + std::to_string(take) + " bytes at " +
                                   hex_digits(target) + ", is not memory");
            return false;
        }
        parts.emplace_back(target, take);
        covered += take;
        if ((attr & 0x02) && covered < size) {
            diag_.stop("sdif", "the ADMA2 table is shorter than the transfer: it ends after " +
                                   std::to_string(covered) + " of " + std::to_string(size) + " bytes");
            return false;
        }
        at += 8;
    }
    return true;
}

}  // namespace vitaemu
