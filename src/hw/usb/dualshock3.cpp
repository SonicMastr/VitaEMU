#include "hw/usb/dualshock3.h"

#include <algorithm>
#include <format>
#include <string>
#include <utility>

namespace vitaemu {

namespace {

constexpr std::size_t kPacket = 64;
constexpr unsigned kEvery = 8;  // frames between two reports while nothing changes

const Bytes kDevice = {18, 1, 0x00, 0x02, 0, 0, 0, kPacket, 0x4C, 0x05, 0x68, 0x02, 0x00, 0x01, 1, 2, 0, 1};
const Bytes kHid = {9, 0x21, 0x11, 0x01, 0, 1, 0x22, 148, 0};
const Bytes kConfiguration = {9, 2,    41,   0,    1,  1, 0,    0x80, 250,  // 500 mA from the bus
                              9, 4,    0,    0,    2,  3, 0,    0,    0,    // HID
                              9, 0x21, 0x11, 0x01, 0,  1, 0x22, 148,  0,    // kHid
                              7, 5,    0x02, 3,    64, 0, 1,                // interrupt OUT
                              7, 5,    0x81, 3,    64, 0, 1};               // interrupt IN
const Bytes kReports = {
    0x05, 0x01, 0x09, 0x04, 0xA1, 0x01, 0xA1, 0x02, 0x85, 0x01, 0x75, 0x08, 0x95, 0x01, 0x15, 0x00, 0x26, 0xFF, 0x00,
    0x81, 0x03, 0x75, 0x01, 0x95, 0x13, 0x15, 0x00, 0x25, 0x01, 0x35, 0x00, 0x45, 0x01, 0x05, 0x09, 0x19, 0x01, 0x29,
    0x13, 0x81, 0x02, 0x75, 0x01, 0x95, 0x0D, 0x06, 0x00, 0xFF, 0x81, 0x03, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x05, 0x01,
    0x09, 0x01, 0xA1, 0x00, 0x75, 0x08, 0x95, 0x04, 0x35, 0x00, 0x46, 0xFF, 0x00, 0x09, 0x30, 0x09, 0x31, 0x09, 0x32,
    0x09, 0x35, 0x81, 0x02, 0xC0, 0x05, 0x01, 0x75, 0x08, 0x95, 0x27, 0x09, 0x01, 0x81, 0x02, 0x75, 0x08, 0x95, 0x30,
    0x09, 0x01, 0x91, 0x02, 0x75, 0x08, 0x95, 0x30, 0x09, 0x01, 0xB1, 0x02, 0xC0, 0xA1, 0x02, 0x85, 0x02, 0x75, 0x08,
    0x95, 0x30, 0x09, 0x01, 0xB1, 0x02, 0xC0, 0xA1, 0x02, 0x85, 0xEE, 0x75, 0x08, 0x95, 0x30, 0x09, 0x01, 0xB1, 0x02,
    0xC0, 0xA1, 0x02, 0x85, 0xEF, 0x75, 0x08, 0x95, 0x30, 0x09, 0x01, 0xB1, 0x02, 0xC0, 0xC0};

// Its own Bluetooth address: nobody's, by the bit for addresses that no maker gave out.
constexpr std::array<std::uint8_t, 6> kAddress = {0x02, 0x56, 0x45, 0x00, 0x00, 0x03};

// Where a button is in the report, its bit, and where the force on it is; 0: it has none.
constexpr struct {
    std::uint32_t button;
    std::uint8_t at, bit, force;
} kButtons[] = {{button::select, 2, 0x01, 0},    {button::l3, 2, 0x02, 0},      {button::r3, 2, 0x04, 0},
                {button::start, 2, 0x08, 0},     {button::up, 2, 0x10, 14},     {button::right, 2, 0x20, 15},
                {button::down, 2, 0x40, 16},     {button::left, 2, 0x80, 17},   {button::l2, 3, 0x01, 18},
                {button::r2, 3, 0x02, 19},       {button::l, 3, 0x04, 20},      {button::r, 3, 0x08, 21},
                {button::triangle, 3, 0x10, 22}, {button::circle, 3, 0x20, 23}, {button::cross, 3, 0x40, 24},
                {button::square, 3, 0x80, 25},   {button::ps, 4, 0x01, 0}};

}  // namespace

void DualShock3::set_controls(const Controls& controls) {
    std::uint32_t held = 0;
    for (const auto& b : kButtons)
        held |= controls.buttons & b.button;
    if (held == buttons_ && controls.sticks == sticks_)
        return;
    buttons_ = held;
    sticks_ = controls.sticks;
    if (reports_) {
        due_ = true;
        if (on_change)
            on_change();
    }
}

void DualShock3::begin_bus_reset() {
    configuration_ = 0;
    reports_ = due_ = false;
    stage_ = Stage::None;
}

void DualShock3::start_of_frame(unsigned /*number*/) {
    if (++frames_ % kEvery == 0)
        due_ = true;
}

Bytes DualShock3::report() const {
    Bytes r(49, 0);
    r[0] = 1;
    for (const auto& b : kButtons) {
        if (buttons_ & b.button) {
            r[b.at] |= b.bit;
            if (b.force)
                r[b.force] = 0xFF;
        }
    }
    std::ranges::copy(sticks_, r.begin() + 6);
    r[29] = 0x03;  // the cable is in
    r[30] = 0x05;  // the battery is full
    r[31] = 0x10;  // it talks over the cable
    // At rest on a table: left and forward 0, down 1 g, not turning. 10 bits, the high byte first.
    constexpr std::array<std::uint8_t, 8> kRest = {0x02, 0x00, 0x02, 0x00, 0x01, 0x8F, 0x02, 0x00};
    std::ranges::copy(kRest, r.begin() + 41);
    return r;
}

Bytes DualShock3::feature(unsigned number) const {
    switch (number) {
    // docs/STANDINS.md, 411: 0xEF, 0xF7 and 0xF8 are no real one's.
    case 0x01:
        return {0x00, 0x01, 0x04, 0x00, 0x07, 0x0C, 0x01, 0x02, 0x18, 0x18, 0x18, 0x18, 0x09, 0x0A, 0x10, 0x11,
                0x12, 0x13, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x02, 0x02, 0x02, 0x02, 0x00, 0x00, 0x00, 0x04,
                0x04, 0x04, 0x04, 0x00, 0x00, 0x04, 0x00, 0x01, 0x02, 0x07, 0x00, 0x17, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    case 0xF2: {
        Bytes r = {0xF2, 0xFF, 0xFF, 0x00};
        r.insert(r.end(), kAddress.begin(), kAddress.end());
        r.insert(r.end(), {0x00, 0x03, 0x50, 0x81, 0xD8, 0x01, 0x8A, 0x13});
        return r;
    }
    case 0xEF: {  // one page of two with what its motion sensors were measured to give: nothing here
        Bytes r = {0x00, 0xEF, 0x04, 0x00, 0x08, 0x03, 0x01, page_};
        r.resize(49);
        return r;
    }
    case 0xF7: return {0x02, 0x01, 0xF8, 0x02, 0xE2, 0x01, 0x05, 0xFF, 0x04, 0x10, 0x00, 0x03, 0x00};
    case 0xF8: return {1, 0, 0, 0};
    case 0xF5: {
        Bytes r = {0x01, 0x00};
        r.insert(r.end(), host_.begin(), host_.end());
        return r;
    }
    default: return {};
    }
}

bool DualShock3::take_report(unsigned type, unsigned number, ByteSpan data) {
    if (type == 3 && number == 0xF4 && data.size() >= 2 && data[0] == 0x42) {
        reports_ = data[1] == 0x02 || data[1] == 0x03 || data[1] == 0x0C;
        due_ = reports_;
        return true;
    }
    if (type == 3 && number == 0xF5 && data.size() == 8) {
        std::copy_n(data.begin() + 2, host_.size(), host_.begin());
        return true;
    }
    if (type == 3 && number == 0xEF) {
        page_ = data.size() > 6 ? data[6] : 0;
        return true;
    }
    return type == 2 && number == 0x01;  // its lamps and motors, which nobody sees
}

UsbLink::Answer DualShock3::refuse(const std::string& why) {
    diag_.stop("usb", "controller: " + why);
    stage_ = Stage::None;
    return Answer::Stall;
}

UsbLink::Answer DualShock3::setup(std::span<const std::uint8_t, 8> p) {
    const unsigned type = p[0];
    const unsigned request = p[1];
    const unsigned value = p[2] | p[3] << 8;
    const unsigned index = p[4] | p[5] << 8;
    const unsigned length = p[6] | p[7] << 8;
    const auto reply = [&](Bytes data) {
        data.resize(std::min<std::size_t>(data.size(), length));
        data_ = std::move(data);
        stage_ = Stage::Reply;
        return Answer::Ack;
    };
    const auto done = [&] {
        stage_ = Stage::Done;
        return Answer::Ack;
    };
    stage_ = Stage::None;
    if (type == 0x80 && request == 6) {
        switch (value) {
        case 0x100: return reply(kDevice);
        case 0x200: return reply(kConfiguration);
        case 0x300: return reply({4, 3, 0x09, 0x04});  // English
        case 0x301: return reply({10, 3, 'S', 0, 'o', 0, 'n', 0, 'y', 0});
        case 0x302: {
            Bytes text = {0, 3};
            for (const char c : std::string("PLAYSTATION(R)3 Controller")) {
                text.push_back(static_cast<std::uint8_t>(c));
                text.push_back(0);
            }
            text[0] = static_cast<std::uint8_t>(text.size());
            return reply(text);
        }
        default: return Answer::Stall;
        }
    }
    if (type == 0x81 && request == 6 && value == 0x2200)
        return reply(kReports);
    if (type == 0x81 && request == 6 && value == 0x2100)
        return reply(kHid);
    if (type == 0x80 && request == 0)
        return reply({0, 0});
    if (type == 0x80 && request == 8)
        return reply({static_cast<std::uint8_t>(configuration_)});
    if (type == 0x00 && request == 5 && value < 128)
        return done();  // whoever it is plugged into keeps the address
    if (type == 0x00 && request == 9 && value <= 1) {
        configuration_ = value;
        return done();
    }
    if (type == 0x21 && (request == 0x0A || request == 0x0B))  // SET_IDLE, SET_PROTOCOL
        return done();
    if (type == 0xA1 && request == 1 && value == 0x101)
        return reply(report());
    if (type == 0xA1 && request == 1 && value >> 8 == 3) {
        if (Bytes data = feature(value & 0xFF); !data.empty())
            return reply(std::move(data));
    }
    if (type == 0x21 && request == 9 && length) {
        data_.clear();
        expected_ = length;
        report_type_ = value >> 8;
        report_number_ = value & 0xFF;
        stage_ = Stage::Taking;
        return Answer::Ack;
    }
    return refuse(std::format("request 0x{:02X} 0x{:02X}, value 0x{:X}, index 0x{:X}", type, request, value, index));
}

UsbLink::Answer DualShock3::in(unsigned endpoint, Bytes& packet) {
    packet.clear();
    if (endpoint == 0) {
        if (stage_ == Stage::Reply) {
            const std::size_t size = std::min(data_.size(), kPacket);
            packet.assign(data_.begin(), data_.begin() + static_cast<std::ptrdiff_t>(size));
            data_.erase(data_.begin(), data_.begin() + static_cast<std::ptrdiff_t>(size));
            return Answer::Ack;
        }
        return std::exchange(stage_, Stage::None) == Stage::Done ? Answer::Ack : Answer::Stall;
    }
    if (endpoint != 1 || !configuration_)
        return refuse("IN on endpoint " + std::to_string(endpoint));
    if (!std::exchange(due_, false))
        return Answer::Nak;
    packet = report();
    return Answer::Ack;
}

UsbLink::Answer DualShock3::out(unsigned endpoint, ByteSpan packet) {
    if (endpoint == 0 && packet.empty() && stage_ == Stage::Reply) {
        stage_ = Stage::None;
        return Answer::Ack;
    }
    if (endpoint == 0 && stage_ == Stage::Taking) {
        data_.insert(data_.end(), packet.begin(), packet.end());
        if (data_.size() < expected_)
            return Answer::Ack;
        if (!take_report(report_type_, report_number_, data_))
            return refuse(std::format("report {} 0x{:02X} of {} bytes", report_type_, report_number_, data_.size()));
        stage_ = Stage::Done;
        return Answer::Ack;
    }
    if (endpoint == 2 && configuration_ && !packet.empty())
        return take_report(2, packet[0], packet.subspan(1)) ? Answer::Ack : refuse("an unknown report");
    return refuse("OUT of " + std::to_string(packet.size()) + " bytes on endpoint " + std::to_string(endpoint));
}

}  // namespace vitaemu
