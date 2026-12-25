#include "hw/board/slot_adapter.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace vitaemu {
namespace {

constexpr const char* kSlot[] = {"DATA0", "DATA1", "DATA2", "DATA3", "BS"};
constexpr const char* kCard[] = {"DAT0", "DAT1", "DAT2", "DAT3", "CMD"};

std::optional<unsigned> among(const char* const (&names)[5], const std::string& name) {
    const auto at = std::find(std::begin(names), std::end(names), name);
    return at == std::end(names) ? std::nullopt : std::optional<unsigned>(static_cast<unsigned>(at - std::begin(names)));
}

}  // namespace

SlotAdapter::SlotAdapter(std::shared_ptr<BlockDevice> storage, Diagnostics& diag, std::string_view wiring) : card(std::move(storage), diag) {
    const auto wrong = [](const std::string& word, const char* why) { throw std::invalid_argument("the adapter's wiring, at \"" + word + "\": " + why); };
    for (std::size_t at = 0; at < wiring.size();) {
        const std::size_t from = wiring.find_first_not_of(" ,", at);
        if (from == std::string_view::npos)
            break;
        at = std::min(wiring.find_first_of(" ,", from), wiring.size());
        std::string word(wiring.substr(from, at - from));
        std::transform(word.begin(), word.end(), word.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        const std::size_t middle = word.find_first_of("=~");
        if (middle == std::string::npos)
            wrong(word, "a wire is CMD=DATA1, a diode DATA0~CMD");
        const std::string first = word.substr(0, middle), second = word.substr(middle + 1);
        const auto pin = among(kCard, first), line = among(kSlot, second);
        if (word[middle] == '=') {
            if (!pin)
                wrong(word, "a wire begins at the card's CMD, DAT0, DAT1, DAT2 or DAT3");
            if (!line && second != "GND" && second != "VCC")
                wrong(word, "a wire ends at the slot's BS, DATA0, DATA1, DATA2 or DATA3, or at GND or VCC");
            const auto contact = static_cast<std::uint8_t>(1 << *pin);
            if (!(open_ & contact))
                wrong(word, "this contact of the card has a wire already");
            open_ &= static_cast<std::uint8_t>(~contact);
            if (line) {
                contacts_[*line] |= contact;
                up_ |= static_cast<std::uint8_t>(1 << *line);
            }
            for (unsigned lines = 0; lines < card_.size(); lines++)
                if (line ? lines >> *line & 1 : second == "VCC")
                    card_[lines] |= contact;
        } else {
            const auto pulled = among(kSlot, first), by = among(kCard, second);
            if (!pulled || (!by && !line))
                wrong(word, "a diode goes from a line of the slot to a contact of the card or another line of the slot");
            diodes_.push_back({*pulled, by.has_value(), by ? *by : *line});
            up_ |= static_cast<std::uint8_t>(1 << *pulled);
        }
    }
}

// Whoever drives a line of the slot wins over the card, which has resistors in its wires; the
// card wins over a diode, and that over the resistors that pull up. What goes nowhere the slot's
// own resistors pull down (docs/STANDINS.md, 380).
SlotAdapter::Levels SlotAdapter::resolve(Pins slot) const {
    const Pins out = card.pins();
    const unsigned low = out.driven & ~out.high;
    unsigned held = slot.driven, lines = (slot.driven & slot.high) | (~slot.driven & up_);
    if (out.driven)
        for (unsigned s = 0; s < kLines; s++) {
            if (slot.driven >> s & 1)
                continue;
            if (contacts_[s] & out.driven)
                held |= 1u << s;
            if (contacts_[s] & low)
                lines &= ~(1u << s);
        }
    unsigned contacts = card_[lines] | (open_ & ~low);
    for (const Diode& d : diodes_)
        if (!(held >> d.pulled & 1) && !((d.by_card ? contacts : lines) >> d.by & 1)) {
            lines &= ~(1u << d.pulled);
            contacts = card_[lines] | (open_ & ~low);
        }
    return {static_cast<std::uint8_t>(lines), static_cast<std::uint8_t>(contacts)};
}

std::uint8_t SlotAdapter::clock(Pins slot, Picoseconds now) {
    const Levels l = resolve(slot);
    card.clock(l.card, now);
    return l.slot;
}

std::string SlotAdapter::report() {
    const SdCard::Heard was = std::exchange(told_, card.heard());
    if (told_.clocks == was.clocks)
        return {};
    const auto n = [](std::uint64_t now, std::uint64_t before) { return std::to_string(now - before); };
    return "in " + n(told_.clocks, was.clocks) + " clocks the card saw " + n(told_.commands, was.commands) + " commands and " + n(told_.spoilt, was.spoilt) +
           " spoilt ones, and answered " + n(told_.answers, was.answers) + "; sectors: " + n(told_.sectors_read, was.sectors_read) + " read, " +
           n(told_.sectors_written, was.sectors_written) + " written";
}

}  // namespace vitaemu
