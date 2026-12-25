#include "hw/soc/msif_lines.h"

#include <optional>

namespace vitaemu {
namespace {

constexpr std::uint8_t kBs = 1 << SlotAdapter::kBusState;

std::uint16_t checksum(std::uint16_t sum, std::uint8_t byte) {
    unsigned r = sum ^ byte << 8;
    for (unsigned i = 0; i < 8; i++)
        r = r << 1 ^ (r & 0x8000 ? 0x8005 : 0);
    return static_cast<std::uint16_t>(r);
}

}  // namespace

PacketResult pass(SlotAdapter& adapter, const PacketOnLines& packet, Picoseconds start, Picoseconds period) {
    PacketResult result;
    bool bs = true;  // the state's line, up as a packet begins
    const std::uint8_t lines = packet.width == 4 ? 0xF : 1;
    // A clock with these data, or with the lines let go: what is on them then.
    const auto clock = [&](std::optional<unsigned> data) {
        const Pins pins{static_cast<std::uint8_t>(kBs | (data ? lines : 0)), static_cast<std::uint8_t>((bs ? kBs : 0) | (data ? *data & lines : 0))};
        return adapter.clock(pins, start + result.clocks++ * period) & lines;
    };
    const auto idle = [&](unsigned clocks) {
        while (clocks--)
            clock(std::nullopt);
    };
    // The highest bits first. The last clock of a state on one line comes after BS has changed.
    const auto out = [&](unsigned value, unsigned bits) {
        while (bits) {
            bits -= packet.width;
            clock(value >> bits);
        }
    };
    const auto in = [&](unsigned bits) {
        unsigned value = 0;
        for (; bits; bits -= packet.width)
            value = value << packet.width | clock(std::nullopt);
        return value;
    };
    const auto ready = [&] {
        unsigned changes = 0;
        for (unsigned n = 0, last = clock(std::nullopt) & 1; n < packet.patience; n++) {
            const unsigned now = clock(std::nullopt) & 1;
            changes = now != last ? changes + 1 : 0;
            last = now;
            if (changes == kReadyChanges)
                return true;
        }
        return false;
    };
    const unsigned code = packet.kind << 4 | (~packet.kind & 0xF);
    const bool wide = packet.width == 4;

    if (wide) {
        idle(2 + 1);  // BS goes ahead of the data by two clocks here, and the lines turn round
        clock(0);
        out(code, 8);
        bs = false;
        clock(0);
        packet.to_card ? void(clock(0)) : idle(1);
    } else {
        clock(0);
        out(code >> 1, 7);
        bs = false;
        out(code & 1, 1);
    }
    std::uint16_t sum = 0;
    if (packet.to_card) {
        for (const std::uint8_t byte : packet.data) {
            out(byte, 8);
            sum = checksum(sum, byte);
        }
        if (wide) {
            out(sum, 16);
            bs = true;
            clock(0);
            idle(1);
        } else {
            out(sum >> 1, 15);
            bs = true;
            out(sum & 1, 1);
        }
        idle(wide ? 2 : 1);
        result.ready = result.sound = ready();
        bs = false;
        idle(wide ? 2 : 1);
        return result;
    }
    idle(wide ? 2 : 1);
    result.ready = ready();
    if (!result.ready) {
        idle(1);
        return result;
    }
    bs = true;
    idle(wide ? 2 : 1);
    for (std::uint8_t& byte : packet.data) {
        byte = static_cast<std::uint8_t>(in(8));
        sum = checksum(sum, byte);
    }
    result.sound = in(8) == static_cast<unsigned>(sum >> 8);
    bs = false;
    result.sound = in(8) == static_cast<unsigned>(sum & 0xFF) && result.sound;
    return result;
}

}  // namespace vitaemu
