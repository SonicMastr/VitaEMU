#include "machine/input_script.h"

#include <algorithm>
#include <functional>
#include <sstream>
#include <stdexcept>

namespace vitaemu {
namespace {

constexpr Picoseconds kMillisecond = 1'000'000'000, kShort = 100 * kMillisecond;
constexpr unsigned kEach = 10;  // milliseconds, between the steps of a slow movement

constexpr struct {
    const char* name;
    std::uint32_t value;
} kButtons[] = {{"select", button::select},     {"start", button::start},   {"up", button::up},
                {"right", button::right},       {"down", button::down},     {"left", button::left},
                {"l", button::l},               {"r", button::r},           {"triangle", button::triangle},
                {"circle", button::circle},     {"cross", button::cross},   {"square", button::square},
                {"ps", button::ps},             {"power", button::power},   {"volume_up", button::volume_up},
                {"volume_down", button::volume_down}};

struct Change {
    Picoseconds at;
    std::function<void(Controls&)> make;
};

unsigned number(std::istringstream& in, unsigned limit) {
    std::string word;
    in >> word;
    if (word.empty() || word.size() > 9 || word.find_first_not_of("0123456789") != std::string::npos || std::stoul(word) > limit)
        throw std::invalid_argument("a number from 0 to " + std::to_string(limit) + " is missing");
    return static_cast<unsigned>(std::stoul(word));
}

// Whole degrees from -limit to limit, in the tenths the controls count in.
std::int16_t degrees(std::istringstream& in, int limit) {
    std::string word;
    in >> word;
    const bool minus = !word.empty() && word[0] == '-';
    const std::string digits = word.substr(minus ? 1 : 0);
    if (digits.empty() || digits.size() > 3 || digits.find_first_not_of("0123456789") != std::string::npos || std::stoi(digits) > limit)
        throw std::invalid_argument("degrees from -" + std::to_string(limit) + " to " + std::to_string(limit) + " are missing");
    return static_cast<std::int16_t>((minus ? -10 : 10) * std::stoi(digits));
}

// `in 3000`, for a movement that takes so many milliseconds; 0 without it: as fast as the console turns.
unsigned duration(std::istringstream& in) {
    std::string word;
    if (!(in >> word))
        return 0;
    if (word != "in")
        throw std::invalid_argument("\"" + word + "\" is too much");
    const unsigned time = number(in, 600'000);
    if (time < kEach)
        throw std::invalid_argument("a movement takes at least " + std::to_string(kEach) + " milliseconds");
    return time;
}

// Half a turn either way, in tenths.
int half_turn(int angle) { return (angle % 3600 + 5400) % 3600 - 1800; }

// In steps, each its share of what is left at that moment.
void move(std::vector<Change>& out, Picoseconds at, unsigned time, const std::function<void(Controls::Motion&, int left)>& step) {
    const int steps = std::max(static_cast<int>(time / kEach), 1);
    for (int n = 1; n <= steps; n++)
        out.push_back({time ? at + n * (time * kMillisecond / steps) : at, [step, left = steps - n + 1](Controls& c) { step(c.motion, left); }});
}

std::uint32_t button_named(std::istringstream& in) {
    std::string word;
    in >> word;
    for (const auto& b : kButtons)
        if (word == b.name)
            return b.value;
    throw std::invalid_argument("no button is called \"" + word + "\"");
}

// `back` and `finger 2`, in either order: which finger it is. Without them the first on the front.
struct Which {
    bool back = false;
    unsigned n = 0;
    Controls::Finger& of(Controls& c) const { return back ? c.back[n] : c.front[n]; }
};
Which which_finger(std::istringstream& in) {
    Which w;
    bool numbered = false;
    for (std::string word; in >> word;) {
        if (word == "back" && !w.back) {
            w.back = true;
        } else if (word == "finger" && !numbered) {
            w.n = number(in, static_cast<unsigned>(Controls{}.front.size())) - 1;  // 0 is refused below
            numbered = true;
        } else {
            throw std::invalid_argument("\"" + word + "\" is too much");
        }
    }
    if (const std::size_t most = w.back ? Controls{}.back.size() : Controls{}.front.size(); w.n >= most)
        throw std::invalid_argument("the fingers there are 1 to " + std::to_string(most));
    return w;
}

void parse_line(const std::string& line, std::vector<Change>& out) {
    std::istringstream in(line);
    in >> std::ws;
    if (in.eof())
        return;
    const Picoseconds at = number(in, 86'400'000) * kMillisecond;
    std::string what;
    in >> what;
    if (what == "press" || what == "release" || what == "push") {
        const std::uint32_t b = button_named(in);
        if (what != "release")
            out.push_back({at, [b](Controls& c) { c.buttons |= b; }});
        if (what != "press")
            out.push_back({what == "push" ? at + kShort : at, [b](Controls& c) { c.buttons &= ~b; }});
    } else if (what == "touch" || what == "tap") {
        const auto x = static_cast<std::uint16_t>(2 * number(in, 959)), y = static_cast<std::uint16_t>(2 * number(in, 543));
        const Which finger = which_finger(in);
        if (finger.back && (y < Controls::kBackTop || y > Controls::kBackBottom))
            throw std::invalid_argument("the pad on the back is behind lines " + std::to_string(Controls::kBackTop / 2) + " to " + std::to_string(Controls::kBackBottom / 2));
        out.push_back({at, [=](Controls& c) { finger.of(c) = {true, x, y}; }});
        if (what == "tap")
            out.push_back({at + kShort, [=](Controls& c) { finger.of(c).down = false; }});
    } else if (what == "lift") {
        out.push_back({at, [finger = which_finger(in)](Controls& c) { finger.of(c).down = false; }});
    } else if (what == "cable") {
        std::string where;
        in >> where;
        if (where != "in" && where != "out")
            throw std::invalid_argument("the cable goes in or out");
        out.push_back({at, [in = where == "in"](Controls& c) { c.usb_cable = in; }});
    } else if (what == "network") {
        std::string where;
        in >> where;
        if (where != "in" && where != "out")
            throw std::invalid_argument("the network's adapter goes in or out");
        out.push_back({at, [in = where == "in"](Controls& c) { c.network_adapter = in; }});
    } else if (what == "headphones" || what == "headset") {
        std::string where;
        in >> where;
        if (where != "in" && where != "out")
            throw std::invalid_argument("the " + what + " goes in or out");
        const Jack jack = where == "out" ? Jack::empty : what == "headset" ? Jack::headset : Jack::headphones;
        out.push_back({at, [jack](Controls& c) { c.jack = jack; }});
    } else if (what == "charger") {
        std::string where;
        in >> where;
        if (where != "in" && where != "out")
            throw std::invalid_argument("the charger goes in or out");
        out.push_back({at, [in = where == "in"](Controls& c) { c.charger = in; }});
    } else if (what == "battery") {
        const auto percent = static_cast<std::uint8_t>(number(in, 100));
        out.push_back({at, [percent](Controls& c) { c.battery.percent = percent, c.battery.turn++; }});
    } else if (what == "hdmi") {
        std::string where;
        in >> where;
        if (where != "in" && where != "out")
            throw std::invalid_argument("the HDMI cable goes in or out");
        out.push_back({at, [in = where == "in"](Controls& c) { c.hdmi_cable = in; }});
    } else if (what == "memory") {
        std::string stick, where;
        in >> stick >> where;
        if (stick != "stick" || (where != "in" && where != "out"))
            throw std::invalid_argument("the memory stick goes in or out");
        out.push_back({at, [in = where == "in"](Controls& c) { c.memory_stick = in; }});
    } else if (what == "sd") {  // in the same slot
        std::string card, where;
        in >> card >> where;
        if (card != "card" || (where != "in" && where != "out"))
            throw std::invalid_argument("the SD card goes in or out");
        out.push_back({at, [in = where == "in"](Controls& c) { c.memory_stick = in; }});
    } else if (what == "tilt") {
        const std::int16_t pitch = degrees(in, 90), roll = degrees(in, 180);
        move(out, at, duration(in), [pitch, roll](Controls::Motion& m, int left) {
            m.pitch = static_cast<std::int16_t>(m.pitch + (pitch - m.pitch) / left);
            m.roll = static_cast<std::int16_t>(m.roll + (roll - m.roll) / left);
        });
    } else if (what == "turn") {
        const std::int16_t yaw = degrees(in, 180);
        move(out, at, duration(in), [yaw](Controls::Motion& m, int left) {  // the short way
            m.yaw = left == 1 ? yaw : static_cast<std::int16_t>(half_turn(m.yaw + half_turn(yaw - m.yaw) / left));
        });
    } else if (what == "shake" || what == "still") {
        out.push_back({at, [on = what == "shake"](Controls& c) { c.motion.shake = on; }});
    } else if (what == "stick") {
        std::string side;
        in >> side;
        if (side != "left" && side != "right")
            throw std::invalid_argument("there is a left stick and a right one");
        const unsigned first = side == "right" ? 2 : 0;
        const auto x = static_cast<std::uint8_t>(number(in, 255)), y = static_cast<std::uint8_t>(number(in, 255));
        out.push_back({at, [first, x, y](Controls& c) { c.sticks[first] = x, c.sticks[first + 1] = y; }});
    } else {
        throw std::invalid_argument("\"" + what + "\" is not an action");
    }
    if (std::string rest; in >> rest)
        throw std::invalid_argument("\"" + rest + "\" is too much");
}

}  // namespace

std::vector<InputStep> parse_input_script(const std::string& text, const Controls& start) {
    std::vector<Change> changes;
    std::istringstream lines(text);
    std::string line;
    for (unsigned n = 1; std::getline(lines, line); n++) {
        try {
            parse_line(line.substr(0, std::min(line.find('#'), line.find('\r'))), changes);
        } catch (const std::invalid_argument& e) {
            throw std::invalid_argument("line " + std::to_string(n) + ": " + e.what());
        }
    }
    std::stable_sort(changes.begin(), changes.end(), [](const Change& a, const Change& b) { return a.at < b.at; });
    std::vector<InputStep> out;
    Controls now = start;
    for (const Change& change : changes) {
        change.make(now);
        if (!out.empty() && out.back().at == change.at)
            out.back().controls = now;
        else
            out.push_back({change.at, now});
    }
    return out;
}

}  // namespace vitaemu
