// HDMI: the transmitter, the monitor, the clock of its picture, and the whole way.
// docs/hardware/hdmi.md.
#include <memory>
#include <numeric>
#include <string>
#include <vector>

#include "hw/board/hdmi_monitor.h"
#include "hw/board/hdmi_transmitter.h"
#include "hw/display/dsi.h"
#include "hw/display/pixel_clock.h"
#include "machine/input_script.h"
#include "machine/plugs.h"
#include "machine/vita_machine.h"
#include "test_util.h"

using namespace vitaemu;

namespace {

constexpr Picoseconds kMs = 1'000'000'000;
constexpr unsigned kMain = 0x7A, kCec = 0x7C, kPackets = 0x70, kEdid = 0x7E;  // as the driver writes them

struct Rig {
    Diagnostics diag;
    Scheduler scheduler;
    I2c bus{1, diag};
    HdmiTransmitter chip{diag, scheduler};
    std::vector<bool> line;
    bool stream = false;

    Rig() {
        chip.attach(bus);
        chip.on_interrupt = [this](bool level) { line.push_back(level); };
        chip.stream = [this] { return stream; };
    }
    void w(unsigned map, unsigned at, const std::vector<unsigned>& bytes) {
        bus.write(0x10, 4, map >> 1);
        bus.write(0x00, 4, at);
        for (const unsigned b : bytes)
            bus.write(0x00, 4, b);
        bus.write(0x14, 4, static_cast<std::uint32_t>(bytes.size() + 1) << 8 | 0x02);
        bus.write(0x14, 4, 0x04);
    }
    void w(unsigned map, unsigned at, unsigned byte) { w(map, at, std::vector<unsigned>{byte}); }
    std::vector<unsigned> r(unsigned map, unsigned at, unsigned count) {
        bus.write(0x10, 4, map >> 1);
        bus.write(0x00, 4, at);
        bus.write(0x14, 4, 0x102);
        bus.write(0x14, 4, count << 8 | 0x13);
        std::vector<unsigned> out;
        for (unsigned i = 0; i < count; i++)
            out.push_back(bus.read(0x04, 4));
        return out;
    }
    unsigned r(unsigned map, unsigned at) { return r(map, at, 1)[0]; }
    void start() {  // as the driver does: the CEC map's address, the interrupts it wants
        w(kMain, 0xE1, kCec);
        w(kMain, 0x94, {0xC6, 0x80});
    }
    void power() { w(kMain, 0x41, 0x10); }
    void clear() { w(kMain, 0x96, {0xFF, 0xFF}); }
    bool asks() const { return !line.empty() && line.back(); }
};

bool stops(const std::function<void(Rig&)>& f, const std::string& word) {
    Rig rig;
    rig.start();
    if (rig.diag.stopped())
        return false;
    f(rig);
    return rig.diag.stopped() && rig.diag.report().kind == "unknown hdmi register" && rig.diag.report().detail.find(word) != std::string::npos;
}

void hdmi_registers() {
    Rig t;
    t.start();
    CHECK((t.r(kCec, 0, 3) == std::vector<unsigned>{0x75, 0x33, 0x03}) && t.r(kMain, 0) == 0x14);
    CHECK(t.r(kMain, 0x41) == 0x50 && t.r(kCec, 0x25) == 0x12);
    // A transfer writes one register after another, and the four maps are apart
    t.w(kMain, 0x18, {1, 2, 3});
    t.w(kPackets, 0x18, {4, 5});
    CHECK((t.r(kMain, 0x18, 3) == std::vector<unsigned>{1, 2, 3}) && (t.r(kPackets, 0x18, 3) == std::vector<unsigned>{4, 5, 0}));
    t.w(kMain, 0xAF, 0x02);
    CHECK(t.r(kMain, 0xAF) == 0x06);  // one bit is always there
    CHECK(t.r(kMain, 0xB0, 5) == std::vector<unsigned>(5, 0));  // it has no key of its own
    CHECK(!t.diag.stopped() && t.line.empty());

    CHECK(stops([](Rig& r) { r.r(kMain, 0x10); }, "main map, register 0x10"));
    CHECK(stops([](Rig& r) { r.w(kMain, 0x43, 0x7E); }, "main map, register 0x43 written with 0x7e"));
    CHECK(stops([](Rig& r) { r.w(kMain, 0xE1, 0x78); }, "address"));
    CHECK(stops([](Rig& r) { r.w(kCec, 0xFE, 1); }, "CEC map, register 0xfe"));
    CHECK(stops([](Rig& r) { r.r(kCec, 0xFE); }, "CEC map, register 0xfe"));
    CHECK(stops([](Rig& r) { r.w(kCec, 0x25, 0x92); }, "interlaced"));
    CHECK(stops([](Rig& r) { r.w(kCec, 0x81, 1); }, "message"));
    CHECK(stops([](Rig& r) { r.w(kCec, 0x55, 0x80); }, "test picture"));
    CHECK(stops([](Rig& r) { r.w(kEdid, 0, 1); }, "EDID map"));
    Rig early;
    early.w(kCec, 0x03, 0x89);
    CHECK(early.diag.stopped());
}

void hdmi_hot_plug() {
    Rig t;
    t.start();
    const Edid edid = hdmi_monitor_edid();
    t.chip.plug(edid);
    t.chip.plug(edid);
    CHECK(t.line == std::vector<bool>{true} && t.r(kMain, 0x42) == 0x40 && t.r(kMain, 0x96) == 0x80);
    t.w(kMain, 0x96, 0x80);
    CHECK((t.line == std::vector<bool>{true, false}));
    t.scheduler.advance(200 * kMs);
    CHECK(!t.asks() && t.r(kMain, 0x42) == 0x40 && t.r(kEdid, 1) == 0);  // it has no power yet
    // With power it feels the monitor, and reads what that says of itself
    unsigned alarms = 0;
    t.chip.on_alarm_set = [&] { alarms++; };
    t.power();
    CHECK(alarms == 2 && t.r(kMain, 0x42) == 0x40);
    t.scheduler.advance(kMs);
    CHECK(t.asks() && t.r(kMain, 0x42) == 0x60 && t.r(kMain, 0x96) == 0x40);
    t.clear();
    t.scheduler.advance(68 * kMs);
    CHECK(!t.asks() && t.r(kEdid, 1) == 0);
    t.scheduler.advance(kMs);
    CHECK(t.asks() && t.r(kMain, 0x96) == 0x04 && t.r(kEdid, 0, 8) == std::vector<unsigned>(edid.begin(), edid.begin() + 8) && t.r(kEdid, 0x80) == 2);
    // Again when it is told to
    t.clear();
    t.w(kMain, 0xC9, 0x01);
    t.scheduler.advance(100 * kMs);
    CHECK(!t.asks());
    t.w(kMain, 0xC9, 0x11);
    t.scheduler.advance(70 * kMs);
    CHECK(t.asks());
    t.clear();
    t.w(kMain, 0xC9, 0x11);  // no edge
    t.w(kMain, 0xC4, 0);     // the same segment
    t.scheduler.advance(100 * kMs);
    CHECK(!t.asks());
    t.w(kMain, 0xC4, 1);  // there is no such segment
    t.scheduler.advance(100 * kMs);
    CHECK(!t.asks());
    t.w(kMain, 0xC4, 0);
    t.scheduler.advance(70 * kMs);
    CHECK(t.asks());
    // Out: the chip switches itself off
    t.clear();
    t.chip.unplug();
    CHECK(t.asks() && t.r(kMain, 0x42) == 0 && t.r(kMain, 0x96) == 0xC0 && t.r(kMain, 0x41) == 0x50 && t.r(kEdid, 1) == 0);
    t.clear();
    t.scheduler.advance(200 * kMs);
    CHECK(!t.asks());
    // Out again while the EDID is being read
    t.chip.plug(edid);
    t.power();
    t.chip.unplug();
    t.clear();
    t.scheduler.advance(200 * kMs);
    CHECK(!t.asks() && t.r(kEdid, 1) == 0 && !t.diag.stopped());
}

void hdmi_interrupt_enables() {
    Rig t;
    t.w(kMain, 0x92, std::vector<unsigned>(6, 0));
    t.chip.plug(hdmi_monitor_edid());
    CHECK(t.line.empty() && t.r(kMain, 0x96) == 0x80);
    t.w(kMain, 0x94, 0x40);
    CHECK(t.line.empty());
    t.w(kMain, 0x94, 0x80);
    CHECK(t.line == std::vector<bool>{true});
    t.w(kMain, 0x94, 0);
    CHECK((t.line == std::vector<bool>{true, false}));
}

// The monitor has none, so the first thing the chip asks it for does not come.
void hdmi_without_hdcp() {
    Rig t;
    t.start();
    t.w(kMain, 0xAF, 0x80);
    t.scheduler.advance(100 * kMs);
    CHECK(t.line.empty());  // nobody to ask
    t.w(kMain, 0xAF, 0);
    t.chip.plug(hdmi_monitor_edid());
    t.power();
    t.scheduler.advance(100 * kMs);
    t.clear();
    t.w(kMain, 0xAF, 0x82);
    CHECK(!t.asks());
    t.scheduler.advance(10 * kMs);
    CHECK(t.asks() && t.r(kMain, 0x97) == 0x80 && t.r(kMain, 0xC8) == 0x42 && t.r(kMain, 0xB8) == 0 && t.r(kMain, 0xBF, 5) == std::vector<unsigned>(5, 0));
    t.clear();
    t.w(kMain, 0xAF, 0x92);  // no edge
    t.scheduler.advance(100 * kMs);
    CHECK(!t.asks());
    t.w(kMain, 0xAF, 0x02);
    CHECK(t.r(kMain, 0xC8) == 0);
    t.w(kMain, 0xAF, 0x82);
    t.w(kMain, 0xAF, 0x02);  // given up before it failed
    t.scheduler.advance(100 * kMs);
    CHECK(!t.asks() && !t.diag.stopped());
}

void hdmi_shows() {
    Rig t;
    const auto why = [&] { return std::string(t.chip.dark() ? t.chip.dark() : ""); };
    t.start();
    CHECK(why() == "nothing is plugged in");
    t.chip.plug(hdmi_monitor_edid());
    CHECK(why() == "the transmitter is off");
    t.power();
    CHECK(why() == "the transmitter's outputs are off");
    t.w(kCec, 0x03, 0x89);
    CHECK(why() == "no picture comes to the transmitter" && t.r(kMain, 0x9E) == 0);
    t.stream = true;
    CHECK(why().empty() && t.r(kMain, 0x9E) == 0x10);
    t.w(kMain, 0xA1, 0x3C);
    CHECK(why() == "the transmitter's outputs are off");
    t.w(kMain, 0xA1, 0);
    t.w(kMain, 0x4B, 0x40);
    CHECK(why() == "the transmitter says there is nothing to show yet");
    t.w(kMain, 0x4B, 0x80);
    t.w(kMain, 0xD5, 1);
    CHECK(why() == "the transmitter sends black");
    t.w(kMain, 0xD5, 0);
    CHECK(why().empty());
    t.w(kMain, 0x41, 0x50);
    CHECK(why() == "the transmitter is off" && t.r(kMain, 0x9E) == 0);
    // Colours go as they come. The other ways of sending them are not modelled
    CHECK(stops([](Rig& r) { r.w(kMain, 0x18, 0xE8); }, "colours"));
    CHECK(stops([](Rig& r) { r.w(kMain, 0x16, 0x01); }, "colours"));
    CHECK(stops([](Rig& r) { r.w(kMain, 0x55, 0x20); }, "colours"));
}

// Which number is black and which is white. The picture's own packet says it, and if that says
// nothing, television pictures go from 16 to 235 and 640 x 480 from 0 to 255.
void hdmi_range() {
    Rig t;
    t.start();
    CHECK(t.chip.limited());
    t.w(kMain, 0x55, {0x10, 0x28, 0x08, 0x04});
    CHECK(t.chip.limited() == false);
    t.w(kMain, 0x57, 0x04);
    CHECK(t.chip.limited());
    t.w(kMain, 0x57, {0x00, 0x01});
    CHECK(!t.chip.limited());
    t.w(kMain, 0x57, {0x04, 0x01});
    CHECK(t.chip.limited() && !t.diag.stopped());
    // The converter: as it is, then red from blue and a quarter of green, less 16
    const std::uint32_t pixel = 0xFF30'2010;
    CHECK(t.chip.sent(pixel) == pixel);
    std::vector<unsigned> how(24, 0);
    how[0] = 0xA8, how[10] = 0x08, how[20] = 0x08;
    t.w(kMain, 0x18, how);
    CHECK(t.chip.sent(pixel) == pixel);
    how[0] = 0xA0, how[2] = 0x02, how[4] = 0x08, how[6] = 0x1F, how[7] = 0x80;
    t.w(kMain, 0x18, how);
    CHECK(t.chip.sent(pixel) == 0xFF30'2028 && t.chip.sent(0xFF00'0000) == 0xFF00'0000 && t.chip.sent(0xFFFF'FF00) == 0xFFFF'FFFF);
    how[0] = 0x20;
    t.w(kMain, 0x18, how);
    CHECK(t.chip.sent(pixel) == pixel);  // off
    CHECK(hdmi_full_range(0xFF10'EB10) == 0xFF00'FF00 && hdmi_full_range(0x0000'FFFF) == 0x0000'FFFF);
    CHECK(hdmi_full_range(0x1211'7E0F) == 0x1201'8000);
}

void hdmi_monitor() {
    const Edid e = hdmi_monitor_edid();
    for (const unsigned block : {0u, 128u})
        CHECK(std::accumulate(e.begin() + block, e.begin() + block + 128, 0u) % 256 == 0);
    CHECK(Bytes(e.begin(), e.begin() + 8) == hex("00ffffffffffff00") && e[126] == 1 && e[128] == 2 && e[129] == 3);
    // Its own timing: 74.25 MHz, 1650 x 750 of which 1280 x 720 show
    const std::uint8_t* t = e.data() + 54;
    CHECK((t[0] | t[1] << 8) == 7425 && (t[2] | (t[4] >> 4) << 8) == 1280 && (t[3] | (t[4] & 0xF) << 8) == 370 && (t[5] | (t[7] >> 4) << 8) == 720 && t[6] == 30);
    CHECK(t[8] == 110 && t[9] == 40 && t[10] == 0x55 && t[17] == 0x1E);
    // The pieces of the second block fill it up to the timings, and say HDMI
    unsigned at = 132, hdmi = 0, pictures = 0;
    while (at < 128u + e[130]) {
        const unsigned tag = e[at] >> 5, size = e[at] & 0x1F;
        hdmi += tag == 3 && size == 5 && e[at + 1] == 0x03 && e[at + 2] == 0x0C && e[at + 3] == 0x00;
        pictures += tag == 2 && (e[at + 1] & 0x7F) == 4 && e[at + 2] == 2;
        at += 1 + size;
    }
    CHECK(at == 128u + e[130] && hdmi == 1 && pictures == 1 && Bytes(t, t + 18) == Bytes(e.begin() + at, e.begin() + at + 18));
}

void pixel_clocks() {
    // The settings of the firmware for 27, 74.176 and 74.25 MHz: a count is half of one clock
    // of four a pixel, or of five.
    const auto hz = [](const PixelClockWords& w) {
        const CountTime t = count_time(w);
        return static_cast<double>(t.under) / static_cast<double>(t.over) * 1e12;
    };
    const auto near = [](double a, double b) { return a > b - 0.5 && a < b + 0.5; };
    CHECK(near(hz({{}, 0, {0x4C074C, 0x904, 0}, {0x0F, 0x002, 0}}), 27e6 * 2));
    CHECK(near(hz({{}, 0, {0x4C074C, 0x904, 0}, {0x2B, 0x000, 0}}), 74.25e6 * 2));
    CHECK(near(hz({{}, 0, {0x4C074C, 0x904, 0}, {0x36, 0x000, 0}}), 74.25e6 * 5 / 2));
    CHECK(near(hz({{}, 0x10, {0x31, 0xC00, 0}, {0x6004F, 0x000, 0}}), 74.25e6 / 1.001 * 2));
    CHECK(near(hz({{}, 0x10, {0x1A, 0xC01, 0}, {0x1001F, 0x000, 0}}), 37'384'615.4 * 3));   // the panel's
    CHECK(near(hz({{}, 0x10, {0x20147, 0xA00, 0}, {0x9004F, 0x000, 0}}), 39'272'727.3 * 3));  // and the other panel's
    CHECK((count_time({{}, 0, {}, {0x2B, 0, 0}}) == CountTime{2'000'000, 297}));
    CHECK(count_time({{1, 0, 0}, 0x10, {0x31, 0xC00, 0}, {0x6004F, 0, 0}}).over == 0 && count_time({{1, 0, 0}, 0, {}, {0x2B, 0, 0}}).over != 0);
    CHECK(count_time({{}, 0x10, {0x2014F, 0xA00, 0}, {0x140713, 0x100, 0}}).over == 0);  // not understood
    CHECK(count_time({{0, 1, 0}, 0, {}, {0x2B, 0, 0}}).over == 0 && count_time({{0, 0, 1}, 0, {}, {0x2B, 0, 0}}).over == 0);
}

void dsi_clock_of_the_mode() {
    Diagnostics diag;
    Scheduler scheduler;
    Dsi dsi(1, 0, diag, scheduler, [&] { return scheduler.now(); });
    CountTime clock{};
    dsi.count_clock = [&] { return clock; };
    std::vector<Picoseconds> fetched;
    dsi.on_fetch = [&] { fetched.push_back(scheduler.now()); };
    dsi.write(0x08, 4, 3300);  // 1280 x 720 with its blanking
    dsi.write(0x0C, 4, 750);
    dsi.write(0x40, 4, 1);
    clock = count_time({{}, 0, {}, {0x2B, 0, 0}});
    dsi.write(0x00, 4, 1);
    scheduler.advance(1'000'000'000'000);
    CHECK(!diag.stopped() && fetched.size() == 61 && fetched[60] >= 999'999'999'900 && fetched[60] <= 1'000'000'000'000);
    dsi.write(0x00, 4, 0);
    clock = {};
    dsi.write(0x00, 4, 1);
    CHECK(diag.stopped() && diag.report().detail == "dsi 1: started without a clock");
}

// The machine: the chip on bus 1, its line at GPIO 0's pin 13 and from there interrupt 249, and
// the picture of the second head.
void hdmi_in_the_machine() {
    Picture p;
    VitaMachine without;
    CHECK(!without.hdmi_picture(p) && without.hdmi_dark() && throws<std::logic_error>([&] { without.set_hdmi_cable(true); }));
    without.set_hdmi_cable(false);
    VitaMachine m;
    m.attach_hdmi();
    CHECK(throws<std::logic_error>([&] { m.attach_hdmi(); }));
    const auto w = [&](Addr at, std::uint32_t v) { CHECK(m.arm_bus.write(at, 4, v)); };
    const auto r = [&](Addr at) {
        std::uint32_t v = 0;
        CHECK(m.arm_bus.read(at, 4, v));
        return v;
    };
    const auto chip = [&](unsigned map, unsigned at, unsigned value) {
        w(armmap::i2c0 + 0x10010, map >> 1);
        w(armmap::i2c0 + 0x10000, at);
        w(armmap::i2c0 + 0x10000, value);
        w(armmap::i2c0 + 0x10014, 0x202);
        CHECK(r(armmap::i2c0 + 0x10028) & 1);
        w(armmap::i2c0 + 0x10014, 0x04);
    };
    m.set_hdmi_cable(true);
    CHECK(m.cmep.gpio(0).level(13));
    chip(kMain, 0x96, 0xFF);
    CHECK(!m.cmep.gpio(0).level(13));
    chip(kMain, 0xE1, kCec);
    chip(kMain, 0x41, 0x10);
    chip(kCec, 0x03, 0x89);
    CHECK(std::string(m.hdmi_dark()) == "no picture comes to the transmitter");
    // 74.25 MHz, a small picture, and a head that shows a surface of one colour
    w(0xE3103140, 0x2B);
    w(armmap::dsi0 + 0x10008, 3300);
    w(armmap::dsi0 + 0x1000C, 750);
    w(armmap::dsi0 + 0x10040, 1);
    w(armmap::dsi0 + 0x10000, 1);
    CHECK(!m.cmep.diag.stopped() && !m.hdmi_dark());
    CHECK(!m.hdmi_picture(p));  // nothing is sent by the IFTU
    w(armmap::dram, 0xFF12'3456);
    const std::pair<Addr, std::uint32_t> all[] = {{0x00, armmap::dram}, {0x40, 0x10}, {0x44, 1}, {0x48, 1}, {0xA0, 0x2000}, {0xA4, 1}, {0xA8, 1}, {0xC0, 0x10000}, {0xC4, 0x10000}};
    for (const auto& [offset, value] : all)
        w(armmap::iftu0 + 0x10200 + offset, value);
    for (const Addr one : {0x138, 0x148, 0x158})
        w(armmap::iftu0 + 0x10000 + one, 0x200);
    w(armmap::iftu0 + 0x1015C, 0x3FF);
    w(armmap::iftu0 + 0x10164, 0x3FF);
    w(armmap::iftu0 + 0x10050, 1);
    w(armmap::iftu0 + 0x12000, 1);
    CHECK(m.hdmi_picture(p) && p.width == 1 && p.pixels == std::vector<std::uint32_t>{0xFF02'2A52});
    chip(kMain, 0x57, 0x08);
    chip(kMain, 0x18, 0x88);  // half of red, and nothing else
    CHECK(m.hdmi_picture(p) && p.pixels == std::vector<std::uint32_t>{0xFF00'002B});
    chip(kMain, 0x18, 0);
    CHECK(m.hdmi_picture(p) && p.pixels == std::vector<std::uint32_t>{0xFF12'3456});
    // What was sent stays on the monitor when the next picture is drawn over it, if it is to be kept
    const auto shows = [&](std::uint32_t pixel) { return m.hdmi_picture(p) && p.pixels == std::vector<std::uint32_t>{pixel}; };
    m.scheduler.advance(17 * kMs);
    w(armmap::dram, 0xFF65'4321);
    CHECK(shows(0xFF65'4321));
    m.keep_pictures_from = m.scheduler.now() + 20 * kMs;
    m.scheduler.advance(17 * kMs);
    w(armmap::dram, 0xFF12'3456);
    CHECK(shows(0xFF12'3456));
    m.scheduler.advance(20 * kMs);
    w(armmap::dram, 0xFF65'4321);
    CHECK(shows(0xFF12'3456));
    m.scheduler.advance(17 * kMs);
    CHECK(shows(0xFF65'4321));
    w(armmap::dram, 0xFF12'3456);
    w(armmap::iftu0 + 0x12000, 0);
    m.scheduler.advance(17 * kMs);
    CHECK(!m.hdmi_picture(p));
    w(armmap::iftu0 + 0x12000, 1);
    CHECK(shows(0xFF12'3456));
    // Its sound, by DMA controller 4, and none while it is dark
    unsigned heard = 0;
    m.on_hdmi_sound = [&](Picoseconds, ByteSpan samples) { heard += static_cast<unsigned>(samples.size()); };
    const auto play = [&] {
        constexpr Addr kTag = armmap::dram + 0x1000, kDmac4 = 0xE0400000;
        const std::uint32_t words[8] = {armmap::dram, 0xE04D8000, 0x50000000 | 192, 1u << 19, 0, 0, 0, 0xFFFFFFFF};
        for (Addr n = 0; n < 8; n++)
            w(kTag + 4 * n, words[n]);
        w(kDmac4 + 0x20, kTag);
        m.scheduler.advance(2 * kMs);
        CHECK(!m.cmep.diag.stopped());
    };
    play();
    CHECK(heard == 192);
    chip(kMain, 0xD5, 1);
    play();
    CHECK(heard == 192);
    CHECK(std::string(m.hdmi_dark()) == "the transmitter sends black" && !m.hdmi_picture(p));
    m.set_hdmi_cable(false);
    CHECK(m.cmep.gpio(0).level(13) && std::string(m.hdmi_dark()) == "nothing is plugged in");
}

void hdmi_script() {
    Controls start;
    start.hdmi_cable = true;
    const auto steps = parse_input_script("100 hdmi out\n200 hdmi in\n300 cable in\n", start);
    CHECK(steps.size() == 3 && !steps[0].controls.hdmi_cable && steps[1].controls.hdmi_cable && steps[2].controls.hdmi_cable);
    CHECK(!parse_input_script("100 lift")[0].controls.hdmi_cable);
    CHECK(throws<std::invalid_argument>([] { parse_input_script("100 hdmi up"); }));
    // It has a socket of its own
    CHECK(!throws<std::invalid_argument>([&] { Plugs(true, false, true).check(steps); }));
    CHECK(throws<std::invalid_argument>([&] { Plugs(true, false).check(steps); }));
}

}  // namespace

void register_hdmi_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["hdmi_registers"] = hdmi_registers;
    tests["hdmi_hot_plug"] = hdmi_hot_plug;
    tests["hdmi_interrupt_enables"] = hdmi_interrupt_enables;
    tests["hdmi_without_hdcp"] = hdmi_without_hdcp;
    tests["hdmi_shows"] = hdmi_shows;
    tests["hdmi_range"] = hdmi_range;
    tests["hdmi_monitor"] = hdmi_monitor;
    tests["pixel_clocks"] = pixel_clocks;
    tests["dsi_clock_of_the_mode"] = dsi_clock_of_the_mode;
    tests["hdmi_in_the_machine"] = hdmi_in_the_machine;
    tests["hdmi_script"] = hdmi_script;
}
