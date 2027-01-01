// The DualShock 3 in a PS TV's USB socket, asked as the firmware's driver asks it.
#include <array>
#include <memory>
#include <vector>

#include "hw/usb/dualshock3.h"
#include "machine/vita_machine.h"
#include "test_util.h"

namespace vitaemu {

namespace {

using Answer = UsbLink::Answer;

struct Rig {
    Diagnostics diag;
    DualShock3 pad{diag};
    unsigned news = 0;
    Rig() {
        pad.on_change = [this] { news++; };
        pad.begin_bus_reset();
        pad.end_bus_reset();
    }
    Answer ask(std::uint8_t type, std::uint8_t request, unsigned value, unsigned length) {
        const std::array<std::uint8_t, 8> p = {
            type, request, static_cast<std::uint8_t>(value),  static_cast<std::uint8_t>(value >> 8),
            0,    0,       static_cast<std::uint8_t>(length), static_cast<std::uint8_t>(length >> 8)};
        return pad.setup(p);
    }
    Bytes get(std::uint8_t type, std::uint8_t request, unsigned value, unsigned length) {
        CHECK(ask(type, request, value, length) == Answer::Ack);
        Bytes all;
        Bytes packet;
        do {
            CHECK(pad.in(0, packet) == Answer::Ack && packet.size() <= 64);
            all.insert(all.end(), packet.begin(), packet.end());
        } while (packet.size() == 64 && all.size() < length);
        CHECK(pad.out(0, {}) == Answer::Ack);
        return all;
    }
    void put(unsigned value, const Bytes& data) {
        CHECK(ask(0x21, 9, value, static_cast<unsigned>(data.size())) == Answer::Ack);
        CHECK(pad.out(0, data) == Answer::Ack);
        nothing();
    }
    void nothing() {
        Bytes packet;
        CHECK(pad.in(0, packet) == Answer::Ack && packet.empty());
    }
    void start() {
        CHECK(ask(0, 9, 1, 0) == Answer::Ack);
        nothing();
        put(0x3F4, {0x42, 0x0C, 0, 0});
    }
    Bytes report() {
        Bytes packet;
        CHECK(pad.in(1, packet) == Answer::Ack);
        return packet;
    }
    bool silent() {
        Bytes packet;
        return pad.in(1, packet) == Answer::Nak;
    }
};

TEST(dualshock3_descriptors) {
    Rig t;
    const Bytes device = t.get(0x80, 6, 0x100, 18);
    CHECK(device.size() == 18 && device[8] == 0x4C && device[9] == 0x05 && device[10] == 0x68 && device[11] == 0x02);
    CHECK(t.get(0x80, 6, 0x200, 4).size() == 4);
    const Bytes all = t.get(0x80, 6, 0x200, 255);
    CHECK(all.size() == 41 && all[2] == 41);
    std::size_t at = 0;
    while (at < all.size())
        at += all[at];
    CHECK(at == all.size());
    CHECK(t.get(0x81, 6, 0x2200, 255).size() ==
          static_cast<std::size_t>(all[25] | all[26] << 8));  // in several packets
    CHECK(t.pad.speed() == UsbLink::Speed::Full && !t.diag.stopped());
}

TEST(dualshock3_reports) {
    Rig t;
    CHECK(t.ask(0, 9, 1, 0) == Answer::Ack);
    t.nothing();
    Controls c;
    c.buttons = button::cross;
    t.pad.set_controls(c);
    CHECK(t.silent() && !t.pad.wants_frames() && t.news == 0);  // not yet told to
    t.put(0x3F4, {0x42, 0x0C, 0, 0});
    CHECK(t.pad.wants_frames());
    Bytes r = t.report();
    CHECK(r.size() == 49 && r[0] == 1 && r[2] == 0 && r[3] == 0x40 && r[24] == 0xFF && r[6] == 0x80);
    CHECK(t.silent());
    c.buttons = button::ps | button::l2 | button::r3 | button::up;
    c.sticks = {0, 1, 2, 255};
    t.pad.set_controls(c);
    CHECK(t.news == 1);
    r = t.report();
    CHECK(r[2] == 0x14 && r[3] == 0x01 && r[4] == 0x01 && r[14] == 0xFF && r[18] == 0xFF && r[24] == 0);
    CHECK(r[6] == 0 && r[7] == 1 && r[8] == 2 && r[9] == 255);
    c.buttons |= button::power;  // the console's
    t.pad.set_controls(c);
    CHECK(t.news == 1 && t.silent());
    // At rest it says the same from time to time.
    for (unsigned n = 0; n < 8; n++)
        t.pad.start_of_frame(n);
    CHECK(t.report() == r && t.silent());
    t.pad.begin_bus_reset();
    CHECK(!t.pad.wants_frames() && !t.diag.stopped());
}

TEST(dualshock3_features) {
    Rig t;
    t.start();
    CHECK(t.get(0xA1, 1, 0x3F2, 18).size() == 18 && t.get(0xA1, 1, 0x301, 50).size() == 50);
    CHECK(t.get(0xA1, 1, 0x3F8, 4).size() == 4 && t.get(0xA1, 1, 0x3F7, 12).size() == 12);
    t.put(0x3F5, {1, 0, 10, 11, 12, 13, 14, 15});  // whom to call by Bluetooth
    CHECK(t.get(0xA1, 1, 0x3F5, 8) == (Bytes{1, 0, 10, 11, 12, 13, 14, 15}));
    t.put(0x201, Bytes(48, 0));  // lamps and motors
    CHECK(!t.diag.stopped());
    CHECK(t.ask(0xA1, 1, 0x3A0, 8) == Answer::Stall && t.diag.stopped());
    // Two pages about its motion sensors; a PS TV asks for them once its Bluetooth is there
    for (const std::uint8_t page : Bytes{0xA0, 0xB0}) {
        Bytes which(48);
        which[4] = 3;
        which[5] = 1;
        which[6] = page;
        t.put(0x3EF, which);
        const Bytes r = t.get(0xA1, 1, 0x3EF, 48);
        CHECK(r.size() == 48 && r[1] == 0xEF && r[7] == page);
    }
}

// It is at port 0, and the companion's as it is no high speed device.
TEST(dualshock3_in_the_machine) {
    constexpr Addr kPort = 0xE40E0000;
    VitaMachine m(MachineOptions{.dram_bytes = 0x100000});
    m.attach_controller();
    CHECK(throws<std::logic_error>([&] { m.attach_controller(); }));
    const auto put = [&](Addr at, std::uint32_t value) { CHECK(m.arm_bus.write(at, 4, value)); };
    std::uint32_t v = 0;
    put(armmap::pervasive + 0x1090, 0);  // out of reset
    put(kPort + 0x10, 1);
    put(kPort + 0x50, 1);
    put(kPort + 0x54, 0x1000);
    CHECK(m.arm_bus.read(kPort + 0x54, 4, v) && (v & 3) == 3);
    put(kPort + 0x54, 0x3000);
    put(kPort + 0x254, 0x100);
    put(kPort + 0x254, 0x10);
    m.scheduler.advance(10'000'000'000);
    CHECK(m.arm_bus.read(kPort + 0x254, 4, v) && (v & 0x303) == 0x103);
}

}  // namespace
}  // namespace vitaemu
