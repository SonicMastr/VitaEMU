#include "hw/board/radio_card.h"

#include <format>

#include "common/numbers.h"

namespace vitaemu {

namespace {
// The card's own registers
constexpr unsigned kEnable = 0x02, kReady = 0x03, kInterrupts = 0x04, kPending = 0x05, kAbort = 0x06, kBlock = 0x10;
constexpr unsigned kOfEach = 0x100;                       // bytes of registers that say what each function is
constexpr std::uint32_t kCis = 0x1000, kCisSize = 0x100;  // where `describe` is read, for each too

Bytes cis(unsigned function) {
    Bytes out;
    const auto put = [&](std::uint8_t kind, std::initializer_list<int> body) {
        out.push_back(kind);
        out.push_back(static_cast<std::uint8_t>(body.size()));
        for (const int b : body)
            out.push_back(static_cast<std::uint8_t>(b));
    };
    const int product = 0x18 + static_cast<int>(function);  // 0x9119 Wi-Fi, 0x911A Bluetooth
    put(0x20, {0xDF, 0x02, product, 0x91});
    put(0x21, {0x0C, 0x00});
    if (!function) {
        put(0x22, {0x00, 0x00, 0x02, 0x32});
    } else {
        Bytes body(42);
        body[0] = 1;
        body[1] = 1;
        body[13] = 2;  // blocks of up to 512 bytes
        out.push_back(0x22);
        out.push_back(42);
        out.insert(out.end(), body.begin(), body.end());
    }
    out.push_back(0xFF);
    out.resize(kCisSize, 0xFF);
    return out;
}

std::uint8_t part(std::uint32_t word, unsigned n) { return static_cast<std::uint8_t>(word >> 8 * n); }

void set_part(std::uint16_t& half, unsigned n, std::uint8_t value) {
    half = static_cast<std::uint16_t>((half & ~(0xFF << 8 * n)) | value << 8 * n);
}
}  // namespace

void RadioCard::reset() {
    common_.fill(0);
    common_[0x00] = 0x32;  // SDIO 2.0
    common_[0x01] = 0x02;
    common_[0x08] = 0x13;  // reads while it writes, many blocks at once, and asks between them
    common_[0x13] = 0x01;  // high speed
    common_[0x0A] = kCis >> 8;
    blocks_.fill(0);
    selected_ = awake_ = false;
    functions_reset();
    line();
}

void RadioCard::line() {
    bool level = false;
    for (unsigned f = 1; f < kFunctions; f++)
        level |= (common_[kInterrupts] & 1) && (common_[kInterrupts] >> f & 1) && asks(f);
    if (level != level_) {
        level_ = level;
        if (on_interrupt)
            on_interrupt(level);
    }
}

std::uint8_t RadioCard::describe(unsigned function, std::uint32_t at) const { return cis(function)[at]; }

std::uint8_t RadioCard::read(unsigned function, std::uint32_t at) {
    if (function)
        return read_register(function, at);
    if (at >= kCis && at < kCis + kFunctions * kCisSize)
        return describe((at - kCis) / kCisSize, (at - kCis) % kCisSize);
    if (at >= kOfEach && at < kOfEach * kFunctions) {
        const unsigned f = at / kOfEach;
        const std::uint32_t there = kCis + f * kCisSize;
        switch (at % kOfEach) {
        case 0x09:
        case 0x0A:
        case 0x0B: return part(there, at % kOfEach - 0x09);
        case kBlock:
        case kBlock + 1: return part(blocks_[f], at % 2);
        default: return 0;
        }
    }
    switch (at) {
    case kReady: return common_[kEnable];
    case kPending: {
        std::uint8_t out = 0;
        for (unsigned f = 1; f < kFunctions; f++)
            out |= static_cast<std::uint8_t>((asks(f) ? 1 : 0) << f);
        return out;
    }
    case kBlock:
    case kBlock + 1: return part(blocks_[0], at % 2);
    default: return at < common_.size() ? common_[at] : 0;
    }
}

void RadioCard::write(unsigned function, std::uint32_t at, std::uint8_t value) {
    if (function) {
        write_register(function, at, value);
    } else if (at == kAbort && (value & 8)) {
        reset();
    } else if (at < kOfEach * kFunctions && at % kOfEach / 2 == kBlock / 2) {
        set_part(blocks_[at / kOfEach], at % 2, value);
    } else if (at < common_.size()) {
        common_[at] = value;
    }
}

std::size_t RadioCard::size_of(std::uint32_t argument) const {
    const unsigned count = argument & 0x1FF;
    if (!(argument >> 27 & 1))
        return count ? count : 512;
    return std::size_t{count} * blocks_[argument >> 28 & 3];
}

void RadioCard::set_power(bool on) {
    note([&] { return on ? "power on" : "power off"; });
    powered_ = on;
    reset();  // the program goes with it
}

bool RadioCard::command(unsigned index, std::uint32_t argument, Reply& reply) {
    reply = {};
    if (!powered_)
        return false;
    switch (index) {
    case 0:
        selected_ = false;
        note([] { return "CMD0"; });
        return true;
    case 5:
        awake_ = true;
        reply.kind = Kind::R3;
        reply.word = 0x8000'0000 | (kFunctions - 1) << 28 | 0xFF'8000;
        note([&] { return "CMD5 " + hex_number(argument); });
        return true;
    case 3:
        // Not before it has been asked for its voltage: the kernel takes an answer to mean that it need not begin anew.
        if (!awake_) {
            note([] { return "CMD3: no answer"; });
            return false;
        }
        reply.kind = Kind::R1;
        reply.word = 0x0001'0000;
        note([] { return "CMD3"; });
        return true;
    case 7:
        selected_ = argument >> 16 == 1;
        note([&] { return "CMD7 " + hex_number(argument); });
        if (!selected_)
            return false;
        reply.kind = Kind::R1b;
        reply.word = 0x1E00;
        return true;
    case 52: {
        const unsigned function = argument >> 28 & 7;
        const std::uint32_t at = argument >> 9 & 0x1'FFFF;
        if (function >= kFunctions)
            return false;
        auto value = static_cast<std::uint8_t>(argument);
        const bool writes = argument >> 31;
        if (writes)
            write(function, at, value);
        if (!writes || (argument >> 27 & 1))
            value = read(function, at);
        line();
        note([&] { return std::format("{} {}:{:05x} {:02x}", writes ? "W" : "R", function, at, value); });
        reply.kind = Kind::R1;
        reply.word = 0x1000u | value;
        return true;
    }
    case 53: {
        const unsigned function = argument >> 28 & 7;
        const std::uint32_t at = argument >> 9 & 0x1'FFFF;
        if (function >= kFunctions)
            return false;
        const std::size_t size = size_of(argument);
        note([&] {
            return std::format("{} many {}:{:05x} {} bytes{}", argument >> 31 ? "W" : "R", function, at, size,
                               argument >> 27 & 1 ? " in blocks" : "");
        });
        reply.kind = Kind::R1;
        reply.word = 0x2000;
        if (argument >> 31) {
            reply.wants = size;
            writes_ = argument;
        } else if (at >= kPort) {
            reply.data = read_port(function, at, size);
        } else {
            reply.data.resize(size);
            for (std::size_t n = 0; n < size; n++)  // also when told to stay at one address
                reply.data[n] = read(function, at + static_cast<std::uint32_t>(n));
        }
        line();
        return true;
    }
    default:
        note([&] { return "CMD" + std::to_string(index) + " " + hex_number(argument) + ": no answer"; });
        return false;
    }
}

void RadioCard::take(ByteSpan data) {
    const unsigned function = writes_ >> 28 & 7;
    const std::uint32_t at = writes_ >> 9 & 0x1'FFFF;
    if (at >= kPort) {
        write_port(function, at, data);
    } else {
        for (std::size_t n = 0; n < data.size(); n++)
            write(function, at + static_cast<std::uint32_t>(n), data[n]);
    }
    line();
}

}  // namespace vitaemu
