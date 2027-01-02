// The console's radio chip as it is: its blocks by themselves, and then all of it with a ROM and programs of ours.
// tests_wifi.cpp is about the chip that is made up.
#include <algorithm>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>

#include "hw/radio/bluetooth_link.h"
#include "hw/radio/bluetooth_radio.h"
#include "hw/radio/copy_engines.h"
#include "hw/radio/radio_baseband.h"
#include "hw/radio/radio_chip.h"
#include "hw/radio/radio_clocks.h"
#include "hw/radio/radio_interrupts.h"
#include "hw/radio/radio_mac.h"
#include "hw/radio/radio_pins.h"
#include "hw/radio/radio_serial.h"
#include "hw/radio/radio_timers.h"
#include "hw/radio/radio_units.h"
#include "hw/radio/rom_patches.h"
#include "hw/radio/slow_clock.h"
#include "hw/radio/wifi_radio.h"
#include "test_util.h"

namespace vitaemu {

namespace {

constexpr Picoseconds kUs = 1'000'000, kMs = 1000 * kUs;

Bytes words(std::initializer_list<std::uint32_t> values) {
    Bytes out(4 * values.size());
    std::size_t at = 0;
    for (const std::uint32_t value : values) {
        wr32(out, at, value);
        at += 4;
    }
    return out;
}

// What the blocks have around them, without a processor.
struct Around {
    Diagnostics diag;
    Scheduler scheduler;
    std::uint32_t lines = 0;
    RadioWires wires{diag, scheduler, [this] { return scheduler.now(); },
                     [this](unsigned line, bool level) { lines = (lines & ~(1u << line)) | (level ? 1u << line : 0); },
                     [] {}};
};

TEST(radio_interrupt_controller) {
    RadioInterrupts block;
    bool irq = false;
    bool fiq = false;
    block.on_change = [&](bool i, bool f) {
        irq = i;
        fiq = f;
    };
    block.set_line(8, true);
    CHECK(!irq && block.read(0x100, 4) == 0x100 && block.read(0, 4) == 0);
    block.write(0x08, 4, 0x110);
    CHECK(irq && block.read(0, 4) == 0x100 && block.read(0x08, 4) == 0x110);
    block.write(0x0C, 4, 0x100);
    CHECK(!irq && block.read(0x08, 4) == 0x10);
    block.write(0x08, 4, 0x100);
    block.set_line(8, false);
    CHECK(!irq);
    block.write(0x108, 4, 1u << 23);
    block.set_line(23, true);
    CHECK(fiq && !irq);
    block.reset();
    CHECK(!fiq && block.read(0x08, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { block.read(0x20, 4); }));
}

TEST(radio_timers) {
    Around around;
    RadioTimers block(around.wires);
    block.write(0x30, 4, 7);  // a count is 1 us
    block.write(0x28, 4, 0xF);

    block.write(0x08, 4, 99);  // timer 2, once
    block.write(0x10, 4, 0xA00);
    CHECK(block.read(0x1C, 4) == 99);
    around.scheduler.advance(40 * kUs);
    CHECK(block.read(0x1C, 4) == 59 && !around.lines);
    around.scheduler.advance(60 * kUs - 1);
    CHECK(block.read(0x1C, 4) == 0 && !around.lines);
    around.scheduler.advance(1);
    CHECK(around.lines == 1u << 6 && block.read(0x24, 4) == 4 && !(block.read(0x10, 4) & 0x200));
    block.write(0x24, 4, ~4u);
    CHECK(!around.lines && block.read(0x24, 4) == 0);

    block.write(0x0C, 4, 9);  // timer 3, again and again
    block.write(0x10, 4, 0xB000);
    around.scheduler.advance(10 * kUs);
    CHECK(around.lines == 1u << 7);
    block.write(0x24, 4, ~8u);
    around.scheduler.advance(9 * kUs);
    CHECK(!around.lines);
    block.write(0x28, 4, 7);  // nobody wants to know, but it is written down
    around.scheduler.advance(1 * kUs);
    CHECK(!around.lines && block.read(0x24, 4) == 8);
    around.scheduler.advance(3 * kUs);
    block.write(0x10, 4, 0);  // stands where it is
    around.scheduler.advance(50 * kUs);
    CHECK(block.read(0x20, 4) == 6);

    block.write(0x2C, 4, 7999);  // timer 0 has a divider of its own: a count is 1 ms
    block.write(0x00, 4, 9);
    block.write(0x10, 4, 0xB);
    block.write(0x28, 4, 1);
    around.scheduler.advance(10 * kMs - 1);
    CHECK(!around.lines);
    around.scheduler.advance(1);
    CHECK(around.lines == 1u << 4);
    block.reset();
    CHECK(!around.lines && around.scheduler.events() == 0 && !around.diag.stopped());
}

TEST(radio_rom_patches) {
    Bytes rom = words({1, 2, 3, 4});
    Bytes code = rom;
    std::uint32_t trap = 0;
    RomPatches block(rom, code, [&] { return trap; });
    block.write(0x00, 4, 0xC000'0000 | 0x3F0'0004);
    block.write(0x80, 4, 0xEF000000);
    block.write(0x04, 4, 0xC000'0000 | 0x3F0'000C);
    block.write(0x84, 4, 0xDF00);
    block.write(0x08, 4, 0x3F0'0000);  // not in use
    CHECK(code == rom);
    block.write(0xB8, 4, 1);
    CHECK(code == words({1, 0xEF000000, 3, 0xDF00}) && rom == words({1, 2, 3, 4}));
    trap = 0x03F0'000C;
    CHECK(block.read(0xB0, 4) == 1);
    trap = 0x03F0'0004;
    CHECK(block.read(0xB0, 4) == 0);
    block.write(0x04, 4, 0);
    CHECK(code == words({1, 0xEF000000, 3, 4}));
    block.reset();
    CHECK(code == rom);
}

TEST(radio_copy_engines) {
    Diagnostics diag;
    Bus bus;
    const auto ram = std::make_shared<Ram>(0x400);
    bus.map_ram(0x1000, ram, 0, 0x400, "ram");
    CopyEngines block(bus, diag);
    const auto fill = [&] {
        for (std::size_t n = 0; n < 0x400; n++)
            ram->bytes()[n] = static_cast<std::uint8_t>(n * 7 + n / 256);
    };
    const auto copies = [&](unsigned engine, std::uint32_t from, std::uint32_t to, std::uint32_t size,
                            std::uint32_t control) {
        block.write(4 * engine, 4, size);
        block.write(0x10 + 4 * engine, 4, from);
        block.write(0x20 + 4 * engine, 4, to);
        block.write(0x40 + 4 * engine, 4, control);
        return block.read(4 * engine, 4) == 0 && !(block.read(0x40 + 4 * engine, 4) & 0x5000);
    };
    const auto same = [&](std::uint32_t at, const Bytes& data) {
        return std::ranges::equal(ram->bytes().subspan(at - 0x1000, data.size()), data);
    };
    const auto piece = [&](std::uint32_t at, std::uint32_t size) {
        const auto data = ram->bytes().subspan(at - 0x1000, size);
        return Bytes(data.begin(), data.end());
    };
    fill();
    Bytes wanted = piece(0x1003, 70);
    CHECK(copies(0, 0x1003, 0x1200, 70, 0x1BC0) && same(0x1200, wanted));
    // Downwards, over itself: in lines of 32, from the last one's beginning, and byte by byte, from the last byte
    wanted = piece(0x1000, 96);
    CHECK(copies(1, 0x1040, 0x1048, 96, 0x1A14 | 0x1C0) && same(0x1008, wanted));
    wanted = piece(0x1100, 10);
    CHECK(copies(1, 0x1109, 0x110B, 10, 0x1B54) && same(0x1102, wanted));
    CHECK(!diag.stopped());
    copies(0, 0x1000, 0x1FF0, 64, 0x1BC0);
    CHECK(diag.stopped());
}

TEST(radio_clocks_of_the_processor) {
    Around around;
    RadioClocks clocks(around.wires);
    CHECK(clocks.read(0, 4) >> 9 == 4);  // a crystal of 26 MHz
    CHECK(clocks.cycle() == 25'000);     // as the ROM leaves it
    clocks.write(0x118, 4, 0);
    CHECK(clocks.read(0x120, 4) == 6);  // from the crystal now
    CHECK(clocks.cycle() == 10'000'000 / (260 / 32));
    clocks.write(0x184, 4, 0x0000'0040);  // the slowest choice but one: the crystal, by 2
    clocks.write(0x108, 4, 1u << 16);
    CHECK(clocks.read(0x120, 4) == 4u << 8);
    CHECK(clocks.cycle() == 10'000'000 / 130);

    clocks.write(0x110, 4, 0x0000'0900);  // choice 10: the multiplier's tenth clock, 80 MHz
    clocks.write(0x108, 4, 10u << 16);
    CHECK(clocks.read(0x120, 4) >> 30 == 0);  // it does not run yet
    clocks.write(0x118, 4, 1u << 26);
    CHECK(clocks.read(0x120, 4) == (2u << 30 | 9));
    CHECK(clocks.cycle() == 12'500);
}

TEST(radio_clocks_wake_up) {
    Around around;
    RadioClocks clocks(around.wires);
    clocks.raise(0x30);
    CHECK(around.lines == 0 && clocks.read(0x8C, 4) == 0x30);
    clocks.write(0x80, 4, 0x20);
    CHECK(around.lines == 1u << 22);
    clocks.write(0x8C, 4, ~0x20u);
    CHECK(around.lines == 0 && clocks.read(0x8C, 4) == 0x10);
    clocks.write(0x74, 4, 1u << 31 | 3);  // what is behind an index
    clocks.write(0x78, 4, 0x1234);
    clocks.write(0x74, 4, 3);
    CHECK(clocks.read(0x78, 4) == 0x1234);
    clocks.write(0x78, 4, 0x5678);
    CHECK(clocks.read(0x78, 4) == 0x1234);
}

TEST(radio_slow_clock) {
    Around around;
    unsigned woken = 0;
    SlowClock clock(around.wires, [&] { woken++; });
    CHECK(clock.read(0x34, 4) == 0);
    around.scheduler.advance(1'000'000 * kUs);
    CHECK(clock.read(0x34, 4) == 32'768);

    clock.write(0x30, 4, 26'000);  // at least a millisecond of the crystal
    clock.write(0x04, 4, 1u << 15);
    CHECK(!(clock.read(0x38, 4) & 1));
    around.scheduler.advance(1'100 * kUs);
    CHECK(clock.read(0x38, 4) & 1);
    CHECK(clock.read(0x2C, 4) == 33 && clock.read(0x24, 4) == 33 * 26'000'000ull / 32'768);

    clock.write(0x90, 4, 32);
    clock.write(0x08, 4, 1u << 5);
    CHECK(clock.read(0x8C, 4) == 32 && !woken);
    around.scheduler.advance(1'100 * kUs);
    CHECK(woken == 1 && clock.read(0x8C, 4) == 0);
    clock.write(0x08, 4, 0);
    clock.write(0x08, 4, 1u << 5);
    clock.write(0x08, 4, 0);  // stopped before it is through
    around.scheduler.advance(1'100 * kUs);
    CHECK(woken == 1);
}

struct Unit final : SerialUnit {
    std::map<std::uint16_t, unsigned> registers, program;
    std::uint8_t read(std::uint16_t at) override { return static_cast<std::uint8_t>(registers[at]); }
    void write(std::uint16_t at, std::uint8_t value) override { registers[at] = value; }
    void load(std::uint16_t at, std::uint16_t value) override { program[at] = value; }
};

TEST(radio_serial_bus) {
    Unit wifi;
    Unit analog;
    Unit bluetooth;
    RadioSerial bus({wifi, analog, bluetooth});
    const auto put = [&bus](std::uint32_t configuration, std::uint32_t at, std::uint32_t value) {
        bus.write(0x04, 2, configuration);
        bus.write(0x28, 2, at);
        bus.write(0x24, 2, value);
    };
    put(0x358, 7, 0x12);
    CHECK(bus.read(0x24, 1) == 0x12 && bus.read(0x1C, 2) == 0);
    put(0xB50, 7, 0x34);
    put(0x1350, 7, 0x56);
    put(0x5350, 0x8000, 0x789A);
    CHECK(wifi.registers[7] == 0x12 && analog.registers[7] == 0x34 && bluetooth.registers[7] == 0x56);
    CHECK(bluetooth.program[0x8000] == 0x789A && !bluetooth.registers.contains(0x8000));
    put(2, 7, 0x77);  // an EEPROM, which is not there
    CHECK(bus.read(0x24, 1) == 0xFF && bus.read(0x1C, 1) == 8);
    CHECK(throws<UnmappedOffset>([&] { bus.read(0x14, 2); }));
}

TEST(radio_baseband) {
    RadioBaseband baseband;
    baseband.write(4 * 0x10D, 4, 0x80);
    CHECK(baseband.read(4 * 0x10D, 1) == 0xC0);
    baseband.write(4 * 0x10D, 4, 0x40);
    CHECK(baseband.read(4 * 0x10D, 1) == 0);
    baseband.write(4 * 0x3B8, 4, 0x18);
    CHECK(baseband.read(4 * 0x3B8, 4) == 0x18);
    baseband.write(4 * 0x3B7, 4, 0x80);
    CHECK(baseband.read(4 * 0x3B8, 4) == 0x98);
    baseband.write(4 * 0x3B7, 4, 0);
    CHECK(baseband.read(4 * 0x3B8, 4) == 0x18);
}

TEST(radio_pins) {
    RadioPins pins;
    pins.write(0x20C, 4, 0x8001);
    CHECK(pins.read(0x20C, 4) == 0x8001);
    CHECK(pins.read(0x404, 2) == 0);
    CHECK(throws<UnmappedOffset>([&] { pins.write(0x404, 2, 1); }));
    CHECK(throws<UnmappedOffset>([&] { pins.read(0x800 - 4, 4); }));
}

TEST(radio_units_say_when_they_are_ready) {
    Around around;
    Diagnostics& diag = around.diag;
    WifiRadio wifi(around.wires);
    AnalogPart analog(diag);
    BluetoothRadio bluetooth(around.wires);
    wifi.write(0xC7, 0x03);
    CHECK(wifi.read(0xC7) == 0x03 && wifi.read(0xC8) == 0x01);
    wifi.write(0xC7, 0x05);
    CHECK(wifi.read(0xC8) == 0x02);
    CHECK(analog.read(0x0F) == 0x66 && !(analog.read(0x11) & 0x40) && !analog.read(0x14));
    analog.write(0x34, 0x06);
    analog.write(0x39, 0x80);
    CHECK(analog.read(0x11) == (0x40 | 51) && analog.read(0x14) == 0x10);
    CHECK(bluetooth.read(0x170) == 0);
    bluetooth.write(0x16F, 0x0F);
    CHECK(bluetooth.read(0x170) == 0x0F);
    CHECK(!diag.stopped());
    bluetooth.load(0x4000, 2);  // nothing is known to be there
    CHECK(diag.stopped());
}

// As the chip's processor gives a radio a program or a table: its length, all of it, and the sum of its bytes
void upload(RadioUnit& radio, std::uint16_t to, const Bytes& data, unsigned wrong = 0) {
    const auto size = static_cast<std::uint16_t>(data.size());
    unsigned sum = size % 256 + size / 256 + wrong;
    radio.load(to, size);
    for (std::uint16_t at = 0; at < size; at += 2) {
        radio.load(to + at, rd16(data, at));
        sum += data[at] + data[at + 1];
    }
    radio.load(to, static_cast<std::uint16_t>(sum));
}

// The Wi-Fi radio with a program of ours in its 8051
struct Radio {
    Around around;
    WifiRadio wifi{around.wires};

    explicit Radio(const Bytes& program, unsigned wrong = 0) { upload(wifi, 0x8000, program, wrong); }
    void wait(Picoseconds time) {
        around.scheduler.advance(time);
        CHECK(!around.diag.stopped());
    }
};

TEST(radio_wifi_takes_a_program) {
    // Counts in register 1A0, 100 times, and then sleeps
    const Bytes program = {0x90, 0xF1, 0xA0,         // MOV DPTR, #F1A0
                           0x7F, 0x64,               // MOV R7, #100
                           0xE0, 0x04, 0xF0,         // MOVX A, @DPTR; INC A; MOVX @DPTR, A
                           0xDF, 0xFB,               // DJNZ R7, the MOVX
                           0x75, 0x87, 0x01, 0x00};  // MOV PCON, #1; NOP
    Radio radio(program);
    CHECK(radio.wifi.read(0x1A0) == 0 && !(radio.wifi.read(0x19) & 2));
    radio.wait(40 * kUs);
    CHECK(radio.wifi.read(0x1A0) == 57);  // 7 cycles for each, of 100 ns
    radio.wait(40 * kUs);
    CHECK(radio.wifi.read(0x1A0) == 100);
    radio.wait(1 * kMs);
    CHECK(radio.around.scheduler.events() == 0);  // it sleeps
    radio.wifi.write(0x1A0, 7);
    CHECK(radio.wifi.read(0x1A0) == 7);

    CHECK(Radio(program, 1).wifi.read(0x19) & 2);
    radio.wifi.reset();
    radio.wait(1 * kMs);
    CHECK(radio.wifi.read(0x1A0) == 0);
}

TEST(radio_wifi_searches) {
    // Register 53 up or down by 1 after each look at its comparator, 32 times; then B from the ports, and the state
    const Bytes program = {0x7F, 0x20,              // 00  MOV R7, #32
                           0x90, 0xF0, 0xB7, 0xE0,  // 02  MOV DPTR, #F0B7; MOVX A, @DPTR
                           0x90, 0xF0, 0x53,        // 06  MOV DPTR, #F053
                           0x30, 0xE1, 0x05,        // 09  JNB ACC.1, 11
                           0xE0, 0x04,              // 0C  MOVX A, @DPTR; INC A
                           0xF0,                    // 0E  MOVX @DPTR, A
                           0x80, 0x03,              // 0F  SJMP 14
                           0xE0, 0x14, 0xF0,        // 11  MOVX A, @DPTR; DEC A; MOVX @DPTR, A
                           0xDF, 0xEC,              // 14  DJNZ R7, 02
                           0x75, 0xEE, 0x11,        // 16  MOV EE, #17      the offset is too high now
                           0x75, 0xB0, 0x02,        // 19  MOV P3, #2       the detector shall convert
                           0x90, 0xF1, 0x00,        // 1C  MOV DPTR, #F100
                           0xE5, 0x90, 0xF0, 0xA3,  // 1F  MOV A, P1; MOVX @DPTR, A; INC DPTR
                           0xE5, 0xB0, 0xF0, 0xA3,  // 23  MOV A, P3; the same
                           0xE5, 0xF3, 0xF0, 0xA3,  // 27  MOV A, F3; the same
                           0x75, 0xE9, 0xA5,        // 2B  MOV E9, #A5
                           0xE5, 0xEB, 0xF0, 0xA3,  // 2E  MOV A, EB; the same
                           0xE5, 0xEC, 0xF0,        // 32  MOV A, EC; MOVX @DPTR, A
                           0x75, 0xF1, 0x10,        // 35  MOV F1, #10
                           0x80, 0xFE};             // 38  SJMP itself
    Radio radio(program);
    radio.wifi.write(0x53, 0x1F);
    radio.wifi.write(0x72, 5);  // three away from the peak
    radio.wait(200 * kUs);
    CHECK(radio.wifi.read(0x53) == 5 && radio.wifi.read(0xC4) == 2);
    CHECK(radio.wifi.read(0x100) == 0x26 && radio.wifi.read(0x101) == 0x02 && radio.wifi.read(0x102) == 0x68);
    CHECK(radio.wifi.read(0x103) == 0x05 && radio.wifi.read(0x104) == 0x0A);
}

TEST(radio_wifi_has_something_to_do) {
    // Sleeps; each interrupt adds 1 to register 1A0, and brings port 0 with the cause behind it
    const Bytes program = {0x02, 0x00, 0x20,                    // 00  LJMP 20
                           0x90, 0xF1, 0xA0, 0xE0, 0x04, 0xF0,  // 03  MOV DPTR, #F1A0; MOVX A, @DPTR; INC A; back
                           0xA3, 0xE5, 0x80, 0xF0,              // 09  INC DPTR; MOV A, P0; MOVX @DPTR, A
                           0x75, 0x80, 0x00, 0x32,              // 0D  MOV P0, #0; RETI
                           0,    0,    0,    0,    0,    0,    0,    0,    0,
                           0,    0,    0,    0,    0,    0,    0x75, 0xA8, 0x81,  // 20  MOV IE, #81
                           0x75, 0xF1, 0x17,                                      // 23  MOV F1, #17
                           0x75, 0x87, 0x01,                                      // 26  MOV PCON, #1
                           0x80, 0xFB, 0x00};                                     // 29  SJMP 26
    Radio radio(program);
    WifiRadio& wifi = radio.wifi;
    wifi.write(0x02, 7);
    radio.wait(50 * kUs);
    CHECK(wifi.read(0xB2) == 1 && radio.around.scheduler.events() == 0);
    wifi.write(0xB2, 2);
    CHECK(wifi.read(0xB2) == 1);
    wifi.write(0xB2, 1);
    CHECK(wifi.read(0xB2) == 0 && wifi.read(0x1A0) == 0);

    wifi.write(0x47, 0x20);
    radio.wait(50 * kUs);
    CHECK(wifi.read(0x1A0) == 1 && wifi.read(0x1A1) == 0x40);
    wifi.write(0x47, 0x28);  // is set already
    wifi.write(0x02, 5);
    radio.wait(50 * kUs);
    CHECK(wifi.read(0x1A0) == 2 && wifi.read(0x1A1) == 0x80 && radio.around.scheduler.events() == 0);
}

// The Bluetooth radio with a program of ours, which begins at address 100 of its 8051
struct Bluetooth {
    Around around;
    BluetoothRadio radio{around.wires};

    explicit Bluetooth(const Bytes& program) { upload(radio, 0x8000, program); }
    void wait(Picoseconds time) {
        around.scheduler.advance(time);
        CHECK(!around.diag.stopped());
    }
};

TEST(radio_bluetooth_takes_a_program) {
    // State 21; counts in register 1A0 until it is stopped
    const Bytes program = {0x75, 0xC1, 0x21,  // MOV C1, #21
                           0x90, 0x3D, 0xA0,  // MOV DPTR, #3DA0
                           0xE0, 0x04, 0xF0,  // MOVX A, @DPTR; INC A; MOVX @DPTR, A
                           0x80, 0xFB};       // SJMP the MOVX
    Bytes even = program;
    even.push_back(0);
    Bluetooth bluetooth(even);
    BluetoothRadio& radio = bluetooth.radio;
    CHECK(radio.read(0x46) == 0x20);
    upload(radio, 0xC000, Bytes(0x100, 0x55));
    CHECK(radio.read(0x46) == 0x60);

    bluetooth.wait(1 * kMs);
    CHECK(radio.read(0x1A0) == 0 && bluetooth.around.scheduler.events() == 0);
    radio.write(0x02, 0x07);  // is held still
    bluetooth.wait(1 * kMs);
    CHECK(radio.read(0x1A0) == 0);
    radio.write(0x02, 0x06);
    bluetooth.wait(40 * kUs);
    CHECK(radio.read(0x1A0) == 56 && radio.read(0x56) == 0x21);  // 7 cycles for each, of 100 ns
    radio.write(0x02, 0x04);
    bluetooth.wait(1 * kMs);
    CHECK(radio.read(0x1A0) == 56 && radio.read(0x56) == 0 && bluetooth.around.scheduler.events() == 0);

    upload(radio, 0x8000, even, 1);
    CHECK(radio.read(0x46) == 0xE0);
    upload(radio, 0x8000, even);
    CHECK(radio.read(0x46) == 0x60);
    radio.reset();
    CHECK(radio.read(0x46) == 0 && radio.read(0x59) == 0x7F);
}

TEST(radio_bluetooth_measures) {
    const Bytes program = {0x90, 0x3D, 0x00,        // 00  MOV DPTR, #3D00
                           0x75, 0xC2, 0x1E,        // 03  MOV C2, #1E      the oscillator
                           0xE5, 0xF3, 0xF0, 0xA3,  // 06  MOV A, F3; MOVX @DPTR, A; INC DPTR
                           0xE5, 0xF4, 0xF0, 0xA3,  // 0A  MOV A, F4; the same
                           0xE5, 0xF5, 0xF0, 0xA3,  // 0E  the filter
                           0xE5, 0xF6, 0xF0, 0xA3,  // 12
                           0xE5, 0xC8, 0xF0, 0xA3,  // 16  the comparators
                           0xE5, 0xF2, 0xF0, 0xA3,  // 1A  the current
                           0x75, 0xC0, 0x20,        // 1E  MOV C0, #20      the balance
                           0xE5, 0xF2, 0xF0, 0xA3,  // 21
                           0x75, 0xED, 0x30,        // 25  MOV ED, #30      the thermometer
                           0xE5, 0xF2, 0xF0, 0xA3,  // 28
                           0x90, 0x2D, 0x05, 0xF0,  // 2C  MOV DPTR, #2D05; MOVX @DPTR, A
                           0xE4, 0xE0,              // 30  CLR A; MOVX A, @DPTR
                           0x90, 0x3D, 0x08, 0xF0,  // 32  MOV DPTR, #3D08; MOVX @DPTR, A
                           0x75, 0xC1, 0x0F,        // 36  MOV C1, #0F
                           0x75, 0xEB, 0x01,        // 39  MOV EB, #1
                           0xD2, 0xB5,              // 3C  SETB P3.5
                           0x80, 0xFE};             // 3E  SJMP itself
    Bluetooth bluetooth(program);
    BluetoothRadio& radio = bluetooth.radio;
    radio.write(0x6E, 0x1E);
    radio.write(0x82, 0x40);
    radio.write(0x94, 0x87);  // the first is too high, and the fourth
    radio.write(0x96, 0x78);
    radio.write(0x5E, 0x2A);
    radio.write(0x7B, 0x15);
    radio.write(0x77, 0x20);
    radio.write(0x02, 0x06);
    bluetooth.wait(50 * kUs);
    const auto result = [&](std::uint16_t n) { return radio.read(0x100 + n); };
    CHECK((result(0) | result(1) << 8) == 80 * 0x1E + 30 * 2);
    CHECK((result(2) | result(3) << 8) == 0x1000 - 0x20 * 0x40);
    CHECK(result(4) == 0xE9 && result(5) == 0x15 && result(6) == 0x80 && result(7) == 64 && result(8) == 64);
    CHECK(radio.read(0x56) == 0x0F);
    bluetooth.wait(50 * kUs);
    CHECK(bluetooth.around.scheduler.events() == 0);  // it rests
}

TEST(radio_bluetooth_link_counts_slots) {
    Around around;
    BluetoothRadio radio(around.wires);
    BluetoothLink link(around.wires, radio);
    constexpr Picoseconds kSlot = 625 * kUs;
    constexpr std::uint32_t kLine = 1u << 21;
    around.scheduler.advance(100 * kUs);
    link.reset();
    link.write(0x120, 2, 2);
    CHECK(around.lines == kLine);  // this timer has nothing to count
    link.write(0x880, 2, 0);
    link.write(0x882, 2, 3);
    CHECK(!around.lines && link.read(0x882, 2) == 3 && link.read(0x160, 2) == 0);
    around.scheduler.advance(2 * kSlot);
    CHECK(!around.lines && link.read(0x882, 2) == 1 && link.read(0x808, 4) == 1);
    around.scheduler.advance(kSlot);
    CHECK(around.lines == kLine && link.read(0x882, 2) == 0 && link.read(0x160, 2) == 2);
    link.write(0x120, 2, 0);
    CHECK(!around.lines && link.read(0x160, 2) == 0 && around.scheduler.events() == 0);

    link.write(0x120, 2, 3);
    link.write(0x880, 2, 1);
    link.write(0x882, 2, 9);
    around.scheduler.advance(kSlot);
    CHECK(around.lines == kLine && link.read(0x160, 2) == 1);
    link.reset();
    CHECK(!around.lines && link.read(0x808, 4) == 0 && around.scheduler.events() == 0);
}

TEST(radio_bluetooth_link_has_a_clock_for_each_link) {
    Around around;
    BluetoothRadio radio(around.wires);
    BluetoothLink link(around.wires, radio);
    constexpr Picoseconds kStep = 1250 * kUs;
    around.scheduler.advance(25 * kStep);
    CHECK(link.read(0x808, 4) == 25 && link.read(0x868, 4) == 25 && link.read(0x87E, 2) == 0);
    link.write(0x868, 2, 0xFFFF);
    link.write(0x86A, 2, 0x3FF);
    CHECK(link.read(0x868, 4) == 0x3FF'FFFF && link.read(0x808, 4) == 25 && link.read(0x848, 4) == 25);
    around.scheduler.advance(2 * kStep);
    CHECK(link.read(0x868, 4) == 1 && link.read(0x808, 4) == 27);
    link.write(0x844, 2, 10);
    CHECK(link.read(0x844, 2) == 10 && link.read(0x824, 2) == 0);
    link.reset();
    CHECK(link.read(0x868, 4) == 0);
}

TEST(radio_bluetooth_link_reaches_the_radio) {
    Around around;
    BluetoothRadio radio(around.wires);
    BluetoothLink link(around.wires, radio);
    link.write(0xC44, 4, 0x4433'2211);
    link.write(0xC40, 1, 0xA0);
    CHECK(link.read(0xC41, 1) == 0);
    link.write(0xC41, 1, 0x40 | 2 << 3 | 1);  // writes three, from 1A0 on
    CHECK(link.read(0xC41, 1) == (4 | 2 << 3 | 1));
    CHECK(radio.read(0x1A0) == 0x11 && radio.read(0x1A1) == 0x22 && radio.read(0x1A2) == 0x33 && !radio.read(0x1A3));
    radio.write(0x0A3, 0x55);
    link.write(0xC40, 1, 0xA2);
    link.write(0xC41, 1, 0xC0 | 1 << 3);  // reads two, from A2 on
    CHECK(link.read(0xC41, 1) & 4 && link.read(0xC44, 4) == 0x4433'5500);
}

TEST(radio_bluetooth_link_keeps_its_settings) {
    Around around;
    BluetoothRadio radio(around.wires);
    BluetoothLink link(around.wires, radio);
    link.write(0x010, 4, 0xC000'1234);
    link.write(0x003, 1, 0x0E);
    link.write(0x006, 1, 1);
    CHECK(link.read(0x010, 4) == 0xC000'1234 && link.read(0x012, 2) == 0xC000 && link.read(0x013, 1) == 0xC0);
    CHECK(link.read(0x002, 2) == 0x0E00 && link.read(0x006, 2) == 1);
    link.write(0x030, 2, 0x1F);
    CHECK(link.read(0x030, 2) == 0 && link.read(0x020, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { link.read(0x034, 2); }));
    CHECK(throws<UnmappedOffset>([&] { link.write(0x808, 2, 1); }));
    CHECK(!around.diag.stopped());
    link.write(0x120, 2, 4);  // that one is a connection's
    CHECK(around.diag.stopped());
    link.reset();
    CHECK(link.read(0x010, 4) == 0);
}

TEST(radio_mac_keeps_its_settings) {
    Around around;
    Bus bus;
    RadioMac mac(around.wires, bus, {});
    mac.write(0x254, 4, 5);
    CHECK(mac.read(0x258, 4) == 5);
    CHECK(mac.read(0x658, 4) == 0);
    mac.write(0x650, 4, 3);
    mac.write(0x658, 4, 0);
    CHECK(mac.read(0x658, 4) == 0x30);

    mac.write(0x314, 4, 0x33221100);
    mac.write(0x318, 4, 0x5544);
    mac.write(0x310, 4, 0x4C1);
    mac.write(0x314, 4, 0);
    mac.write(0x318, 4, 0);
    mac.write(0x310, 4, 0x2C0);  // another one
    CHECK(mac.read(0x310, 4) == 0 && mac.read(0x314, 4) == 0);
    mac.write(0x310, 4, 0x2C1);
    CHECK(mac.read(0x314, 4) == 0x33221100 && mac.read(0x318, 4) == 0x5544);

    mac.write(0x604, 4, 2);
    mac.write(0x600, 4, 0xFFFFFFFF);
    CHECK(mac.read(0x604, 4) == 2 && mac.read(0x600, 4) == 0xFFFFFFFF);
    around.scheduler.advance(1 * kUs);
    CHECK(mac.read(0x604, 4) == 3 && mac.read(0x600, 4) == 0);
    around.scheduler.advance(9 * kUs);
    mac.write(0x600, 4, 5);  // back
    CHECK(mac.read(0x604, 4) == 3 && mac.read(0x600, 4) == 5);
    mac.write(0x52C, 4, 0x1234'5678);
    CHECK(mac.read(0x52C, 2) == 0x5678 && mac.read(0x52E, 2) == 0x1234 && mac.read(0x52D, 1) == 0x56);
    mac.write(0x52D, 1, 0xFFAB);
    CHECK(mac.read(0x52C, 4) == 0x1234'AB78);
    CHECK(throws<UnmappedOffset>([&] { mac.read(0x00C, 4); }));
}

// ---------------------------------------------------------------- the whole chip

// A ROM of ours: it takes one packet for address 0 at Wi-Fi's port 0, says again that it is ready, and begins there.
const std::initializer_list<std::uint32_t> kRom = {
    0xEE111F10,  // 00  mrc p15, 0, r1, c1, c0, 0
    0xE3C11A02,  // 04  bic r1, r1, #0x2000     the vectors are the program's
    0xEE011F10,  // 08  mcr p15, 0, r1, c1, c0, 0
    0xE59F0030,  // 0C  ldr r0, =0x80000100
    0xE3A01000,  // 10  mov r1, #0
    0xE5801044,  // 14  str r1, [r0, #0x44]
    0xE3A01C02,  // 18  mov r1, #0x200          so much it wants
    0xE5801040,  // 1C  str r1, [r0, #0x40]
    0xE3A02009,  // 20  mov r2, #9
    0xE5C02030,  // 24  strb r2, [r0, #0x30]
    0xE5D01038,  // 28  ldrb r1, [r0, #0x38]
    0xE3110001,  // 2C  tst r1, #1
    0x0AFFFFFC,  // 30  beq 28
    0xE3A01000,  // 34  mov r1, #0
    0xE5C01038,  // 38  strb r1, [r0, #0x38]
    0xE5C02030,  // 3C  strb r2, [r0, #0x30]
    0xE3A0F000,  // 40  mov pc, #0
    0x80000100};

Bytes rom() {
    Bytes out = words(kRom);
    out.resize(RadioChip::kRomSize);
    return out;
}

struct Rig {
    Diagnostics diag;
    Scheduler scheduler;
    std::unique_ptr<RadioChip> chip;
    bool asks = false;

    Rig() {
        chip = std::make_unique<RadioChip>(rom(), diag,
                                           RadioChip::Console{scheduler, [this] { return scheduler.now(); }, [] {}, 1});
        chip->on_interrupt = [this](bool level) { asks = level; };
        chip->set_power(true);
    }
    unsigned r(unsigned function, unsigned at) const {
        SdifCard::Reply reply;
        CHECK(chip->command(52, function << 28 | at << 9, reply));
        return reply.word & 0xFF;
    }
    void w(unsigned function, unsigned at, unsigned value) const {
        SdifCard::Reply reply;
        CHECK(chip->command(52, 1u << 31 | function << 28 | at << 9 | value, reply));
    }
    void put(unsigned function, unsigned at, Bytes data) const {
        data.resize((data.size() + 255) / 256 * 256);
        SdifCard::Reply reply;
        const auto blocks = static_cast<std::uint32_t>(data.size() / 256);
        CHECK(chip->command(53, 1u << 31 | function << 28 | 1u << 27 | at << 9 | blocks, reply));
        CHECK(reply.wants == data.size());
        chip->take(data);
    }
    Bytes get(unsigned function, unsigned at, unsigned blocks) const {
        SdifCard::Reply reply;
        CHECK(chip->command(53, function << 28 | 1u << 27 | at << 9 | blocks, reply));
        return reply.data;
    }
    void wake() const {
        SdifCard::Reply reply;
        CHECK(chip->command(5, 0, reply) && chip->command(3, 0, reply) && chip->command(7, 0x10000, reply));
        w(0, 0x111, 1);  // blocks of 256
        w(0, 0x02, 2);
        w(0, 0x04, 3);
    }
    unsigned wanted() {
        scheduler.advance(10 * kUs);
        CHECK(r(1, 0x30) == 9);
        return r(1, 0x40) | r(1, 0x41) << 8;
    }
    void start(Bytes program) {
        CHECK(wanted() == 512);
        program.resize(512);
        put(1, 0x10000, program);
        CHECK(r(1, 0x30) == 8);
    }
};

// Takes a packet at port 0, adds 1 to its third word and gives it back. In between it sleeps.
const std::initializer_list<std::uint32_t> kEcho = {
    0xEA000006,  // 00  b 20
    0,          0,          0,          0,     0,
    0xEA000011,  // 18  b 64
    0,
    0xE59F007C,  // 20  ldr r0, =0x80000100
    0xE59F107C,  // 24  ldr r1, =0xC0000000
    0xE59F207C,  // 28  ldr r2, =0x80002800
    0xE5801044,  // 2C  str r1, [r0, #0x44]     the packets from the kernel go there
    0xE5801040,  // 30  str r1, [r0, #0x40]     and come from there
    0xE3A03007,  // 34  mov r3, #7
    0xE5C03034,  // 38  strb r3, [r0, #0x34]    it wants to know all that the kernel does
    0xE3A03C01,  // 3C  mov r3, #0x100
    0xE5823008,  // 40  str r3, [r2, #8]        by line 8
    0xE59F3064,  // 44  ldr r3, =0xFEDC
    0xE1C036B0,  // 48  strh r3, [r0, #0x60]    "the program runs"
    0xE3A03001,  // 4C  mov r3, #1
    0xE1C030B6,  // 50  strh r3, [r0, #6]       port 0 is free
    0xE5C03030,  // 54  strb r3, [r0, #0x30]
    0xE321F013,  // 58  msr cpsr_c, #0x13       interrupts on
    0xEE070F90,  // 5C  mcr p15, 0, r0, c7, c0, 4
    0xEAFFFFFD,  // 60  b 5C
    0xE5D04038,  // 64  ldrb r4, [r0, #0x38]    what the kernel has done
    0xE1E05004,  // 68  mvn r5, r4
    0xE5C05038,  // 6C  strb r5, [r0, #0x38]
    0xE3140001,  // 70  tst r4, #1              has it written?
    0x025EF004,  // 74  subseq pc, lr, #4
    0xE5914008,  // 78  ldr r4, [r1, #8]
    0xE2844001,  // 7C  add r4, r4, #1
    0xE5814008,  // 80  str r4, [r1, #8]
    0xE3A04010,  // 84  mov r4, #16
    0xE1C040B8,  // 88  strh r4, [r0, #8]       so long is the answer
    0xE3A04001,  // 8C  mov r4, #1
    0xE1C040B4,  // 90  strh r4, [r0, #4]       it waits at port 0
    0xE1C040B6,  // 94  strh r4, [r0, #6]       which is free again too
    0xE3A04003,  // 98  mov r4, #3
    0xE5C04030,  // 9C  strb r4, [r0, #0x30]
    0xE25EF004,  // A0  subs pc, lr, #4
    0x80000100, 0xC0000000, 0x80002800, 0xFEDC};

// Sleeps for 201 us, and then says that there is something to read.
const std::initializer_list<std::uint32_t> kAlarm = {0xE59F003C,  // 00  ldr r0, =0x80000100
                                                     0xE59F103C,  // 04  ldr r1, =0x80003000
                                                     0xE59F203C,  // 08  ldr r2, =0x80002800
                                                     0xE3A03007,  // 0C  mov r3, #7
                                                     0xE5813030,  // 10  str r3, [r1, #0x30]     a count is 1 us
                                                     0xE3A030C8,  // 14  mov r3, #200
                                                     0xE5813004,  // 18  str r3, [r1, #4]
                                                     0xE3A03002,  // 1C  mov r3, #2
                                                     0xE5813028,  // 20  str r3, [r1, #0x28]
                                                     0xE3A03020,  // 24  mov r3, #0x20
                                                     0xE5823008,  // 28  str r3, [r2, #8]        line 5
                                                     0xE3A030A0,  // 2C  mov r3, #0xA0
                                                     0xE5813010,  // 30  str r3, [r1, #0x10]
                                                     0xEE070F90,  // 34  mcr p15, 0, r0, c7, c0, 4
                                                     0xE3A03002,  // 38  mov r3, #2
                                                     0xE5C03030,  // 3C  strb r3, [r0, #0x30]
                                                     0xEAFFFFFE,  // 40  b .
                                                     0x80000100, 0x80003000, 0x80002800};
constexpr Addr kWifi = 0x8000'0100, kPackets = 0xC000'0000;

TEST(radio_chip_runs_a_program) {
    Rig rig;
    rig.wake();
    rig.start(words(kEcho));
    CHECK(rig.r(1, 0x60) == 0);
    rig.w(1, 2, 3);  // the kernel wants to know of both
    rig.scheduler.advance(50 * kUs);
    CHECK(rig.r(1, 0x60) == 0xDC && rig.r(1, 0x61) == 0xFE && rig.chip->cpu().sleeping());
    CHECK(rig.asks && rig.r(1, 3) == 2 && !rig.asks);  // it may write, and reading that ends the interrupt
    CHECK(rig.r(1, 6) == 1 && rig.r(1, 4) == 0);

    for (const std::uint32_t number : {41u, 0xFFFFFFFFu}) {
        rig.put(1, 0x10000, words({16, 0x12345678, number, 99}));
        CHECK(rig.r(1, 6) == 0 && !rig.asks);
        rig.scheduler.advance(50 * kUs);
        CHECK(rig.asks && rig.r(1, 3) == 3 && rig.r(1, 4) == 1 && rig.r(1, 6) == 1 && rig.r(1, 8) == 16);
        Bytes answer = rig.get(1, 0x10000, 1);
        answer.resize(16);
        CHECK(answer == words({16, 0x12345678, number + 1, 99}) && rig.r(1, 4) == 0);
        rig.scheduler.advance(50 * kUs);
    }
    CHECK(rig.scheduler.events() == 0);  // it sleeps, and nothing is to come
    CHECK(!rig.diag.stopped());
}

TEST(radio_chip_says_what_it_is) {
    const Rig rig;
    rig.wake();
    Bus& bus = rig.chip->bus();
    CHECK(bus.write(0x80000802, 1, 0xDF) && bus.write(0x80000880, 4, 0x02DF0420));  // as the ROM does it
    std::uint32_t value = 0;
    CHECK(bus.read(0x80000800, 4, value) && value == 0x00DF0000);
    const auto described = [&](unsigned function, unsigned at) {
        return rig.r(0, (rig.r(0, function << 8 | 9) | rig.r(0, function << 8 | 10) << 8) + at);
    };
    CHECK(described(0, 2) == 0xDF && described(1, 0) == 0x20 && described(1, 2) == 0xDF && described(1, 3) == 2);
    CHECK(rig.r(1, 0x5C) == 0x40 && rig.r(1, 0x7A) == 1);  // step B2; the packets' address
}

TEST(radio_chip_comes_by_itself) {
    Rig rig;
    rig.wake();
    rig.start(words(kAlarm));
    rig.w(1, 2, 1);
    rig.scheduler.advance(200 * kUs);
    CHECK(!rig.asks && rig.chip->cpu().sleeping());
    rig.scheduler.advance(30 * kUs);
    CHECK(rig.asks && !rig.chip->cpu().sleeping());
    const std::uint64_t before = rig.chip->instructions();
    rig.scheduler.advance(1 * kMs);
    CHECK(rig.chip->instructions() > before);

    rig.chip->set_power(false);
    SdifCard::Reply reply;
    CHECK(!rig.asks && rig.scheduler.events() == 0 && !rig.chip->command(5, 0, reply));
    rig.scheduler.advance(1 * kMs);
    rig.chip->set_power(true);  // without its program
    rig.wake();
    CHECK(rig.wanted() == 512 && !rig.diag.stopped());
}

// The kernel wakes a half of the chip before it asks it something.
TEST(radio_chip_is_woken_by_the_kernel) {
    constexpr Addr kEvents = 0x8000'208C;
    const Rig rig;
    rig.wake();
    Bus& bus = rig.chip->bus();
    std::uint32_t events = 0;
    rig.w(1, 0, 1);
    CHECK(bus.read(kEvents, 4, events) && events == 0);
    rig.w(1, 0, 2);
    CHECK(bus.read(kEvents, 4, events) && events == 1u << 20);
    CHECK(bus.write(kEvents, 4, ~(1u << 20)) && bus.read(kEvents, 4, events) && events == 0);
    rig.w(0, 0x02, 6);
    rig.w(2, 0, 2);
    CHECK(bus.read(kEvents, 4, events) && events == 1u << 21 && !rig.diag.stopped());
}

TEST(radio_chip_several_ports_at_once) {
    Rig rig;
    rig.wake();
    rig.start(words({0xEE070F90, 0xEAFFFFFD}));  // mcr p15, 0, r0, c7, c0, 4; b 0
    rig.scheduler.advance(10 * kUs);
    Bus& bus = rig.chip->bus();
    const auto buffer = [&](unsigned slot, unsigned window, unsigned port, Addr where) {
        CHECK(bus.write(kWifi + slot, 1, port) && bus.write(kWifi + window, 4, where));
    };
    // From the kernel: to port 15 and, as 0 is left out, to port 1
    buffer(0x49, 0x44, 15, kPackets);
    buffer(0x49, 0x44, 1, kPackets + 0x1000);
    CHECK(bus.write(kWifi + 6, 1, 0) && bus.write(kWifi + 7, 1, 0x80));  // as the program does it, in two halves
    CHECK(bus.write(kWifi + 6, 2, 0x0006));                              // one offer more, not instead
    Bytes two(768);
    wr32(two, 0, 300);  // two blocks
    wr32(two, 512, 20);
    wr32(two, 516, 0xABCD);
    rig.put(1, 0x1'1000 | 5 << 4 | 15, two);
    std::uint32_t value = 0;
    CHECK(bus.read(kPackets, 4, value) && value == 300);
    CHECK(bus.read(kPackets + 0x1004, 4, value) && value == 0xABCD);
    CHECK(bus.read(kWifi + 6, 2, value) && value == 4);  // port 2 is free still

    // To the kernel: from ports 1 and 2
    buffer(0x48, 0x40, 1, kPackets + 0x1000);
    buffer(0x48, 0x40, 2, kPackets);
    CHECK(bus.write(kWifi + 0x0A, 2, 20) && bus.write(kWifi + 0x0C, 2, 300) && bus.write(kWifi + 4, 2, 6));
    const Bytes both = rig.get(1, 0x1'1000 | 3 << 4 | 1, 3);
    CHECK(rd32(both, 0) == 20 && rd32(both, 4) == 0xABCD && rd32(both, 256) == 300 && rig.r(1, 4) == 0);
    CHECK(bus.write(kWifi + 6, 2, 0) && bus.read(kWifi + 6, 2, value) && value == 4);  // nothing is taken back
    CHECK(!rig.diag.stopped());

    // Port 0 may be offered in the card's status alone, as the other function has it.
    rig.w(0, 0x02, 6);
    rig.w(0, 0x211, 1);
    buffer(0x148, 0x140, 0, kPackets);
    CHECK(bus.write(kWifi + 0x130, 1, 2));
    CHECK(rd32(rig.get(2, 0x1'0000, 1), 0) == 300 && rig.r(2, 0x30) == 0 && !rig.diag.stopped());

    rig.get(1, 0x1'0001, 1);  // nothing waits there
    CHECK(rig.diag.stopped());
}

TEST(radio_chip_stops_at_what_is_not_there) {
    Rig rig;
    rig.wake();
    rig.start(words({0xE3A00102, 0xE5901080}));  // mov r0, #0x80000000; ldr r1, [r0, #0x80]
    rig.scheduler.advance(50 * kUs);
    CHECK(rig.diag.stopped() && rig.diag.report().detail.find("80000080") != std::string::npos);
    CHECK(throws<std::invalid_argument>(
        [&] { RadioChip(Bytes(100), rig.diag, {rig.scheduler, [] { return Picoseconds{0}; }, [] {}, 1}); }));
}

}  // namespace
}  // namespace vitaemu
