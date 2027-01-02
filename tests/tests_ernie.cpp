// The syscon's chip around its processor: storage, registers, timers, I2C, the flash
// library and the board, first by themselves and then under the real firmware.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <memory>
#include <numeric>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "core/bus.h"
#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "core/state.h"
#include "cpu/rl78/k0r.h"
#include "crypto/crypto.h"
#include "firmware/installer.h"
#include "firmware/keys.h"
#include "firmware/keys_page.h"
#include "firmware/syscon_update.h"
#include "hw/syscon/ernie_board.h"
#include "hw/syscon/flash_library.h"
#include "hw/syscon/k0r_adc.h"
#include "hw/syscon/k0r_host_link.h"
#include "hw/syscon/k0r_i2c.h"
#include "hw/syscon/k0r_interrupt_unit.h"
#include "hw/syscon/k0r_multiplier.h"
#include "hw/syscon/k0r_registers.h"
#include "hw/syscon/k0r_serial.h"
#include "hw/syscon/k0r_timers.h"
#include "hw/syscon/k0r_watchdog.h"
#include "hw/syscon/nvs_journal.h"
#include "hw/syscon/power_chips.h"
#include "machine/vita_machine.h"
#include "mep_asm.h"
#include "test_util.h"

namespace vitaemu {

namespace {

Bytes ramp(std::size_t n, unsigned first = 0) {
    Bytes b(n);
    for (std::size_t i = 0; i < n; ++i)
        b[i] = static_cast<std::uint8_t>(first + i + i / 251);
    return b;
}
Bytes part(ByteSpan data, std::size_t offset, std::size_t size) {
    const ByteSpan s = sub(data, offset, size);
    return {s.begin(), s.end()};
}
bool erased(ByteSpan data) {
    return std::ranges::all_of(data, [](std::uint8_t b) { return b == 0xFF; });
}
// Times of the emulation, as the lines that are printed have them
double in_ms(Picoseconds t) { return static_cast<double>(t) / 1e9; }
double in_s(Picoseconds t) { return static_cast<double>(t) / 1e12; }

// --- storage -------------------------------------------------------------------------

TEST(nvs_journal_layout) {
    const Bytes nvs = ramp(0xB60, 7);
    const Bytes j = make_nvs_journal(nvs);
    CHECK(j.size() == 0x4000);
    CHECK(rd32(j, 0) == 0x55555500 && rd32(j, 0x400) == 0x55555555 && rd32(j, 0x800) == 0x55555555 &&
          rd32(j, 0xC00) == 0x55555555);
    for (std::size_t block = 0; block < 16; ++block) {
        CHECK(rd32(j, block * 0x400 + 4) == 0xFFFFFFFF);
        if (block < 4) {
            CHECK(j[block * 0x400 + 0x3E8] == 2 && erased(sub(j, block * 0x400 + 0x3E9, 0x17)));
        } else {
            CHECK(rd32(j, block * 0x400) == (block < 8 ? 0xFFFFFFFF : 0xAAAAAAAA));
            CHECK(erased(sub(j, block * 0x400 + 8, 0x3F8)));
        }
    }
    CHECK(j[8] == nvs[0] && j[0x3E7] == nvs[0x3DF] && j[0x408] == nvs[0x3E0]);
    CHECK(j[0x800 + 8 + 0xB5F - 2 * 0x3E0] == nvs[0xB5F]);
    CHECK(erased(sub(j, 0x800 + 8 + 0xB60 - 2 * 0x3E0, 0x3E0 - (0xB60 - 2 * 0x3E0))) && erased(sub(j, 0xC08, 0x3E0)));
    CHECK(throws<FormatError>([] { (void)make_nvs_journal(Bytes(0xB5F)); }));
    CHECK(throws<FormatError>([] { (void)make_nvs_journal(Bytes(0xB61)); }));
    CHECK(throws<FormatError>([] { (void)make_nvs_journal(Bytes(0xB60), Bytes(0x3F)); }));
    Bytes with_own = nvs;
    with_own.resize(kNvsStoreSize, 0xFF);
    const Bytes own = ramp(0x40, 99);
    std::ranges::copy(own, with_own.begin() + 0xF40);
    CHECK(read_nvs_journal(make_nvs_journal(nvs, own)) == with_own);
}

TEST(nvs_journal_reads_back) {
    const Bytes nvs = ramp(0xB60, 7);
    Bytes want = nvs;
    want.resize(kNvsStoreSize, 0xFF);
    Bytes j = make_nvs_journal(nvs);
    CHECK(read_nvs_journal(j) == want);
    const auto entry = [&](std::size_t block, std::size_t n, unsigned record, std::uint8_t fill, bool written) {
        const std::size_t at = block * 0x400 + 8 + n * 40;
        wr16(j, at, static_cast<std::uint16_t>(record));
        std::ranges::fill(std::span(j).subspan(at + 4, 32), fill);
        if (written)
            wr32(j, at + 36, 0xFF00FFFF);
    };
    entry(8, 0, 5, 0x11, true);
    entry(8, 1, 122, 0x22, true);
    entry(9, 0, 5, 0x33, true);
    entry(9, 1, 5, 0x44, false);
    std::fill_n(want.begin() + 5 * 32, 32, std::uint8_t{0x33});
    std::fill_n(want.begin() + 122 * 32, 32, std::uint8_t{0x22});
    CHECK(read_nvs_journal(j) == want);

    Bytes broken = j;
    std::fill_n(broken.begin() + 0x800, 0x400, std::uint8_t{0xFF});
    CHECK(throws<FormatError>([&] { (void)read_nvs_journal(broken); }));
    broken = j;
    wr32(broken, 9 * 0x400, 0x55555555);
    CHECK(throws<FormatError>([&] { (void)read_nvs_journal(broken); }));
    CHECK(throws<FormatError>([] { (void)read_nvs_journal(Bytes(0x3FFF)); }));
}

// The first handhelds' board has three data blocks, and its changes begin earlier.
TEST(nvs_journal_handheld) {
    const Bytes nvs = ramp(0xB60, 7);
    const Bytes own = ramp(0x40, 99);
    Bytes j = make_nvs_journal(nvs, own, kHandheldNvs);
    CHECK(j.size() == 0x4000);
    for (std::size_t block = 0; block < 16; ++block) {
        CHECK(rd32(j, block * 0x400) == (block == 0  ? 0x55555500
                                         : block < 3 ? 0x55555555
                                         : block < 6 ? 0xFFFFFFFF
                                                     : 0xAAAAAAAA));
    }
    Bytes want = nvs;
    want.insert(want.end(), own.begin(), own.end());
    CHECK(want.size() == kHandheldNvs.store_size && read_nvs_journal(j, kHandheldNvs) == want);
    wr16(j, 6 * 0x400 + 8, 0x5B);  // the syscon's own first record
    std::fill_n(j.begin() + 6 * 0x400 + 12, 32, std::uint8_t{0x33});
    wr32(j, 6 * 0x400 + 8 + 36, 0xFF00FFFF);
    std::fill_n(want.begin() + 0xB60, 32, std::uint8_t{0x33});
    CHECK(read_nvs_journal(j, kHandheldNvs) == want);
    CHECK(throws<FormatError>([&] { static_cast<void>(read_nvs_journal(j)); }));  // it is not a kit's
    Bytes flash(0x40000, 0xFF);
    wr32(flash, 0xF00, 0x00406000);
    CHECK(&nvs_layout_of(flash) == &kHandheldNvs);
    wr32(flash, 0xF00, 0x00703030);  // a PS TV's
    CHECK(&nvs_layout_of(flash) == &kHandheldNvs);
    wr32(flash, 0xF00, 0x00416000);
    CHECK(&nvs_layout_of(flash) == &kKitNvs);
}

TEST(kept_ram_layout) {
    const Bytes pad = ramp(0x100, 3);
    const Bytes kept = make_kept_ram(pad);
    CHECK(kept.size() == 0x10E && rd16(kept, 0) == 0xA55A);
    CHECK(std::equal(pad.begin(), pad.end(), kept.begin() + 0x0E));
    CHECK(std::all_of(kept.begin() + 4, kept.begin() + 0x0E, [](std::uint8_t b) { return b == 0; }));
    CHECK(rd16(kept, 2) == ((0xFFFF - std::accumulate(kept.begin() + 4, kept.begin() + 0x100, 0u)) & 0xFFFF));
    CHECK(throws<FormatError>([] { (void)make_kept_ram(Bytes(0xFF)); }));

    const Bytes went_on = make_kept_ram(pad, 0x01020304);
    CHECK(went_on[4] == 0x10 && rd32(went_on, 6) == 0x01020304 && rd32(went_on, 10) == 0);
    CHECK(rd16(went_on, 2) == ((0xFFFF - std::accumulate(went_on.begin() + 4, went_on.begin() + 0x100, 0u)) & 0xFFFF));
}

// --- registers and interrupts ----------------------------------------------------------

// The table on a bus, with the interrupt unit and a clock, and no processor.
struct ChipRig {
    Diagnostics diag;
    std::vector<std::string> trace;
    K0rRegisters registers{diag};
    int holds = 0;
    K0rInterruptUnit unit{registers, [this] { ++holds; }};
    Scheduler scheduler;
    Bus bus;

    ChipRig() {
        diag.enable(Channel::Syscon, true);
        diag.set_sink([this](const std::string& line) { trace.push_back(line); });
        registers.map(bus);
    }
    ChipRig(const ChipRig&) = delete;
    ChipRig& operator=(const ChipRig&) = delete;
    ChipRig(ChipRig&&) = delete;
    ChipRig& operator=(ChipRig&&) = delete;
    ~ChipRig() = default;
    std::uint32_t r(std::uint32_t addr, unsigned size = 1) {
        std::uint32_t v = 0;
        CHECK(bus.read(addr, size, v));
        return v;
    }
    void w(std::uint32_t addr, std::uint32_t v, unsigned size = 1) { CHECK(bus.write(addr, size, v)); }
    bool readable(std::uint32_t addr, unsigned size = 1) {
        std::uint32_t v = 0;
        return bus.read(addr, size, v);
    }
    bool requested(std::uint16_t vector) const {
        const unsigned bit = (vector - 4u) / 2;
        const std::uint32_t words[] = {0xFFFE0, 0xFFFE2, 0xFFFD0};
        return registers.value(words[bit / 16]) >> bit % 16 & 1;
    }
};

TEST(k0r_register_table) {
    ChipRig rig;
    std::vector<std::pair<unsigned, unsigned>> seen;
    rig.registers.add(0xF0190,
                      {.name = "WORD", .size = 2, .reset = 0x1234, .write = [&](std::uint16_t v, std::uint16_t old) {
                           seen.emplace_back(v, old);
                       }});
    rig.registers.add(0xF0192, {.name = "LOW"});
    rig.registers.add(0xF0193, {.name = "HIGH"});
    rig.registers.add(0xF0194, {.name = "HIDDEN", .readable = false});
    rig.registers.add(0xF0196, {.name = "WHOLE", .size = 2, .whole = true});
    rig.registers.add(0xF0198, {.name = "LIVE", .read = [] { return std::uint16_t{0x77}; }});
    CHECK(rig.r(0xF0190, 2) == 0x1234 && rig.r(0xF0190) == 0x34 && rig.r(0xF0191) == 0x12);
    rig.w(0xF0190, 0xABCD, 2);
    rig.w(0xF0191, 0x55);
    rig.w(0xF0190, 0x66);
    CHECK((seen == std::vector<std::pair<unsigned, unsigned>>{{0xABCD, 0x1234}, {0x55CD, 0xABCD}, {0x5566, 0x55CD}}));
    CHECK(rig.registers.value(0xF0190) == 0x5566);
    const std::uint16_t& stored = rig.registers.stored(0xF0190);
    CHECK(stored == 0x5566 && throws<std::logic_error>([&] { (void)rig.registers.stored(0xF0500); }));
    CHECK(!rig.readable(0xF0192, 2) && !rig.bus.write(0xF0192, 2, 0) && !rig.readable(0xF0191, 2));
    CHECK(!rig.readable(0xF0194) && rig.bus.write(0xF0194, 1, 5));
    CHECK(!rig.readable(0xF0196) && !rig.bus.write(0xF0197, 1, 0) && rig.readable(0xF0196, 2));
    rig.w(0xF0198, 5);
    CHECK(rig.r(0xF0198) == 0x77 && rig.registers.value(0xF0198) == 5);
    CHECK(!rig.readable(0xF0500) && !rig.bus.write(0xFFF0A, 1, 0));

    // One of its bytes has a use of its own, and the word is still there as a whole.
    std::vector<std::uint8_t> sent;
    bool told = false;
    rig.registers.add(0xF019A, {.name = "SHARED",
                                .size = 2,
                                .reset = 0x1122,
                                .write = [&](std::uint16_t, std::uint16_t) { told = true; },
                                .whole = true,
                                .read_low = [] { return std::uint8_t{0x99}; },
                                .write_low = [&](std::uint8_t v) { sent.push_back(v); }});
    CHECK(rig.r(0xF019A) == 0x99 && rig.r(0xF019A, 2) == 0x1122 && !rig.readable(0xF019B));
    rig.w(0xF019A, 0x44);
    CHECK(sent == std::vector<std::uint8_t>{0x44} && !told && rig.r(0xF019A, 2) == 0x1122 &&
          !rig.bus.write(0xF019B, 1, 0));
    rig.w(0xF019A, 0x3344, 2);
    CHECK(told && sent.size() == 1 && rig.registers.value(0xF019A) == 0x3344);
    // A word that is worked out, by its bytes; and what a device stores tells nobody.
    rig.registers.add(0xF019C, {.name = "WORKED OUT", .size = 2, .read = [] { return std::uint16_t{0xBEEF}; }});
    CHECK(rig.r(0xF019C) == 0xEF && rig.r(0xF019D) == 0xBE && rig.r(0xF019C, 2) == 0xBEEF);
    told = false;
    rig.registers.set(0xF019A, 0x5566);
    CHECK(!told && rig.r(0xF019A, 2) == 0x5566);
    CHECK(throws<std::logic_error>([&] { (void)rig.registers.value(0xF0500); }) &&
          throws<std::logic_error>([&] { rig.registers.set(0xF0500, 1); }));
    CHECK(throws<std::logic_error>([&] { rig.registers.add(0xF0600, {.name = "THREE", .size = 3}); }));
    CHECK(throws<std::logic_error>([&] { rig.registers.add(0xF0191, {.name = "AGAIN"}); }));
    CHECK(throws<std::logic_error>([&] { rig.registers.add(0xF0501, {.name = "ODD", .size = 2}); }));
    CHECK(throws<std::logic_error>([&] { rig.registers.add(0xF1000, {.name = "OUTSIDE"}); }));
    rig.w(0xF0191, 0x13);
    CHECK(stored == 0x1366);
    rig.registers.set(0xF0190, 0x2468);
    CHECK(stored == 0x2468);
    rig.registers.unsupported(0xF0196, "why");
    CHECK(rig.diag.report().kind == "unsupported register use" && rig.diag.report().detail == "WHOLE: why");
}

TEST(k0r_interrupt_registers) {
    ChipRig rig;
    rig.unit.request(0x56);
    CHECK(rig.r(0xFFFD1) == 2 && !rig.unit.pending() && !rig.unit.highest());
    CHECK(rig.holds == 0);
    rig.w(0xFFFD5, 0xFD);
    CHECK(rig.holds == 1);
    CHECK(rig.unit.pending() && rig.unit.highest()->vector == 0x56 && rig.unit.highest()->level == 3);
    rig.w(0xFFFD8, 0xFDFF, 2);
    CHECK(rig.unit.highest()->level == 2);
    rig.w(0xFFFE4, 0, 2);
    rig.w(0xFFFE6, 0, 2);
    rig.unit.request(0x2A);
    CHECK(rig.unit.highest()->vector == 0x56);  // 0x2A is at level 3
    const unsigned bit = (0x2A - 4) / 2 - 16;
    rig.w(0xFFFEA, 0xFFFF & ~(1u << bit), 2);
    CHECK(rig.unit.highest()->vector == 0x2A && rig.unit.highest()->level == 2);
    rig.w(0xFFFEE, 0xFFFF & ~(1u << bit), 2);
    CHECK(rig.unit.highest()->level == 0);
    rig.unit.accept(0x2A);
    CHECK(rig.unit.highest()->vector == 0x56 && !rig.requested(0x2A));
    const int before = rig.holds;
    rig.w(0xFFFD1, 0);
    CHECK(!rig.unit.pending() && rig.holds == before + 1);
    rig.w(0xFFFE0, 4);  // a request made by writing
    CHECK(rig.unit.highest()->vector == 0x08);
    CHECK(rig.r(0xFFFE0, 2) == 4 && rig.holds == before + 2);
    CHECK(throws<std::logic_error>([&] { rig.unit.request(0x64); }));
    CHECK(throws<std::logic_error>([&] { rig.unit.request(0x09); }));
}

TEST(k0r_pin_edges) {
    ChipRig rig;
    rig.unit.pin_edge(1, true);
    rig.unit.pin_edge(1, false);
    CHECK(!rig.requested(0x0A));
    rig.w(0xFFF39, 2);
    rig.unit.pin_edge(1, true);
    CHECK(!rig.requested(0x0A));
    rig.unit.pin_edge(1, false);
    CHECK(rig.requested(0x0A));
    rig.w(0xFFFE0, 0, 2);
    rig.w(0xFFF39, 0);
    rig.w(0xFFF38, 0x22);
    rig.unit.pin_edge(1, false);
    CHECK(!rig.requested(0x0A));
    rig.unit.pin_edge(1, true);
    rig.unit.pin_edge(5, true);
    CHECK(rig.requested(0x0A) && rig.requested(0x12));
    rig.w(0xFFFE0, 0, 2);
    rig.w(0xFFF3B, 0x20);
    rig.unit.pin_edge(13, true);
    CHECK(!rig.requested(0x22));
    rig.unit.pin_edge(13, false);
    CHECK(rig.requested(0x22) && !rig.requested(0x0A));
}

// --- timers and I2C --------------------------------------------------------------------

struct DeviceRig : ChipRig {
    K0rTimers timers{registers, unit, scheduler, diag};
    K0rRtc rtc{registers, unit, scheduler, diag};
    K0rI2c i2c{registers, unit, scheduler, diag};

    // Moves on by this many clocks and says how often the vector was requested.
    int count(std::uint16_t vector, std::uint64_t clocks) {
        int n = 0;
        const Picoseconds end = scheduler.now() + clocks * kK0rClock;
        while (scheduler.now() < end) {
            const Picoseconds next = scheduler.until_next_event();
            scheduler.advance(std::min(next, end - scheduler.now()));
            n += requested(vector);
            unit.accept(vector);
        }
        return n;
    }
    bool stopped_at(const char* name) {
        return diag.stopped() && diag.report().detail.starts_with(std::string(name) + ": ");
    }
};

TEST(k0r_timer_repeats) {
    DeviceRig rig;
    rig.w(0xF01DE, 0xF0, 2);
    rig.w(0xF01C8, 0, 2);
    rig.w(0xFFF70, 0x7D00, 2);
    rig.w(0xF01DA, 1, 2);
    CHECK(rig.r(0xF01DA, 2) == 0 && rig.r(0xF01C0, 2) == 0x7D00);
    CHECK(rig.count(0x56, 100) == 0 && rig.r(0xF01C0, 2) == 0x7C9C);
    CHECK(rig.count(0x56, 31'900) == 0);
    CHECK(rig.count(0x56, 1) == 1);
    CHECK(rig.count(0x56, 32'000) == 0 && rig.count(0x56, 1) == 1);
    CHECK(rig.count(0x56, 32'001 * 10) == 10 && !rig.diag.stopped());
}

TEST(k0r_timer_counts_once) {
    DeviceRig rig;
    rig.w(0xF01B6, 0x80, 2);
    rig.w(0xF0196, 0x8008, 2);
    rig.w(0xFFF66, 0, 2);
    rig.w(0xF01B2, 8, 2);
    CHECK(rig.count(0x32, 255) == 0 && rig.count(0x32, 1) == 1 && rig.count(0x32, 1'000'000) == 0);
    rig.w(0xFFF66, 9, 2);
    rig.w(0xF01B2, 8, 2);
    CHECK(rig.count(0x32, 2'559) == 0 && rig.count(0x32, 1) == 1 && rig.count(0x32, 1'000'000) == 0);
}

TEST(k0r_timer_stop_and_restart) {
    DeviceRig rig;
    rig.w(0xF0196, 8, 2);
    rig.w(0xFFF66, 99, 2);
    rig.w(0xF01B2, 8, 2);
    CHECK(rig.count(0x32, 50) == 0);
    rig.w(0xF01B4, 8, 2);
    CHECK(rig.count(0x32, 10'000) == 0);
    rig.w(0xF01B2, 8, 2);
    CHECK(rig.count(0x32, 50) == 0);
    rig.w(0xF01B2, 8, 2);
    CHECK(rig.count(0x32, 99) == 0 && rig.count(0x32, 1) == 1 && rig.count(0x32, 10'000) == 0);

    rig.w(0xFFF64, 99, 2);  // TM02 repeats
    rig.w(0xF01B2, 4, 2);
    CHECK(rig.count(0x30, 50) == 0);
    rig.w(0xFFF64, 9, 2);
    CHECK(rig.count(0x30, 49) == 0 && rig.count(0x30, 1) == 1 && rig.count(0x30, 100) == 10);
}

// TM01 and TM04, each with its own registers, divider and interrupt, and neither moves another.
TEST(k0r_timer_channels_1_and_4) {
    struct {
        std::uint32_t tcr, tmr, tdr;
        std::uint16_t vector;
        std::uint32_t bit;
    } const channels[] = {{0xF0182, 0xF0192, 0xFFF1A, 0x2E, 2}, {0xF0188, 0xF0198, 0xFFF68, 0x42, 0x10}};
    for (const auto& c : channels) {
        DeviceRig rig;
        rig.w(0xF01B6, 0x31, 2);  // the first clock is a half of the chip's, the second an eighth
        CHECK(rig.r(c.tcr, 2) == 0xFFFF && rig.r(c.tmr, 2) == 0 && rig.r(c.tdr, 2) == 0);
        rig.w(c.tdr, 99, 2);
        rig.w(0xF01B2, c.bit, 2);
        CHECK(rig.r(c.tcr, 2) == 99 && rig.count(c.vector, 60) == 0 && rig.r(c.tcr, 2) == 69);
        CHECK(rig.count(c.vector, 139) == 0 && rig.count(c.vector, 1) == 1 && rig.count(c.vector, 2'000) == 10);
        rig.w(c.tmr, 0x8000, 2);  // at its next start, in the other clock
        rig.w(0xF01B2, c.bit, 2);
        CHECK(rig.count(c.vector, 799) == 0 && rig.count(c.vector, 1) == 1 && rig.count(c.vector, 800) == 1);
        rig.w(c.tmr, 0x8008, 2);  // once
        rig.w(0xF01B2, c.bit, 2);
        CHECK(rig.count(c.vector, 799) == 0 && rig.count(c.vector, 1) == 1 && rig.count(c.vector, 10'000) == 0 &&
              rig.r(c.tcr, 2) == 0xFFFF);
        rig.w(0xF01B2, c.bit, 2);
        CHECK(rig.count(c.vector, 400) == 0);
        rig.w(0xF01B4, c.bit, 2);
        CHECK(rig.count(c.vector, 10'000) == 0 && rig.r(c.tcr, 2) == 49);
        for (const unsigned other : {0x2Eu, 0x30u, 0x32u, 0x42u, 0x56u})
            CHECK(!rig.requested(static_cast<std::uint16_t>(other)));
        CHECK(!rig.diag.stopped());
    }
    // Both beside TM03, started and stopped with one write.
    DeviceRig rig;
    rig.w(0xFFF1A, 9, 2);
    rig.w(0xFFF66, 19, 2);
    rig.w(0xFFF68, 39, 2);
    rig.w(0xF01B2, 0x1A, 2);
    rig.scheduler.advance(10 * kK0rClock);
    CHECK(rig.requested(0x2E) && !rig.requested(0x32) && !rig.requested(0x42));
    rig.scheduler.advance(10 * kK0rClock);
    CHECK(rig.requested(0x32) && !rig.requested(0x42));
    rig.w(0xF01B4, 0x12, 2);
    rig.unit.accept(0x2E);
    rig.unit.accept(0x32);
    rig.scheduler.advance(100 * kK0rClock);
    CHECK(!rig.requested(0x2E) && rig.requested(0x32) && !rig.requested(0x42));
}

TEST(k0r_timer_refusals) {
    {
        DeviceRig rig;
        rig.w(0xF01B2, 1, 2);
        CHECK(rig.stopped_at("TS0"));
    }
    {
        DeviceRig rig;
        rig.w(0xF0196, 4, 2);
        rig.w(0xF01B2, 8, 2);
        CHECK(rig.stopped_at("TMR03"));
    }
    {
        DeviceRig rig;
        rig.w(0xF0194, 0x8001, 2);
        CHECK(!rig.diag.stopped());
        rig.w(0xF01B2, 4, 2);
        CHECK(rig.stopped_at("TMR02"));
    }
}

TEST(k0r_rtc) {
    DeviceRig rig;
    rig.w(0xFFF9D, 0x09);
    CHECK(rig.count(0x36, 8'000'000) == 0);
    rig.w(0xFFF9D, 0x89);
    CHECK(rig.count(0x36, 3'999'999) == 0 && rig.count(0x36, 1) == 1);
    rig.w(0xFFF9D, 0x89);  // again: it goes on as it was
    CHECK(rig.count(0x36, 12'000'000) == 3);
    rig.w(0xFFF9D, 0x09);
    CHECK(rig.count(0x36, 8'000'000) == 0);
    rig.w(0xFFF92, 0);
    CHECK(!rig.readable(0xFFF92) && !rig.diag.stopped());
    rig.w(0xFFF9E, 1);
    CHECK(rig.r(0xFFF9E) == 3);
    rig.w(0xFFF9D, 0x8A);
    CHECK(rig.stopped_at("RTCC0"));
}

// With an option byte of its own, started, and a time in microseconds.
struct WatchdogRig : DeviceRig {
    K0rWatchdog watchdog;

    explicit WatchdogRig(std::uint8_t option) : watchdog(registers, unit, scheduler, option) { watchdog.start(); }
    void pass(std::uint64_t us) { scheduler.advance(us * 1'000'000); }
    void feed() { w(0xFFFAB, 0xAC); }
    bool over() { return stopped_at("WDTE"); }
};

// 2 to so many counts of 240 kHz, in microseconds and rounded down.
TEST(k0r_watchdog_runs_out) {
    constexpr std::uint64_t kTimes[] = {4'266, 8'533, 17'066, 34'133, 136'533, 546'133, 1'092'266, 4'369'066};
    for (unsigned n = 0; n < std::size(kTimes); n++) {
        WatchdogRig rig(static_cast<std::uint8_t>(0x71 | n << 1));
        rig.pass(kTimes[n]);
        CHECK(!rig.diag.stopped() && rig.r(0xFFFAB) == 0x9A);
        rig.pass(1);
        CHECK(rig.over());

        WatchdogRig fed(static_cast<std::uint8_t>(0x71 | n << 1));
        for (unsigned times = 0; times < 5; times++) {
            fed.pass(kTimes[n] - 1);
            fed.feed();
        }
        fed.pass(kTimes[n]);
        CHECK(!fed.diag.stopped() && fed.r(0xFFFAB) == 0x9A);
        fed.pass(1);
        CHECK(fed.over());
    }
}

TEST(k0r_watchdog_off) {
    WatchdogRig rig(0x6E);
    CHECK(rig.r(0xFFFAB) == 0x1A && rig.scheduler.until_next_event() == UINT64_MAX);
    rig.pass(60'000'000);
    rig.feed();
    rig.pass(60'000'000);
    CHECK(!rig.diag.stopped() && rig.r(0xFFFAB) == 0x1A);
    rig.w(0xFFFAB, 0);
    CHECK(rig.over());
    CHECK(throws<FormatError>([] { WatchdogRig asleep(0x7E); }));
}

// It may be fed only in the last quarter, the last half or the last three quarters, but for the first time.
TEST(k0r_watchdog_window) {
    constexpr struct {
        std::uint8_t option;
        std::uint64_t closed;
    } kCases[] = {{0x11, 3'200}, {0x31, 2'134}, {0x51, 1'067}, {0x71, 0}};
    for (const auto& [option, closed] : kCases) {
        WatchdogRig rig(option);
        rig.feed();
        for (unsigned times = 0; times < 3; times++) {
            rig.pass(closed);
            rig.feed();
        }
        CHECK(!rig.diag.stopped());
        if (closed) {
            rig.pass(closed - 1);
            rig.feed();
            CHECK(rig.over());
        }
    }
}

TEST(k0r_watchdog_asks) {
    WatchdogRig rig(0xF1);
    rig.pass(3'199);
    CHECK(!rig.requested(0x04));
    rig.pass(1);
    CHECK(rig.requested(0x04));
    rig.unit.accept(0x04);
    rig.pass(1'000);
    CHECK(!rig.requested(0x04) && !rig.diag.stopped());  // once for each time it is fed
    rig.feed();
    rig.pass(3'199);
    CHECK(!rig.requested(0x04));
    rig.pass(1);
    CHECK(rig.requested(0x04));
    rig.pass(1'067);
    CHECK(rig.over());
}

// Put back into another chip it runs out, and asks before that, when it would have in the first.
TEST(k0r_watchdog_state) {
    constexpr std::uint8_t kOption = 0x91;  // closed for three quarters of its time
    WatchdogRig first(kOption);
    first.feed();
    first.pass(1'000);
    State out;
    out.scheduler(first.scheduler);
    first.watchdog.state(out);
    out.end(first.scheduler);
    const Bytes kept = out.take();

    for (const bool early : {false, true}) {
        DeviceRig second;
        K0rWatchdog watchdog(second.registers, second.unit, second.scheduler, kOption);
        State in(kept);
        in.scheduler(second.scheduler);
        watchdog.state(in);
        in.end(second.scheduler);
        second.scheduler.advance(2'199'000'000);
        CHECK(!second.requested(0x04));
        if (early) {
            second.w(0xFFFAB, 0xAC);
            CHECK(second.stopped_at("WDTE"));
            continue;
        }
        second.scheduler.advance(1'000'000);
        CHECK(second.requested(0x04) && !second.diag.stopped());
        second.scheduler.advance(1'067'000'000);
        CHECK(second.stopped_at("WDTE"));
    }
}

TEST(k0r_i2c_nobody) {
    DeviceRig rig;
    const auto start = [&](unsigned address) {
        rig.w(0xF0230, 0x8C);
        rig.w(0xF0230, 0x8E);
        rig.w(0xFFF50, address);
    };
    rig.w(0xF0232, 0x0B);
    rig.w(0xF0233, 0x08);
    rig.w(0xF0230, 0x9C);
    rig.w(0xF0230, 0x9D);
    CHECK(rig.count(0x2A, 18) == 0 && rig.count(0x2A, 1) == 1);
    start(0xD0);
    CHECK(rig.count(0x2A, 170) == 0 && rig.count(0x2A, 1) == 1 && rig.r(0xFFF51) == 0x88);
    CHECK(!rig.trace.empty() && rig.trace.back().find("I2C: no device at 0xD0") != std::string::npos);
    rig.w(0xF0230, 0x8D);
    CHECK(rig.count(0x2A, 10'000) == 0 && rig.r(0xF0230) == 0x8C && rig.r(0xFFF51) == 0);
    start(0xD1);
    CHECK(rig.count(0x2A, 171) == 1 && rig.r(0xFFF51) == 0x80 && !rig.diag.stopped());
    rig.w(0xFFF50, 0x5A);
    CHECK(rig.stopped_at("IICA") && rig.diag.report().detail.find("5A") == std::string::npos);
    DeviceRig other;
    other.w(0xF0230, 0xAC);
    CHECK(other.stopped_at("IICCTL0"));
}

// What a chip sees of its master's transfers.
struct Heard : I2cDevice {
    std::string log;
    std::uint8_t next = 0x51;
    void start(bool read) override { log += read ? "R " : "W "; }
    void write(std::uint8_t b) override { log += std::to_string(b) + " "; }
    std::uint8_t read() override {
        log += "r ";
        return next++;
    }
    void stop() override { log += "."; }
};

// A register written, then two bytes read after a repeated start, as the firmware does.
TEST(k0r_i2c_transfer) {
    DeviceRig rig;
    Heard chip;
    rig.i2c.attach(0xD0, chip);
    rig.w(0xF0232, 0x0B);
    rig.w(0xF0233, 0x08);
    rig.w(0xF0230, 0x8C);  // on, the ninth clock waits, acknowledges
    rig.w(0xF0230, 0x8E);
    rig.w(0xFFF50, 0xD0);
    CHECK(rig.count(0x2A, 171) == 1 && rig.r(0xFFF51) == 0x8C);
    rig.w(0xFFF50, 0x20);
    CHECK(rig.count(0x2A, 171) == 1 && rig.r(0xFFF51) == 0x8C);
    rig.w(0xF0230, 0x8E);
    rig.w(0xFFF50, 0xD1);
    CHECK(rig.count(0x2A, 171) == 1 && rig.r(0xFFF51) == 0x84);
    rig.w(0xF0230, 0x84);  // the eighth clock waits
    rig.w(0xF0230, 0xA4);
    CHECK(rig.r(0xF0230) == 0x84);  // the order to go on does not stay
    CHECK(rig.count(0x2A, 151) == 0 && rig.count(0x2A, 1) == 1 && rig.r(0xFFF50) == 0x51);
    rig.w(0xF0230, 0xA4);  // acknowledge, and the next byte
    CHECK(rig.count(0x2A, 171) == 1 && rig.r(0xFFF50) == 0x52);
    rig.w(0xF0230, 0x88);  // no acknowledge: the last one
    rig.w(0xF0230, 0xA8);
    CHECK(rig.count(0x2A, 19) == 1);
    rig.w(0xF0230, 0x89);
    CHECK(chip.log == "W 32 R r r ." && rig.r(0xFFF51) == 0 && !rig.diag.stopped());
}

// The chips by themselves, as their bus would use them.
TEST(power_chips_thermometer) {
    Thermometer chip;
    const auto write = [&](const Bytes& bytes) {
        chip.start(false);
        for (const std::uint8_t b : bytes)
            chip.write(b);
        chip.stop();
    };
    const auto read = [&](std::uint8_t number) {
        write({number});
        chip.start(true);
        const unsigned value = chip.read();
        chip.stop();
        return value;
    };
    CHECK(read(0xFE) == 0x41 && read(0xFF) == 0x51 && read(0x00) == 35);
    write({0x09, 0x84});  // as the firmware does: it counts from -64 degrees
    write({0x0A, 0x04});
    CHECK(read(0x00) == 35 + 64);
    CHECK(throws<UnmappedOffset>([&] { write({0x05, 1}); }) && throws<UnmappedOffset>([&] { (void)read(0x05); }));
}

// A PS TV's button is pressed for a moment once the chip listens, a handheld's from the start.
TEST(ernie_television_button) {
    const auto said = [](std::uint32_t board) {
        ErnieConfig config;
        config.flash.assign(0x40000, 0xFF);
        config.flash[0xC0] = 0x6E;          // the watchdog is off
        wr16(config.flash, 0, 0x100);       // where it starts
        wr16(config.flash, 0x100, 0xFEEF);  // br $
        wr32(config.flash, 0xF00, board);
        config.scratchpad.assign(0x100, 0);
        std::string all;
        Diagnostics diag;
        diag.set_sink([&](const std::string& line) { all += line + ";"; });
        diag.enable(Channel::Syscon, true);
        ErnieBoard ernie(std::move(config), diag);
        CHECK(ernie.run_until(1'400'000'000'000));
        return all;
    };
    const std::string tv = said(0x00703030);
    CHECK(tv.find("pressed at 1200000 us") != std::string::npos &&
          tv.find("released at 1300000 us") != std::string::npos);
    const std::string handheld = said(0x00406000);
    CHECK(handheld.find("pressed at 0 us") != std::string::npos && handheld.find("released") == std::string::npos);
}

TEST(power_chips) {
    const auto write = [](I2cDevice& chip, const Bytes& bytes) {
        chip.start(false);
        for (const std::uint8_t b : bytes)
            chip.write(b);
        chip.stop();
    };
    const auto read = [](I2cDevice& chip, std::uint8_t number) {
        chip.start(false);
        chip.write(number);
        chip.start(true);
        const unsigned a = chip.read();
        const unsigned b = chip.read();
        chip.stop();
        return std::make_pair(a, b);
    };
    PowerController controller;
    write(controller, {0xA0, 0x12, 0x34, 0x81, 0x56, 0x78});  // two registers in one go
    CHECK(controller.value(0xA0) == 0x1234 && controller.value(0x81) == 0x5678);
    CHECK(read(controller, 0xA0) == std::make_pair(0x12u, 0x34u));
    CHECK(throws<UnmappedOffset>([&] { write(controller, {0x33, 0, 0}); }));
    CHECK(throws<UnmappedOffset>([&] { write(controller, {0xD0, 0, 0}); }));
    CHECK(throws<UnmappedOffset>([&] { write(controller, {0xA0, 0}); }));
    CHECK(throws<UnmappedOffset>([&] { (void)read(controller, 0x33); }));

    // A handheld's board: the charger's registers from 0 at one address, the gauge at another.
    BatteryChip parted;
    BatteryChipPart charger(parted, 0xA0);
    BatteryChipPart gauge(parted, 0);
    CHECK(read(charger, 0) == std::make_pair(0x80u, 0x31u) && read(charger, 0) == read(parted, 0xA0));
    write(charger, {5, 0xC0, 0x12});  // only the number is moved
    CHECK(read(charger, 5) == std::make_pair(0xC0u, 0x12u) && read(parted, 0xA5) == std::make_pair(0xC0u, 0x12u));
    CHECK(read(gauge, 0x2C) == std::make_pair(80u, 0u));
    CHECK(throws<UnmappedOffset>([&] { static_cast<void>(read(charger, 9)); }));

    BatteryChip chip;
    write(chip, {0xA5, 0xC0, 0x00});
    CHECK(read(chip, 0xA5) == std::make_pair(0xC0u, 0u));
    Battery battery;
    battery.percent = 50;
    battery.charger = true;
    chip.set_battery(battery);
    CHECK(read(chip, 0x10) == std::make_pair(1105u & 0xFF, 1105u >> 8));
    CHECK(read(chip, 0xA1) == std::make_pair(0x07u, 0x30u) && read(chip, 0xA2) == std::make_pair(0u, 0u));
    write(chip, {0xA3, 0x00, 0x80});  // the battery is not to be charged
    CHECK(read(chip, 0xA1) == std::make_pair(0x03u, 0x20u) && !chip.limits().battery);
    write(chip, {0xA3, 0x40, 0x00});  // nor from the charger
    CHECK(read(chip, 0xA1) == std::make_pair(0x03u, 0u) && !chip.limits().charger && chip.limits().usb &&
          chip.limits().battery);
    battery.charger = false;
    battery.usb = true;
    chip.set_battery(battery);
    CHECK(read(chip, 0xA1) == std::make_pair(0x06u, 0x90u) && read(chip, 0xA2) == std::make_pair(0u, 0xC4u));
    write(chip, {0xA3, 0x80, 0x00});  // nor from the USB cable
    CHECK(read(chip, 0xA1) == std::make_pair(0x02u, 0u) && !chip.limits().usb && chip.limits().charger);
    // One that is counted is charging when a current goes into it.
    battery.charger = true;
    battery.milliamps = 0;
    chip.set_battery(battery, true);
    CHECK(read(chip, 0xA1) == std::make_pair(0x03u, 0x20u));
    battery.milliamps = 1;
    chip.set_battery(battery, true);
    CHECK(read(chip, 0xA1) == std::make_pair(0x07u, 0x30u));
    // The light: off, following the charge, on.
    unsigned changes = 0;
    chip.on_change = [&changes] { changes++; };
    CHECK(!chip.light());
    write(chip, {0xA3, 0x04, 0x00});
    CHECK(chip.light());
    battery.milliamps = 0;
    chip.set_battery(battery, true);
    CHECK(!chip.light());
    write(chip, {0xA3, 0x01, 0x00});
    CHECK(chip.light() && changes == 2);
    // The currents, each in its own register; 0xA5 was written above.
    CHECK(chip.limits().charge_ma == 500 && chip.limits().charger_ma == 1200 && chip.limits().usb_ma == 100);
    write(chip, {0xA4, 0x6F, 0x00});
    write(chip, {0xA5, 0x90, 0x00});
    write(chip, {0xA6, 0x50, 0x00});
    CHECK(chip.limits().charge_ma == 600 && chip.limits().charger_ma == 900 && chip.limits().usb_ma == 500);
    write(chip, {0x00, 0x01, 0x00});
    CHECK(read(chip, 0x00) == std::make_pair(0x20u, 0x05u));
    CHECK(throws<UnmappedOffset>([&] { (void)read(chip, 0x99); }));
    CHECK(throws<UnmappedOffset>([&] { (void)read(chip, 0xA9); }));
    CHECK(throws<UnmappedOffset>([&] { write(chip, {0xA1, 0, 0}); }));
    CHECK(throws<UnmappedOffset>([&] { write(chip, {0x00, 0x99, 0x00}); }));
}

// The battery by itself, over hours.
TEST(battery_cell) {
    const ChargeLimits limits;
    const auto run = [](BatteryCell& cell, unsigned seconds, unsigned load, const ChargeLimits& may) {
        while (seconds--)
            cell.second(load, may);
    };
    CHECK(throws<std::invalid_argument>([] { BatteryCell(101); }));
    for (unsigned p = 0; p <= 100; p++)
        CHECK(BatteryCell(p).reading().percent == p);
    unsigned before = 0;
    for (unsigned p = 0; p <= 100; p++) {  // fuller is more volts
        const unsigned volts = BatteryCell(p).reading().millivolts;
        CHECK(volts > before && volts > 3200 && volts <= 4200);
        before = volts;
    }
    CHECK(BatteryCell(80).reading().millivolts / 10 == Battery{}.millivolts / 10);  // as the one that stays

    // An hour of 221 mA is a tenth of it. Then it is empty, and stays that.
    BatteryCell cell(50);
    run(cell, 3600, 221, limits);
    CHECK(cell.reading().percent == 40 && cell.reading().milliamps == -221 && cell.reading().temperature == 250);
    run(cell, 5 * 3600, 221, limits);
    CHECK(cell.reading().percent == 0 && cell.reading().millivolts < 3300);

    // The charger: what the console takes comes first, and the battery's own limit counts.
    cell.set_supply(true, false);
    cell.second(250, limits);
    CHECK(cell.reading().milliamps == 500 && cell.reading().charger && !cell.reading().usb);
    ChargeLimits may = limits;
    may.charge_ma = 1500;
    cell.second(250, may);
    CHECK(cell.reading().milliamps == 950);
    run(cell, 600, 250, may);
    CHECK(cell.reading().temperature == 250 + 950 / 20);
    // Near the end the current falls and the voltage stands; full, it stops.
    cell.set_percent(95);
    cell.second(0, may);
    const int near = cell.reading().milliamps;
    CHECK(near > 0 && near < 500 && cell.reading().millivolts <= 4200);
    unsigned hours = 0;
    while (cell.reading().milliamps > 0 && ++hours < 10)
        run(cell, 3600, 0, may);
    CHECK(hours < 10 && cell.reading().percent == 100 && cell.reading().temperature == 250);
    cell.set_supply(false, false);
    cell.second(250, may);
    CHECK(cell.reading().percent == 99 && cell.reading().milliamps == -250);

    // What the syscon forbids.
    cell.set_percent(50);
    cell.set_supply(true, true);
    may.battery = false;
    cell.second(250, may);
    CHECK(cell.reading().milliamps == 0);
    may.battery = true;
    may.charger = false;
    cell.second(50, may);
    CHECK(cell.reading().milliamps == 50);  // the USB cable's 100
    may.usb = false;
    cell.second(50, may);
    CHECK(cell.reading().milliamps == -50);
}

TEST(k0r_adc) {
    DeviceRig rig;
    K0rAdc adc(rig.registers, rig.unit, rig.scheduler);
    adc.set_level(11, 0x3FF);
    adc.set_level(12, 0x123);
    rig.w(0xFFF31, 11);
    rig.w(0xFFF30, 0x81);
    CHECK(rig.count(0x34, 263) == 0 && rig.count(0x34, 1) == 1 && rig.r(0xFFF1E, 2) == 0xFFC0);
    rig.w(0xFFF31, 12);
    CHECK(rig.count(0x34, 264) == 1 && rig.r(0xFFF1E, 2) == 0x123 << 6 && rig.count(0x34, 528) == 2);
    rig.w(0xFFF30, 0x01);
    CHECK(rig.count(0x34, 10'000) == 0 && !rig.diag.stopped());
    CHECK(throws<std::logic_error>([&] { adc.set_level(16, 0); }) &&
          throws<std::logic_error>([&] { adc.set_level(0, 0x400); }));
    rig.w(0xFFF31, 3);
    rig.w(0xFFF30, 0x81);
    CHECK(rig.stopped_at("ADS"));
}

// With its own times: by the speed bits of ADM, 2 to 5, and by its two bits for the voltage.
TEST(k0r_adc_speeds) {
    const struct {
        unsigned adm;
        int clocks;
    } speeds[] = {{0x81, 342}, {0x83, 342}, {0x87, 342}, {0x85, 322}, {0x89, 172}, {0x8D, 162}, {0x91, 138},
                  {0x99, 104}, {0xA1, 70},  {0xA9, 53},  {0xB1, 36},  {0xB9, 19},  {0xBD, 18}};
    for (const auto& s : speeds) {
        DeviceRig rig;
        K0rAdc adc(rig.registers, rig.unit, rig.scheduler);
        adc.take_time();
        adc.set_level(11, 0x155);
        rig.w(0xFFF31, 11);
        rig.w(0xFFF30, s.adm);
        CHECK(rig.count(0x34, s.clocks - 1) == 0 && rig.count(0x34, 1) == 1 && rig.r(0xFFF1E, 2) == 0x155 << 6 &&
              !rig.diag.stopped());
    }
}

TEST(k0r_multiplier) {
    DeviceRig rig;
    K0rMultiplier multiplier(rig.registers, rig.unit, rig.scheduler);
    rig.w(0xFFFF0, 0x1234, 2);
    rig.w(0xFFFF2, 0xABCD, 2);
    CHECK((rig.r(0xFFFF4, 2) << 16 | rig.r(0xFFFF6, 2)) == 0x1234u * 0xABCDu);
    rig.w(0xF00E8, 0x80);
    rig.w(0xFFFF0, 0x5678, 2);  // 0x12345678 by 0x10003
    rig.w(0xFFFF2, 0x1234, 2);
    rig.w(0xFFFF4, 1, 2);
    rig.w(0xFFFF6, 3, 2);
    rig.w(0xF00E8, 0x81);
    CHECK(rig.r(0xF00E8) == 0x80 && !rig.diag.stopped());
    CHECK((rig.r(0xFFFF2, 2) << 16 | rig.r(0xFFFF0, 2)) == 0x12345678u / 0x10003);
    CHECK((rig.r(0xF00E2, 2) << 16 | rig.r(0xF00E0, 2)) == 0x12345678u % 0x10003);
    CHECK(rig.requested(0x5E));
    rig.w(0xFFFF4, 0, 2);
    rig.w(0xFFFF6, 0, 2);
    rig.w(0xF00E8, 0x81);
    CHECK(rig.diag.stopped());
}

// With its own time: 16 clocks, and an interrupt at the end.
TEST(k0r_division_takes_time) {
    DeviceRig rig;
    K0rMultiplier multiplier(rig.registers, rig.unit, rig.scheduler);
    multiplier.take_time();
    rig.w(0xFFFF0, 0x1234, 2);
    rig.w(0xFFFF2, 0xABCD, 2);
    CHECK((rig.r(0xFFFF4, 2) << 16 | rig.r(0xFFFF6, 2)) == 0x1234u * 0xABCDu);  // one clock: nobody can see it
    rig.w(0xF00E8, 0x80);
    rig.w(0xFFFF0, 100, 2);
    rig.w(0xFFFF2, 0, 2);
    rig.w(0xFFFF4, 0, 2);
    rig.w(0xFFFF6, 7, 2);
    rig.w(0xF00E8, 0x81);
    CHECK(rig.count(0x5E, 15) == 0 && rig.r(0xF00E8) == 0x81);
    State busy;
    CHECK(throws<NotAtRest>([&] { multiplier.state(busy); }));
    CHECK(rig.count(0x5E, 1) == 1 && rig.r(0xF00E8) == 0x80 && rig.r(0xFFFF0, 2) == 14 && rig.r(0xF00E0, 2) == 2);
    State rest;
    multiplier.state(rest);
    CHECK(rig.count(0x5E, 100) == 0 && !rig.diag.stopped());
    rig.w(0xF00E8, 0x81);
    rig.w(0xF00E8, 0x80);
    CHECK(rig.stopped_at("MDUC"));
}

TEST(k0r_serial) {
    DeviceRig rig;
    rig.registers.add(0xF0126, {.name = "SPS0", .size = 2});  // the unit's own: K0rHostLink has it
    K0rSerial serial(rig.registers, rig.unit, rig.scheduler, rig.diag);
    Bytes sent;
    serial.on_byte = [&](std::uint8_t b) {
        sent.push_back(b);
        return static_cast<std::uint8_t>(0xA5);
    };
    rig.w(0xF0114, 0x0020, 2);
    rig.w(0xF011C, 0xC007, 2);
    rig.w(0xFFF44, 3 << 9, 2);
    serial.enable(true);
    rig.w(0xFFF44, 0x3C);
    CHECK(rig.r(0xF0104, 2) == 0x40);
    CHECK(rig.count(0x24, 63) == 0 && rig.count(0x24, 1) == 1);  // eight bits of 2 * 4 clocks
    CHECK(sent == Bytes{0x3C} && rig.r(0xF0104, 2) == 0x20 && rig.r(0xFFF44) == 0xA5 && rig.r(0xF0104, 2) == 0);
    CHECK(!rig.diag.stopped());
    serial.enable(false);
    rig.w(0xFFF44, 0x3C);
    CHECK(rig.stopped_at("SDR02"));
}

// --- the link's serial channel and DMA -------------------------------------------------

struct LinkRig : ChipRig {
    Bytes ram = Bytes(K0rCpu::kRamSize), sent;
    K0rHostLink link{ram, registers, unit, scheduler, diag};

    LinkRig() {
        link.on_byte = [this](std::uint8_t b) {
            sent.push_back(b);
            return static_cast<std::uint8_t>(0xA0 + sent.size());
        };
    }
    void open() {
        w(0xF0110, 0x0020, 2);
        w(0xF0118, 0xF087, 2);
        w(0xFFF10, 0x0200, 2);
        w(0xF0122, 1);
    }
    void clocks(unsigned n) { scheduler.advance(n * kK0rClock); }
    void channel(unsigned n, unsigned address, unsigned count, unsigned mode) {
        w(0xFFFBC + n, 0x80);
        w(0xFFFB0 + n, 0x10);
        w(0xFFFB2 + 2 * n, address, 2);
        w(0xFFFB6 + 2 * n, count, 2);
        w(0xFFFBA + n, mode);
    }
    bool stopped_at(const char* name) {
        return diag.stopped() && diag.report().detail.starts_with(std::string(name) + ": ");
    }
};

TEST(k0r_link_byte) {
    LinkRig rig;
    rig.open();
    CHECK(rig.r(0xF0100, 2) == 0);
    rig.w(0xFFF10, 0x5A);
    CHECK(rig.r(0xF0100, 2) == 0x40);
    rig.clocks(31);  // a bit is 4 clocks
    CHECK(rig.sent.empty() && !rig.requested(0x1E));
    rig.clocks(1);
    CHECK(rig.sent == Bytes{0x5A} && rig.requested(0x1E) && rig.r(0xF0100, 2) == 0x20);
    CHECK(rig.r(0xFFF10) == 0xA1 && rig.r(0xF0100, 2) == 0);
    rig.w(0xF0126, 1, 2);  // half the clock
    rig.w(0xFFF10, 1);
    rig.clocks(63);
    CHECK(rig.sent.size() == 1);
    rig.clocks(1);
    CHECK(rig.sent.size() == 2 && !rig.diag.stopped());
    rig.w(0xFFF10, 2);
    rig.w(0xF0124, 1);  // stopped in the middle: the byte never ends
    CHECK(rig.r(0xF0100, 2) == 0x20);
    rig.clocks(1000);
    CHECK(rig.sent.size() == 2);
}

TEST(k0r_link_dma) {
    LinkRig rig;
    rig.open();
    const Bytes out = {1, 2, 3, 4, 5};
    std::ranges::copy(out, rig.ram.begin() + 0x100);
    rig.channel(0, 0xCF00 + 0x200, 5, 0x06);
    rig.channel(1, 0xCF00 + 0x100, 5, 0x46);
    rig.w(0xFFFBC, 0x81);
    rig.w(0xFFFBD, 0x81);
    rig.clocks(100);
    CHECK(rig.sent.empty());
    rig.w(0xFFFBB, 0xC6);
    CHECK(rig.r(0xFFFBB) == 0x46);
    rig.clocks(4 * 32);
    CHECK(rig.sent.size() == 4 && rig.r(0xFFFBC) == 0x81 && rig.r(0xFFFBD) == 0x80 && rig.requested(0x1C) &&
          !rig.requested(0x1A));
    rig.clocks(32);
    CHECK(rig.sent == out && rig.r(0xFFFBC) == 0x80 && rig.requested(0x1A));
    CHECK(part(rig.ram, 0x200, 6) == (Bytes{0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0}));
    rig.clocks(1000);
    CHECK(rig.sent.size() == 5 && !rig.diag.stopped());
}

TEST(k0r_link_refusals) {
    const auto refused = [](const char* name, const std::function<void(LinkRig&)>& use) {
        LinkRig rig;
        use(rig);
        const bool ok = rig.stopped_at(name);
        return ok && rig.diag.report().detail.find("5A") == std::string::npos &&
               rig.diag.report().detail.find("90") == std::string::npos;
    };
    CHECK(refused("SDR00", [](LinkRig& r) { r.w(0xFFF10, 0x5A); }));  // the channel is off
    CHECK(refused("SDR00", [](LinkRig& r) {
        r.open();
        r.w(0xF0118, 0xF007, 2);
        r.w(0xFFF10, 0x5A);
    }));
    CHECK(refused("SDR00", [](LinkRig& r) {
        r.open();
        r.w(0xFFF10, 1);
        r.w(0xFFF10, 0x5A);
    }));
    CHECK(refused("SDR00", [](LinkRig& r) {
        r.open();
        r.link.on_byte = nullptr;
        r.w(0xFFF10, 0x5A);
    }));
    CHECK(refused("DMC0", [](LinkRig& r) {
        r.channel(0, 0xCF00, 1, 0x26);
        r.w(0xFFFBC, 0x81);
    }));
    CHECK(refused("DMC1", [](LinkRig& r) {
        r.channel(1, 0xCF00, 1, 0x47);
        r.w(0xFFFBD, 0x81);
    }));
    CHECK(refused("DRC0", [](LinkRig& r) { r.w(0xFFFBC, 0x82); }));
    CHECK(refused("DRA1", [](LinkRig& r) {
        r.open();
        r.channel(1, 0x1000, 1, 0x46);
        r.w(0xFFFBD, 0x81);
        r.w(0xFFFBB, 0xC6);
    }));
}

// --- the flash library -----------------------------------------------------------------

struct FlashRig : ChipRig {
    Bytes flash = Bytes(K0rCpu::kFlashSize, 0xFF), ram = Bytes(K0rCpu::kRamSize);
    K0rCpu cpu{flash, ram, bus, diag};
    FlashLibrary library{flash, ram, registers, cpu, diag};

    void mode(unsigned value) {
        w(0xFFFC0, 0xA5);
        w(0xFFFC4, value);
        w(0xFFFC4, value ^ 0xFF);
        w(0xFFFC4, value);
    }
    // CALL !!0EFFF8H with this command in bank 3, then HALT. Returns the status.
    int call(unsigned command) {
        put(flash, 0x1000, hex("FCF8FF0E61ED"));
        cpu.reset();  // it sleeps since the last call
        cpu.set_psw(0x2E);
        cpu.set_sp(0xFE00);
        cpu.set_reg(2, static_cast<std::uint8_t>(command));
        cpu.set_reg(3, 0xEE);
        cpu.set_pc(0x1000);
        cpu.run(100);
        return cpu.reg(3);
    }
    int block(unsigned command, unsigned number) {
        w(0xF0803, number & 0xFF);
        w(0xF0804, number >> 8, 2);
        return call(command);
    }
    int write(std::uint32_t to, unsigned words, unsigned from) {
        w(0xF0800, to & 0xFFFF, 2);
        w(0xF0802, to >> 16);
        w(0xF0803, words);
        w(0xF0804, from, 2);
        return call(0x17);
    }
};

TEST(flash_library_commands) {
    FlashRig rig;
    rig.mode(0x1D);
    CHECK(rig.call(0) == 0 && rig.call(2) == 0);
    CHECK(rig.block(8, 240) == 0);
    rig.flash[0x3C3FF] = 0xFE;
    CHECK(rig.block(8, 240) == 0x1B && rig.block(6, 240) == 0 && rig.block(8, 241) == 0);
    const Bytes data = ramp(8, 0x30);
    std::ranges::copy(data, rig.ram.begin() + (0xFE07C - K0rCpu::kRamBase));
    CHECK(rig.block(8, 248) == 0 && rig.write(0x3E008, 2, 0xE07C) == 0);
    CHECK(sub(rig.flash, 0x3E008, 8)[0] == data[0] &&
          std::equal(data.begin(), data.end(), rig.flash.begin() + 0x3E008));
    CHECK(erased(sub(rig.flash, 0x3E000, 8)) && erased(sub(rig.flash, 0x3E010, 0x3F0)));
    CHECK(rig.trace.back().find("flash: 8 bytes written in block 248") != std::string::npos);
    CHECK(rig.block(3, 248) == 0 && erased(sub(rig.flash, 0x3E000, 0x400)) && rig.flash[0x3C3FF] == 0xFE);
    CHECK(rig.trace.back().find("flash: block 248 erased") != std::string::npos);
    CHECK(!rig.diag.stopped() && rig.cpu.sleeping());
}

TEST(flash_library_refusals) {
    const auto refused = [](const char* what, const std::function<void(FlashRig&)>& act) {
        FlashRig rig;
        rig.mode(0x1D);
        std::ranges::fill(rig.ram, std::uint8_t{0x5A});
        rig.flash[0x3E010] = 0xA7;
        (void)rig.call(0);
        const Bytes before = rig.flash;
        act(rig);
        CHECK(rig.diag.stopped() && rig.diag.report().kind == "unsupported flash call" && rig.flash == before);
        CHECK(rig.diag.report().detail.find(what) != std::string::npos);
    };
    refused("command 9", [](FlashRig& r) { (void)r.call(9); });
    refused("block 239", [](FlashRig& r) { (void)r.block(3, 239); });
    refused("block 256", [](FlashRig& r) { (void)r.block(3, 256); });
    refused("block 239", [](FlashRig& r) { (void)r.write(0x3BFFC, 2, 0xE000); });
    refused("block 255", [](FlashRig& r) { (void)r.write(0x3FFFC, 2, 0xE000); });
    refused("may be written", [](FlashRig& r) { (void)r.write(0x3E002, 1, 0xE000); });
    refused("0 words", [](FlashRig& r) { (void)r.write(0x3E000, 0, 0xE000); });
    refused("65 words", [](FlashRig& r) { (void)r.write(0x3E100, 65, 0xE000); });
    refused("not in RAM", [](FlashRig& r) { (void)r.write(0x3E100, 1, 0xCEFE); });
    refused("not in RAM", [](FlashRig& r) { (void)r.write(0x3E100, 1, 0xFEFE); });
    refused("not erased", [](FlashRig& r) { (void)r.write(0x3E00C, 2, 0xE000); });
    refused("programming mode", [](FlashRig& r) {
        r.mode(0x0C);
        (void)r.call(0);
    });
}

// The times of the maker's manual, with 8 MHz and either setting of FSEL.
TEST(flash_library_takes_time) {
    for (const bool fast : {false, true}) {
        FlashRig rig;
        rig.registers.add(0xF00F3, {.name = "OSMC"});
        rig.w(0xF00F3, fast);
        const Picoseconds clock = 125'000;
        rig.library.take_time(clock);
        rig.mode(0x1D);
        const auto time = [&](const std::function<void()>& call) {
            call();
            while (!rig.cpu.sleeping() && !rig.diag.stopped())
                rig.cpu.run(1000);
            CHECK(!rig.diag.stopped());
            return rig.cpu.cycles();
        };
        constexpr std::uint64_t kAround = 3 + 3;  // CALL and HALT
        CHECK(time([&] { rig.call(0); }) == kAround);
        CHECK(time([&] { rig.block(8, 248); }) == kAround + (fast ? 33892 - 700 + 8 * 17 : 33656 - 700 + 8 * 21) &&
              rig.cpu.reg(3) == 0);
        rig.block(3, 248);
        CHECK(rig.cpu.reg(3) == 0xEE && rig.trace.empty());  // not done yet
        CHECK(time([] {}) == kAround + (fast ? 39758 - 700 + 8 * 8068 : 39286 - 700 + 8 * 8076) && rig.cpu.reg(3) == 0);
        CHECK(time([&] { rig.write(0x3E008, 8, 0xE07C); }) ==
              kAround + 8 * 388 + (fast ? 6921 - 700 + 8 * (26 + 8 * 29) : 6449 - 700 + 8 * (35 + 8 * 29)));
        CHECK(sub(rig.flash, 0x3E008, 1)[0] == 0);
        CHECK(time([&] { rig.block(6, 248); }) == kAround + (fast ? 71833 - 700 + 8 * 1244 : 71597 - 700 + 8 * 1248));
    }
}

TEST(flash_mode_sequence) {
    FlashRig rig;
    CHECK(rig.r(0xFFFC4) == 0x0C);
    rig.w(0xFFFC0, 0xA5);
    rig.w(0xFFFC4, 0x1D);
    rig.w(0xFFFC4, 0xE2);
    CHECK(rig.r(0xFFFC4) == 0x0C);
    rig.w(0xFFFC4, 0x1D);
    CHECK(rig.r(0xFFFC4) == 0x1D && !rig.diag.stopped());
    rig.w(0xFFFC4, 0x0C);
    CHECK(rig.diag.stopped() && rig.diag.report().detail.rfind("FLPMC: ", 0) == 0 && rig.r(0xFFFC4) == 0x1D);
    FlashRig other;
    other.w(0xFFFC0, 0xA5);
    other.w(0xFFFC4, 0x1D);
    other.w(0xFFFC4, 0xE3);
    CHECK(other.diag.stopped() && other.r(0xFFFC4) == 0x0C);
}

// --- the board -------------------------------------------------------------------------

constexpr Picoseconds kMs = 1'000'000'000;

// A flash with our journal, a program at 0x1000 and the watchdog off. vectors: address of the entry, handler.
ErnieConfig program(const std::string& code, std::initializer_list<std::pair<unsigned, unsigned>> vectors = {},
                    bool button = false) {
    ErnieConfig config{Bytes(K0rCpu::kFlashSize, 0xFF), ramp(0x100), button};
    put(config.flash, kNvsJournalBase, make_nvs_journal(ramp(0xB60, 7)));
    put(config.flash, 0, hex("0010"));
    config.flash[0xC0] = 0x6E;
    for (const auto& [entry, handler] : vectors)
        wr16(config.flash, entry, static_cast<std::uint16_t>(handler));
    put(config.flash, 0x1000, hex(code));
    return config;
}

struct BoardRig {
    Diagnostics diag;
    std::vector<std::string> trace;
    ErnieBoard board;
    explicit BoardRig(ErnieConfig config) : board(std::move(config), listen()) {}
    Diagnostics& listen() {
        diag.enable(Channel::Syscon, true);
        diag.set_sink([this](const std::string& line) { trace.push_back(line); });
        return diag;
    }
    std::uint8_t ram(std::uint32_t addr) const { return board.ram()[addr - K0rCpu::kRamBase]; }
    void until(Picoseconds time) {
        while (board.now() < time && board.step()) {
        }
    }
    const StopReport& stop() {
        until(1000 * kMs);
        CHECK(diag.stopped());
        return diag.report();
    }
};

// The pieces of a program, one after another
std::string joined(std::initializer_list<std::string_view> pieces) {
    std::string out;
    for (const std::string_view piece : pieces)
        out += piece;
    return out;
}
const std::string kStack = "CBF800FE";                                                           // MOVW SP, #0FE00H
std::string mov(const char* sfr, const char* value) { return std::string("CE") + sfr + value; }  // MOV sfr, #value
std::string movx(const char* low, const char* high, const char* value) {
    return std::string("CF") + low + high + value;
}
std::string keep(const char* sfr, const char* low) {
    return std::string("8E") + sfr + "9F" + low + "FE";
}  // to 0xFFE00 + low

TEST(ernie_ports) {
    // P5: bit 6 an output that is 1, bit 5 an output that is 0, the rest inputs with latch 0.
    const std::string code = mov("05", "40") + mov("25", "9F") + keep("05", "10") + keep("04", "11") + mov("07", "80") +
                             mov("27", "FF") + "EFFE";
    for (const bool held : {false, true}) {
        BoardRig rig(program(code, {}, held));
        rig.until(kMs);
        CHECK(rig.ram(0xFFE10) == 0xDF && rig.ram(0xFFE11) == (held ? 0xBF : 0xFF));
        CHECK(rig.board.drives_high(5, 6) && !rig.board.drives_high(5, 5) && !rig.board.drives_high(7, 7) &&
              rig.board.link_open());
        CHECK(!rig.board.board_power() && !rig.diag.stopped());
    }
    BoardRig none(program("8E0A"));
    CHECK(none.stop().kind == "unmapped access" && none.stop().pc == 0x1000);
}

// The board's registers that nothing follows, as a program sees them: what they are at the start,
// that they keep what is written, those that read 0, and two that are there as whole words only.
TEST(ernie_plain_registers) {
    struct Register {
        unsigned address, size, reset;
        bool keeps;
    };
    const Register registers[] = {
        {0x0035, 1, 0, true},    {0x0038, 1, 0, true}, {0x0039, 1, 0, true},  {0x003B, 1, 0, true},
        {0x0017, 1, 0, true},    {0x0060, 1, 0, true}, {0xFFA5, 1, 0, true},  {0xFFA0, 1, 0, true},
        {0xFFA1, 1, 0xC0, true}, {0xFFA3, 1, 7, true}, {0x00F3, 1, 0, true},  {0x00F0, 1, 0, true},
        {0x00F1, 1, 0, true},    {0x0128, 2, 0, true}, {0x012A, 2, 0, true},  {0x016A, 2, 0, true},
        {0x0204, 2, 0, true},    {0x0206, 2, 0, true}, {0x0208, 2, 0, true},  {0x020A, 2, 0, true},
        {0x020C, 2, 0, true},    {0x020E, 2, 0, true}, {0x0216, 2, 0, true},  {0x0218, 2, 0, true},
        {0x021A, 2, 0, true},    {0x0220, 2, 0, true}, {0x0164, 2, 0, false}, {0x0212, 2, 0, false},
        {0x0214, 2, 0, false},   {0xFF4C, 2, 0, true}, {0xFF4E, 2, 0, true},
    };
    const auto word = [](unsigned v) { return std::format("{:02X}{:02X}", v & 0xFF, v >> 8 & 0xFF); };
    const auto value = [](unsigned n) { return 0x5A21 + n * 0x0101; };
    std::string code;
    unsigned at = 0xFE10;
    for (unsigned n = 0; n < std::size(registers); n++, at += 4) {
        const Register& r = registers[n];
        const std::string there = word(r.address);
        if (r.size == 2) {  // MOVW AX, !there; MOVW !at, AX; MOVW AX, #value; MOVW !there, AX; CLRW AX; MOVW AX,
                            // !there; MOVW !at + 2, AX
            code += joined({"AF", there, "BF", word(at), "30", word(value(n)), "BF", there, "F6", "AF", there, "BF",
                            word(at + 2)});
        } else {  // the same with A
            code += joined({"8F", there, "9F", word(at), "51", word(value(n)).substr(0, 2), "9F", there, "F1", "8F",
                            there, "9F", word(at + 2)});
        }
    }
    BoardRig rig(program(code + "EFFE"));
    rig.until(kMs);
    CHECK(!rig.diag.stopped());
    at = 0xFFE10;
    for (unsigned n = 0; n < std::size(registers); n++, at += 4) {
        const Register& r = registers[n];
        const auto seen = [&](unsigned a) { return r.size == 2 ? rig.ram(a) | rig.ram(a + 1) << 8 : rig.ram(a); };
        const unsigned mask = r.size == 2 ? 0xFFFF : 0xFF;
        if (seen(at) != static_cast<int>(r.reset) || seen(at + 2) != static_cast<int>(r.keeps ? value(n) & mask : 0))
            throw TestFailure("the syscon's register " + word(r.address));
    }
    for (const char* data : {"8F4CFF", "8F4DFF", "9F4EFF"}) {
        BoardRig half{program(data)};
        CHECK(half.stop().kind == "unmapped access");
    }
}

TEST(ernie_clock_start) {
    const std::string code = keep("A2", "10") + mov("A3", "01") + mov("A1", "40") + keep("A2", "11") + mov("A4", "18") +
                             keep("A4", "12") + keep("A8", "13") + "EFFE";
    BoardRig rig(program(code));
    rig.until(kMs);
    CHECK(rig.ram(0xFFE10) == 0 && rig.ram(0xFFE11) == 0xC0 && rig.ram(0xFFE12) == 0x38 && rig.ram(0xFFE13) == 0);
    // The size of the flash in the mask ROM, as two bytes and as a word.
    BoardRig size(program("410E118FD0FF9F10FE118FD1FF9F11FE11AFD0FFBF12FEEFFE"));
    size.until(kMs);
    CHECK(size.ram(0xFFE10) == 0 && size.ram(0xFFE11) == 4 && size.ram(0xFFE12) == 0 && size.ram(0xFFE13) == 4);
}

// With its own times the chip starts on half of its internal oscillator.
TEST(ernie_clock_takes_time) {
    const auto timed = [](const std::string& code) {
        ErnieConfig config = program(code);
        config.device_times = true;
        return config;
    };
    constexpr Picoseconds kFast = 125'000;
    const auto step = [](BoardRig& rig) {
        const Picoseconds before = rig.board.now();
        CHECK(rig.board.step());
        return rig.board.now() - before;
    };
    BoardRig rig(timed("00" + movx("F3", "00", "01") + movx("F3", "00", "01") + mov("A4", "18") + "00" +
                       "3620FE"
                       "8B"
                       "8B"
                       "EFFE"));
    CHECK(step(rig) == 2 * kFast);
    CHECK(step(rig) == 2 * kFast + 281 * kFast);  // OSMC's FSEL: it waits for 140.5 clocks
    CHECK(step(rig) == 2 * kFast);
    CHECK(step(rig) == 2 * kFast);  // CKC: X1, not divided
    CHECK(step(rig) == kFast);
    CHECK(step(rig) == 2 * kFast);  // HL is written, and an address right after it
    CHECK(step(rig) == kFast);
    BoardRig at_once(program("00" + movx("F3", "00", "01") + mov("A4", "18") +
                             "3620FE"
                             "8B"
                             "EFFE"));
    for (int n = 0; n < 5; n++)
        CHECK(step(at_once) == kFast);

    // OSTC counts from the moment X1 is on, and no further than OSTS says.
    for (const bool all : {false, true}) {
        BoardRig osc(timed(mov("A3", all ? "07" : "01") + "00000000" + mov("A1", "40") + keep("A2", "10") + "EFF9"));
        const auto status = [&](Picoseconds after) {
            osc.until(1'500'000 + after * kFast);
            return osc.ram(0xFFE10);
        };
        CHECK(status(250) == 0 && status(280) == 0x80 && status(500) == 0x80 && status(530) == 0xC0);
        CHECK(status(1050) == (all ? 0xE0 : 0xC0) && status(8000) == (all ? 0xF0 : 0xC0) &&
              status(8250) == (all ? 0xF8 : 0xC0));
        CHECK(status(32'800) == (all ? 0xFC : 0xC0) && status(262'200) == (all ? 0xFF : 0xC0) && !osc.diag.stopped());
    }
    BoardRig slow(timed(mov("A4", "48") + "EFFE"));
    CHECK(slow.stop().detail.rfind("CKC: ", 0) == 0);
}

// TM10 every TDR10 + 1 clocks, its interrupt open.
std::string timer(const char* tdr) {
    return kStack + "CB70" + tdr + mov("D5", "FD") + movx("DA", "01", "01") + "717AFA";  // SET1 PSW.7 is EI
}

TEST(ernie_tick_wakes_halt) {
    ErnieConfig config = program(timer("007D") + "61EDEFFC", {{0x56, 0x2000}});
    put(config.flash, 0x2000, hex("A42061FC"));  // INC 0FFE20H, RETI
    BoardRig rig(std::move(config));
    rig.until(1000 * kMs);
    CHECK(!rig.diag.stopped() && rig.ram(0xFFE20) == 249 && rig.board.instructions() < 5'000);
}

TEST(ernie_stop_waits_for_the_button) {
    // A chip whose clock was kept, asleep with STOP: the button goes down after 1.2 s, and INTP1 wakes it.
    ErnieConfig config = program(kStack + "CE3902" + mov("E4", "F7") + "717AFA" + "61FDEFFC", {{0x0A, 0x2000}}, true);
    put(config.flash, 0x2000, hex("A42061FC"));  // INC 0FFE20H, RETI
    config.clock = 77;
    config.scratchpad = ramp(0x100);
    BoardRig rig(std::move(config));
    CHECK(rig.board.run_until(1199 * kMs) && rig.board.sleeping() && rig.ram(0xFFE20) == 0);
    CHECK(rig.board.run_until(1201 * kMs) && rig.board.sleeping() && rig.ram(0xFFE20) == 1);

    // A timer stands still meanwhile, and counts on after it: STOP, then HALT for ever.
    config =
        program("CE3902" + mov("E4", "F7") + timer("007D") + "61FD61EDEFFC", {{0x0A, 0x2000}, {0x56, 0x2010}}, true);
    put(config.flash, 0x2000, hex("A42061FC"));
    put(config.flash, 0x2010, hex("A42161FC"));  // INC 0FFE21H, RETI
    config.clock = 77;
    config.scratchpad = ramp(0x100);
    BoardRig ticks(std::move(config));
    CHECK(ticks.board.run_until(1199 * kMs) && ticks.ram(0xFFE20) == 0 && ticks.ram(0xFFE21) == 0);
    CHECK(ticks.board.run_until(1203 * kMs) && ticks.ram(0xFFE20) == 1 && ticks.ram(0xFFE21) == 0);
    CHECK(ticks.board.run_until(1242 * kMs) && ticks.ram(0xFFE21) == 10);
}

TEST(ernie_event_at_the_edge_of_halt) {
    // One interrupt of TM03, due at each clock around the HALT.
    for (unsigned count = 0; count < 24; ++count) {
        ErnieConfig config =
            program(std::format("{}{}CB66{:02X}00{}{}717AFA0000000061EDEFFC", kStack, movx("96", "01", "08"), count,
                                mov("E6", "7F"), movx("B2", "01", "08")),
                    {{0x32, 0x2000}});
        put(config.flash, 0x2000, hex("A42061FC"));
        BoardRig rig(std::move(config));
        for (int i = 0; i < 200 && rig.board.step(); ++i) {
        }
        if (rig.ram(0xFFE20) != 1) {
            std::printf("%u: %u times, %s, %s\n", count, rig.ram(0xFFE20), rig.diag.report().kind.c_str(),
                        rig.diag.report().detail.c_str());
        }
        CHECK(rig.diag.report().kind == "syscon asleep" && rig.ram(0xFFE20) == 1);
    }
}

TEST(ernie_button) {
    // Opens the link, then samples P4 for ever; the handler of INTP1 counts.
    const auto run = [](const char* edges, bool held) {
        ErnieConfig config =
            program(kStack + edges + mov("E4", "F7") + "717AFA" + mov("05", "40") + mov("25", "BF") + "8E049D21EFFA",
                    {{0x0A, 0x2000}}, held);
        put(config.flash, 0x2000, hex("A42061FC"));
        return config;
    };
    for (const char* edges : {"CE3902", "CE3802"}) {
        BoardRig rig(run(edges, true));
        rig.until(19 * kMs);
        CHECK(rig.ram(0xFFE21) == 0xBF && rig.ram(0xFFE20) == 0);
        rig.until(21 * kMs);
        CHECK(rig.ram(0xFFE21) == 0xFF && rig.ram(0xFFE20) == (edges[3] == '8' ? 1 : 0));
        CHECK(rig.trace.size() == 3 && rig.trace[0].find("power button pressed at 0 us") != std::string::npos);
        CHECK(rig.trace[1].find("link open at") != std::string::npos &&
              rig.trace[2].find("power button released at") != std::string::npos);
    }
    BoardRig longer(run("CE3802", true));  // a hand on the button
    longer.board.set_controls({.buttons = button::power});
    longer.until(30 * kMs);
    CHECK(longer.ram(0xFFE21) == 0xBF && longer.ram(0xFFE20) == 0);
    longer.board.set_controls({});
    longer.until(31 * kMs);
    CHECK(longer.ram(0xFFE21) == 0xFF && longer.ram(0xFFE20) == 1);
    BoardRig never(run("CE3802", false));
    never.until(1 * kMs);
    CHECK(never.ram(0xFFE21) == 0xFF);
    never.until(30 * kMs);
    CHECK(never.ram(0xFFE20) == 0 && never.trace.size() == 1);
}

TEST(ernie_stops) {
    const auto stopped = [](const std::string& code, const char* kind, std::uint32_t pc) {
        BoardRig rig(program(code));
        const StopReport& report = rig.stop();
        if (report.kind != kind || report.pc != pc)
            std::printf("%s at 0x%05X: %s\n", report.kind.c_str(), report.pc, report.detail.c_str());
        CHECK(report.kind == kind && report.pc == pc);
        std::string all = report.detail;
        for (const MmioRecord& r : report.recent)
            all += "\n" + rig.diag.describe(r);
        CHECK(all.find("5A") == std::string::npos && all.find("5a") == std::string::npos);
        return all;
    };
    stopped("00FF", "syscon reset", 0x1001);
    stopped("ED0020", "erased flash executed", 0x2000);
    stopped("61ED", "syscon asleep", 0x1002);
    stopped(mov("10", "5A"), "unsupported register use", 0x1000);  // a byte to send
    stopped(mov("44", "5A"), "unsupported register use", 0x1000);
    CHECK(stopped("CB105A5A" + mov("0A", "00"), "unmapped access", 0x1004).find("fff10") != std::string::npos);
    CHECK(stopped(mov("50", "5A"), "unsupported register use", 0x1000).find("IICA") != std::string::npos);
    CHECK(stopped(mov("30", "80"), "unsupported register use", 0x1000).find("ADM") != std::string::npos);
    stopped("8F0005", "unmapped access", 0x1000);
    stopped("410E118FD2FF", "unmapped access", 0x1002);  // the mask ROM, behind the one word we know
}

TEST(ernie_link_lines) {
    // EGP0.5; then P5.7 follows P1.6, and the handler of INTP5 counts.
    ErnieConfig config =
        program(kStack + mov("38", "20") + mov("E4", "7F") + mov("25", "7F") + "717AFA" + "8E019D21716C01717905EFF4",
                {{0x12, 0x2000}});
    put(config.flash, 0x2000, hex("A42061FC"));
    BoardRig rig(std::move(config));
    std::vector<bool> done;
    rig.board.on_frame_done([&](bool level) { done.push_back(level); });
    rig.until(kMs);
    CHECK(rig.ram(0xFFE21) == 0xBF && rig.ram(0xFFE20) == 0);
    for (const bool level : {true, true, false, true}) {
        rig.board.request(level);
        rig.until(rig.board.now() + kMs);
    }
    CHECK(rig.ram(0xFFE21) == 0xFF && rig.ram(0xFFE20) == 2 && !rig.diag.stopped());
}

// --- in the machine ----------------------------------------------------------------------

// A machine whose Cmep sleeps, with this syscon.
std::unique_ptr<VitaMachine> machine_with(std::variant<ErnieConfig, std::unique_ptr<ErnieBoard>> syscon,
                                          bool cmep_sleeps = true, MachineOptions options = {},
                                          Picoseconds boot_rom = 0) {
    options.dram_bytes = 0x100000;
    options.boot_rom_ps = boot_rom;
    auto m = std::make_unique<VitaMachine>(options);
    m->cmep.power_on();
    mepasm::Asm a(cmepmap::sram);
    if (cmep_sleeps) {
        a.sleep();
    } else {
        for (int i = 0; i < 0x400; ++i)
            a.nop();
    }
    CHECK(m->cmep.bus.write_block(cmepmap::sram, a.bytes()));
    m->cmep.cpu.reset();
    m->cmep.cpu.set_pc(cmepmap::sram);
    std::visit([&](auto& s) { m->attach_ernie(std::move(s)); }, syscon);
    return m;
}
std::string word_register(const char* low, const char* value) { return std::string("30") + value + "BF" + low + "01"; }
const std::string kOpenLink =
    mov("05", "C0") + mov("25", "3F") + mov("01", "80") + mov("21", "7F");  // P5.7, P5.6 and P1.7 are outputs, high

// Opens the link and answers every request with a frame of five bytes, 11 to 15.
ErnieConfig frames() {
    const std::string setup = kStack + mov("38", "20") + mov("E4", "7F") + mov("E5", "F7") + "717AFA" +
                              word_register("10", "2000") + word_register("18", "87F0") + "CB100002" +
                              movx("22", "01", "01") + "CD5011CD5112CD5213CD5314CD5415" + kOpenLink;
    ErnieConfig config = program(setup + "61EDEFFC", {{0x12, 0x2000}, {0x1A, 0x2100}});
    put(config.flash, 0x2000,
        hex(mov("05", "40") + mov("BC", "80") + mov("B0", "10") + "CBB240FE" + "CBB60500" + mov("BA", "06") +
            mov("BD", "80") + mov("B1", "10") + "CBB450FE" + "CBB80500" + mov("BB", "46") + mov("BC", "81") +
            mov("BD", "81") + mov("BB", "C6") + "61FC"));
    put(config.flash, 0x2100, hex(mov("05", "C0") + "61FC"));
    return config;
}

TEST(ernie_machine_power) {
    // It never lets the SoC go: nothing else has run by then.
    const auto dead = machine_with(program("EFFE"));
    CHECK(dead->run(1000) == VitaMachine::End::Stopped && dead->cmep.diag.report().kind == "syscon");
    CHECK(dead->cmep.cpu.instructions() == 0 && dead->scheduler.now() == 0);
    CHECK(dead->cmep.diag.report().detail.find("charger") == std::string::npos);
    // With a battery that is nearly empty, and no charger, the firmware does the same: then the message says what
    // helps.
    ErnieConfig empty = program("EFFE");
    empty.battery_percent = 5;
    const auto flat = machine_with(empty);
    CHECK(flat->run(1000) == VitaMachine::End::Stopped &&
          flat->cmep.diag.report().detail.find("charger") != std::string::npos);
    // MOV B,#0; DEC B; BNZ: a count of 256 before that: the machine's clock starts there.
    const auto late = machine_with(program(kStack +
                                           "5300"
                                           "93"
                                           "DFFD" +
                                           kOpenLink + "61EDEFFC"));
    CHECK(late->ernie() && late->ernie()->now() == 0);
    CHECK(late->run(1000) == VitaMachine::End::Asleep && late->cmep.cpu.instructions() == 1);
    CHECK(late->ernie()->soc_on() && late->ernie()->now() > 512 * kK0rClock && late->scheduler.now() < kMs);
    // Not before the time of the boot ROM is over.
    const auto slow = machine_with(program(kStack + kOpenLink + "61EDEFFC"), true, {}, 3 * kMs);
    CHECK(slow->run(1000) == VitaMachine::End::Asleep && slow->ernie()->now() >= 3 * kMs &&
          slow->scheduler.now() < kMs);
    // It takes it back: that is the end of the run, and no fault.
    const auto off = machine_with(program(kStack + kOpenLink +
                                          "5300"
                                          "93"
                                          "DFFD" +
                                          mov("01", "00") + "61EDEFFC"),
                                  false);
    CHECK(off->run(100'000) == VitaMachine::End::PoweredOff && !off->cmep.diag.stopped() &&
          off->cmep.cpu.instructions() > 0);
    CHECK(off->run(100'000) == VitaMachine::End::PoweredOff && !off->stay_off(kMs));  // and it stays off
    CHECK(throws<std::logic_error>([&] { off->attach_ernie(program("EFFE")); }));
}

// The syscon keeps its power when the SoC loses it, and goes on with the machine that is
// switched on next.
TEST(ernie_machine_restart) {
    // On; a count of 256; off; a longer count; on again, for good.
    const std::string count =
        "5300"
        "93"
        "DFFD";
    MachineOptions options;
    options.diagnostics = std::make_shared<Diagnostics>();
    auto first = machine_with(
        program(kStack + kOpenLink + count + mov("01", "00") + count + count + mov("01", "80") + "61EDEFFC"), false,
        options);
    CHECK(first->run(100'000) == VitaMachine::End::PoweredOff);
    const Picoseconds closed = first->ernie()->now();
    CHECK(first->stay_off(100 * kMs) && first->ernie()->soc_on());
    CHECK(first->ernie()->now() > closed + 2 * 512 * kK0rClock && first->ernie()->now() < closed + kMs);
    std::unique_ptr<ErnieBoard> syscon = first->take_ernie();
    const std::uint64_t ran = syscon->instructions();
    CHECK(!first->ernie() && ran > 0);
    first.reset();
    CHECK(syscon->run_until(syscon->now() + kMs));  // nobody is at the other end
    const auto second = machine_with(std::move(syscon), true, options);
    CHECK(second->run(100) == VitaMachine::End::Asleep && second->cmep.cpu.instructions() == 1 &&
          second->scheduler.now() < kMs);
    CHECK(second->ernie()->soc_on() && second->ernie()->instructions() >= ran);
}

// The communication processor takes the power away. The syscon begins anew, at the same time and with
// what it keeps, and nothing is left in the SoC's memory.
TEST(ernie_machine_cp_power) {
    const std::string hold = mov("29", "FD") + mov("09", "02");  // P9.1, an output: the memory keeps its power
    MachineOptions options;
    options.diagnostics = std::make_shared<Diagnostics>();
    ErnieConfig config = program(kStack + kOpenLink + hold + "61EDEFFC");
    config.scratchpad = ramp(0x100, 9);
    config.battery_percent = 60;
    const auto first = machine_with(std::move(config), true, options);
    CHECK(first->run(1000) == VitaMachine::End::Asleep);
    first->set_controls({.buttons = button::up});
    first->power_from_cp(true);
    const ErnieBoard& syscon = *first->ernie();
    const Picoseconds then = syscon.now();
    CHECK(then > 0 && !syscon.soc_on() && syscon.instructions() == 0 && syscon.battery().percent == 60);
    CHECK(syscon.memory().scratchpad == ramp(0x100, 9));
    CHECK(first->run(1000) == VitaMachine::End::PoweredOff && !first->kept_memory().dram);
    CHECK(first->stay_off(100 * kMs) && syscon.now() > then && !first->cmep.diag.stopped());
    const auto second = machine_with(first->take_ernie(), true, options);
    CHECK(second->run(100) == VitaMachine::End::Asleep && second->cmep.cpu.instructions() == 1);
    // Without the syscon's own program nobody could switch it on again.
    VitaMachine other;
    other.power_from_cp(true);
    CHECK(other.cmep.diag.stopped() && other.cmep.diag.report().detail.find("--syscon firmware") != std::string::npos);
}

// Asleep: the syscon says with P9.1 that the memory keeps its power, and the machine that is
// switched on next finds what the first one left there. Everything on the SoC is gone.
TEST(ernie_machine_sleep) {
    const std::string count =
        "5300"
        "93"
        "DFFD";
    const std::string hold = mov("29", "FD");
    const std::string let_go = mov("09", "00");  // P9.1 an output
    for (const bool sleeps : {true, false}) {
        MachineOptions options;
        options.diagnostics = std::make_shared<Diagnostics>();
        const std::string off = (sleeps ? mov("09", "02") : let_go) + mov("01", "00");
        auto first = machine_with(
            program(joined({kStack, kOpenLink, let_go, hold, count, off, count, mov("01", "80"), let_go, "61EDEFFC"})),
            false, options);
        CHECK(first->arm_bus.write(armmap::dram + 0x1234, 4, 0x11223344) &&
              first->arm_bus.write(armmap::dram2 + 0x20, 4, 0x55667788) &&
              first->arm_bus.write(armmap::video_ram + 0x40, 4, 0x99AABBCC) &&
              first->arm_bus.write(armmap::scratch + 0x40, 4, 0x31415926) &&
              first->arm_bus.write(armmap::compat_ram + 0x40, 4, 0x27182818));
        CHECK(first->run(100'000) == VitaMachine::End::PoweredOff);
        CHECK(first->stay_off(100 * kMs));
        options.kept = first->kept_memory();
        CHECK(first->ernie()->memory_kept() == sleeps && !options.kept.dram == !sleeps);
        std::unique_ptr<ErnieBoard> syscon = first->take_ernie();
        first.reset();
        const auto second = machine_with(std::move(syscon), true, options);
        const auto r = [&](Addr a) {
            std::uint32_t v = 1;
            CHECK(second->arm_bus.read(a, 4, v));
            return v;
        };
        CHECK(second->run(100) == VitaMachine::End::Asleep);
        CHECK(r(armmap::dram + 0x1234) == (sleeps ? 0x11223344u : 0u) &&
              r(armmap::dram2 + 0x20) == (sleeps ? 0x55667788u : 0u));
        CHECK(r(armmap::video_ram + 0x40) == (sleeps ? 0x99AABBCCu : 0u));
        CHECK(r(armmap::scratch + 0x40) == 0 && r(armmap::compat_ram + 0x40) == 0);
        std::uint32_t v = 0;
        CHECK(second->cmep.bus.read(cmepmap::dram + 0x1234, 4, v) && v == (sleeps ? 0x11223344u : 0u));
    }
}

TEST(ernie_machine_frame) {
    const auto m = machine_with(frames());
    CmepMachine& c = m->cmep;
    const auto w = [&](Addr a, std::uint32_t v) { CHECK(c.bus.write(a, 4, v)); };
    const auto r = [&](Addr a) {
        std::uint32_t v = 0;
        CHECK(c.bus.read(a, 4, v));
        return v;
    };
    std::vector<std::string> trace;
    c.diag.set_sink([&](const std::string& line) { trace.push_back(line); });
    c.diag.enable(Channel::Mmio, true);
    CHECK(m->run(100) == VitaMachine::End::Asleep);
    w(cmepmap::gpio0 + 0x00, 1u << 3);
    w(cmepmap::gpio0 + 0x14, 3u << 8);
    w(cmepmap::gpio0 + 0x38, 1u << 4);
    w(cmepmap::spi0 + 0x20, 0);
    w(cmepmap::spi0 + 0x04, 0x0201);
    w(cmepmap::spi0 + 0x04, 0x0403);
    w(cmepmap::spi0 + 0x10, 1);
    w(cmepmap::gpio0 + 0x08, 1u << 3);
    // Not at once: a frame takes its time, and the machine's clock goes to its end.
    const Picoseconds asked = m->scheduler.now();
    CHECK(r(cmepmap::spi0 + 0x28) == 0 && !(r(cmepmap::gpio0 + 0x38) & 0x10));
    CHECK(m->run(100) == VitaMachine::End::Asleep && !c.diag.stopped());
    CHECK(m->scheduler.now() - asked >= 5 * 32 * kK0rClock && m->scheduler.now() - asked < kMs);
    CHECK((r(cmepmap::gpio0 + 0x38) & 0x10) && r(cmepmap::spi0 + 0x2C) == 0 && r(cmepmap::spi0 + 0x28) == 3);
    CHECK(r(cmepmap::spi0) == 0x1211);
    CHECK(r(cmepmap::spi0) == 0x1413);
    CHECK(r(cmepmap::spi0) == 0xFF15);
    // The SoC's bytes in the syscon's RAM; the fifth is the idle line.
    const ByteSpan ram = m->ernie()->ram();
    CHECK(part(ram, 0xFFE40 - K0rCpu::kRamBase, 5) == (Bytes{1, 2, 3, 4, 0xFF}));
    for (const std::string& line : trace)
        CHECK(line.find("syscon") == std::string::npos);  // its own accesses are not the machine's
    // With the port off there is nobody to clock bytes for.
    w(cmepmap::gpio0 + 0x0C, 1u << 3);
    w(cmepmap::spi0 + 0x10, 0);
    w(cmepmap::gpio0 + 0x08, 1u << 3);
    CHECK(m->run(100) == VitaMachine::End::Stopped && c.diag.report().kind == "syscon");
}

TEST(ernie_bad_input) {
    const auto refused = [](const char* what, const std::function<void(ErnieConfig&)>& change) {
        ErnieConfig config = program("EFFE");
        change(config);
        Diagnostics diag;
        try {
            ErnieBoard board(std::move(config), diag);
        } catch (const FormatError& e) {
            return std::string(e.what()).find(what) != std::string::npos;
        }
        return false;
    };
    CHECK(refused("flash", [](ErnieConfig& c) { c.flash.pop_back(); }));
    CHECK(refused("scratchpad", [](ErnieConfig& c) { c.scratchpad.pop_back(); }));
    CHECK(refused("block 9", [](ErnieConfig& c) { c.flash[kNvsJournalBase + 9 * 0x400] = 0x55; }));
    ErnieConfig blank = program("EFFE");
    std::fill_n(blank.flash.begin() + kNvsJournalBase, kNvsJournalSize, std::uint8_t{0xFF});
    BoardRig rig(std::move(blank));
    CHECK(rig.board.step());
}

// MOV A, #n; MOV !0FFABH, A: 0xAC is what a program tells its watchdog, and anything else resets the chip.
TEST(ernie_watchdog) {
    BoardRig fed(program("51AC9FABFFEFFE"));
    for (int n = 0; n < 4; n++)
        CHECK(fed.board.step());
    CHECK(!fed.diag.stopped());
    BoardRig reset(program("51009FABFFEFFE"));
    for (int n = 0; n < 4 && reset.board.step(); n++) {
    }
    CHECK(reset.diag.stopped() && reset.diag.report().detail.rfind("WDTE: ", 0) == 0);

    // As in a shop's console: it runs, and while the chip sleeps too. BR $; HALT; STOP, each again and again.
    for (const char* code : {"EFFE", "61EDEFFC", "61FDEFFC"}) {
        ErnieConfig config = program(code);
        config.flash[0xC0] = 0x7F;
        BoardRig alone(std::move(config));
        CHECK(alone.board.run_until(4'369 * kMs));
        CHECK(!alone.board.run_until(4'370 * kMs) &&
              alone.diag.report().detail == "WDTE: nobody feeds the watchdog, and the chip resets");
    }
}

TEST(ernie_kept_ram) {
    BoardRig rig(program("EFFE"));
    const Bytes kept = make_kept_ram(ramp(0x100));
    const ByteSpan ram = rig.board.ram();
    const std::size_t at = kKeptRamBase - K0rCpu::kRamBase;
    CHECK(std::equal(kept.begin(), kept.end(), ram.begin() + at));
    for (std::size_t i = 0; i < ram.size(); ++i)
        CHECK((i >= at && i < at + kept.size()) || ram[i] == 0);

    ErnieConfig config = program("EFFE");
    const Bytes nvs = ramp(0xB60, 7);
    const Bytes journal = make_nvs_journal(nvs);
    std::ranges::copy(journal, config.flash.begin() + kNvsJournalBase);
    config.scratchpad = ramp(0x100);
    config.clock = 77;
    const BoardRig again(std::move(config));
    const ErnieBoard::Memory memory = again.board.memory();
    CHECK(memory.clock == 77 && memory.scratchpad == ramp(0x100));
    CHECK(memory.nvs.size() == kNvsStoreSize && std::equal(nvs.begin(), nvs.end(), memory.nvs.begin()));
}

// --- the real firmware -----------------------------------------------------------------

const Bytes& real_image() {
    static const Bytes image = [] {
        const std::filesystem::path firmware = env_or_skip("VITAEMU_FW_365");
        const std::filesystem::path keys = env_or_skip("VITAEMU_KEYS");
        const KeysPage page = KeysPage::load(keys / "keys_page.txt");
        const PupImages pup = unpack_pup_to_memory(firmware / "PSP2UPDAT.PUP", KeyStore::load_sceutils_dir(keys));
        for (const Bytes& package : pup.syscon_updates) {
            if (syscon_update_header(package).hardware_info == kSysconBoard)
                return syscon_flash_image(decrypt_syscon_update(package, page.syscon_update_key(kSysconBoard)));
        }
        throw TestFailure("no syscon firmware for this board");
    }();
    return image;
}

ErnieConfig real(ByteSpan journal, bool button) {
    ErnieConfig config{real_image(), ramp(0x100, 9), button};
    std::ranges::copy(journal, config.flash.begin() + kNvsJournalBase);
    return config;
}
Bytes journal_of(const BoardRig& rig) {
    const ByteSpan j = rig.board.flash().subspan(kNvsJournalBase, kNvsJournalSize);
    return {j.begin(), j.end()};
}
void must_run(BoardRig& rig, Picoseconds time) {
    rig.until(time);
    if (rig.diag.stopped()) {
        throw TestFailure(rig.diag.report().kind + " at " + std::to_string(rig.diag.report().pc) + ": " +
                          rig.diag.report().detail);
    }
}

TEST(ernie_real_button_up) {
    const Bytes nvs = ramp(0xB60, 7);
    BoardRig rig(real(make_nvs_journal(nvs), false));
    std::uint64_t before = 0;
    while (rig.board.now() < 6000 * kMs && rig.board.step()) {
        CHECK(!rig.board.board_power() && !rig.board.link_open());
        if (rig.board.now() < 5000 * kMs)
            before = rig.board.instructions();
    }
    must_run(rig, 6000 * kMs);
    CHECK(rig.board.instructions() - before < 500'000);
    const Bytes journal = journal_of(rig);
    const Bytes store = read_nvs_journal(journal);
    CHECK(std::equal(nvs.begin(), nvs.end(), store.begin()) && erased(sub(store, 0xB60, 0xF40 - 0xB60)) &&
          !erased(sub(store, 0xF40, 0x40)));
    BoardRig again(real(journal, false));
    must_run(again, 4500 * kMs);
    CHECK(journal_of(again) == journal);
}

TEST(ernie_real_button_held) {
    BoardRig rig(real(make_nvs_journal(ramp(0xB60, 7)), true));
    Picoseconds power = 0;
    Picoseconds link = 0;
    Picoseconds ready = 0;
    while (rig.board.now() < 4000 * kMs && rig.board.step()) {
        const auto note = [&](Picoseconds& at, bool on) {
            if (on && !at)
                at = rig.board.now();
            CHECK(on == (at != 0));  // it stays on
        };
        note(power, rig.board.board_power());
        note(link, rig.board.link_open());
        if (!ready && rig.board.drives_high(1, 7))
            ready = rig.board.now();
    }
    must_run(rig, 4000 * kMs);
    std::printf("power %.2f ms, link %.2f ms, P1.7 %.2f ms\n", in_ms(power), in_ms(link), in_ms(ready));
    CHECK(1500 * kMs < power && power < link && link < ready && link < 2500 * kMs);
    const Bytes pad = ramp(0x100, 9);
    CHECK(std::equal(pad.begin(), pad.end(), rig.board.ram().begin() + (kKeptRamBase + 0x0E - K0rCpu::kRamBase)));
}

TEST(ernie_real_same_twice) {
    const auto run = [] {
        BoardRig rig(real(make_nvs_journal(ramp(0xB60, 7)), true));
        must_run(rig, 2500 * kMs);
        Bytes all(rig.board.flash().begin(), rig.board.flash().end());
        all.insert(all.end(), rig.board.ram().begin(), rig.board.ram().end());
        return std::make_tuple(rig.board.now(), rig.board.instructions(), sha256(all));
    };
    CHECK(run() == run());
}

TEST(ernie_real_journal) {
    BoardRig formats(real(Bytes(kNvsJournalSize, 0xFF), false));
    BoardRig ours(real(make_nvs_journal(Bytes(0xB60, 0xFF)), false));
    must_run(formats, 4500 * kMs);
    must_run(ours, 4500 * kMs);
    CHECK(journal_of(formats) == journal_of(ours));
}

// The flash's own times change when things happen, and nothing that is in the end written.
TEST(ernie_real_flash_times) {
    const auto after = [](ByteSpan journal, bool times) {
        ErnieConfig config = real(journal, false);
        config.device_times = times;
        BoardRig rig(std::move(config));
        must_run(rig, 6000 * kMs);
        return journal_of(rig);
    };
    for (const Bytes& journal : {make_nvs_journal(ramp(0xB60, 7)), Bytes(kNvsJournalSize, 0xFF)})
        CHECK(after(journal, true) == after(journal, false));
}

// --- the link, with this test as the SoC -----------------------------------------------

std::uint8_t packet_sum(ByteSpan data) {
    return static_cast<std::uint8_t>(~std::accumulate(data.begin(), data.end(), 0u));
}
std::uint16_t sealed_sum(ByteSpan data) {
    return static_cast<std::uint16_t>(~std::accumulate(data.begin(), data.end(), 0u));
}

struct Soc {
    struct Answer {
        std::uint8_t result = 0xFF;
        Bytes data;
        unsigned frames = 0;
    };
    BoardRig rig;
    Bytes tx, rx;
    bool done = false;
    Picoseconds longest = 0;
    // What came to the syscon from outside, for another board that is to hear the same.
    struct Event {
        std::function<void(ErnieBoard&)> what;
        Picoseconds time;
        std::uint64_t instructions;
        Bytes ram;
    };
    std::vector<Event> events;
    Bytes given;  // the bytes that it received

    void happens(std::function<void(ErnieBoard&)> what) {
        const ErnieBoard& b = rig.board;
        events.push_back({std::move(what), b.now(), b.instructions(), Bytes(b.ram().begin(), b.ram().end())});
        events.back().what(rig.board);
    }

    // `held`: the buttons down from `pressed` on.
    explicit Soc(ErnieConfig config, std::uint32_t held = 0, Picoseconds pressed = 0) : rig(std::move(config)) {
        if (held) {
            rig.until(pressed);
            rig.board.set_controls({.buttons = held});
        }
        rig.board.on_byte([this](std::uint8_t b) {
            rx.push_back(b);
            given.push_back(rx.size() <= tx.size() ? tx[rx.size() - 1] : std::uint8_t{0xFF});
            return given.back();
        });
        rig.board.on_frame_done([this](bool level) { done = level; });
        while (!rig.board.link_open() && rig.board.now() < pressed + 3500 * kMs && rig.board.step()) {
        }
        must_run(rig, rig.board.now() + 40 * kMs);
        CHECK(rig.board.link_open());
    }
    // One frame. Its answer, with the checksum and the ending checked.
    Answer frame(ByteSpan request) {
        tx.assign(request.begin(), request.end());
        rx.clear();
        const Picoseconds start = rig.board.now();
        happens([](ErnieBoard& b) { b.request(true); });
        while (done && rig.board.step()) {  // it starts: low
        }
        while (!done && rig.board.now() < start + 100 * kMs && rig.board.step()) {
        }
        CHECK(done && !rig.diag.stopped());
        longest = std::max(longest, rig.board.now() - start);
        happens([](ErnieBoard& b) { b.request(false); });
        must_run(rig, rig.board.now() + kMs / 2);
        CHECK(rx.size() > 4 && rx[2] >= 2 && rx.size() >= rx[2] + 3u &&
              packet_sum(ByteSpan(rx).first(rx[2] + 2)) == rx[rx[2] + 2]);
        return {rx[3], part(rx, 4, rx[2] - 2), 1};
    }
    static Bytes packet(std::uint16_t command, ByteSpan payload) {
        Bytes p = {static_cast<std::uint8_t>(command), static_cast<std::uint8_t>(command >> 8),
                   static_cast<std::uint8_t>(payload.size() + 1)};
        p.insert(p.end(), payload.begin(), payload.end());
        p.push_back(packet_sum(p));
        if (p.size() & 1)
            p.push_back(0xFF);
        return p;
    }
    Answer command(std::uint16_t number, ByteSpan payload = {}) {
        const Bytes p = packet(number, payload);
        for (unsigned n = 1; n < 60; ++n) {
            Answer a = frame(p);
            a.frames = n;
            if (a.result < 0x80)
                return a;
            must_run(rig, rig.board.now() + kMs);
        }
        throw TestFailure("a command that is never answered");
    }
    Bytes good(std::uint16_t number, ByteSpan payload = {}) {
        const Answer a = command(number, payload);
        if (a.result != 0)
            throw TestFailure("a command was refused");
        return a.data;
    }

    // Up to 0x80 bytes a frame; it is 0x20 to begin with, too short for a handshake.
    void long_frames() {
        const Bytes setting = {0x12, 0};
        good(0x0080, setting);
    }

    // Both sides prove themselves. Gives the session key of keyset 0xF, nothing for 0xB.
    // Keyset 0xF ends with a phrase both sides know, and we do not: without one the syscon
    // refuses ours and sends its own, which is what comes back then.
    Bytes handshake(const SysconKeyset& keys, std::uint8_t slot, const Bytes& phrase = {}) {
        const std::uint16_t number = slot == 0xB ? 0xA0 : 0xD0;
        const Bytes zero(16);
        const Bytes mine = ramp(8, 0x31);
        const auto step = [&](std::uint8_t n, ByteSpan body, std::uint8_t status = 0) {
            Bytes p(40);
            p[0] = 0x30;
            p[1] = n;
            p[3] = slot;
            std::ranges::copy(body, p.begin() + 8);
            const Bytes answer = good(number, p);
            CHECK(answer.size() == 40 && answer[1] == n + 1 && answer[2] == status);
            return part(answer, 8, 32);
        };
        const Bytes challenge = part(step(0, {}), 0, 8);
        Bytes proof = mine;
        proof.insert(proof.end(), challenge.begin(), challenge.end());
        proof.insert(proof.end(), keys.data.begin(), keys.data.end());
        const Bytes theirs = aes_cbc_decrypt(keys.key_b, zero, step(2, aes_cbc_encrypt(keys.key_a, zero, proof)));
        CHECK(part(theirs, 0, 8) == challenge && part(theirs, 8, 8) == mine);
        if (slot == 0xB)
            return {};
        const bool known = !phrase.empty();
        Bytes seed = challenge;
        Bytes last = known ? phrase : ramp(16, 0x77);
        seed.insert(seed.end(), mine.begin(), mine.end());
        last.resize(32);
        const Bytes session = aes_cbc_encrypt(keys.master, zero, seed);
        const Bytes back = aes_cbc_decrypt(session, zero, step(4, aes_cbc_encrypt(session, zero, last), known ? 0 : 3));
        CHECK(part(back, 16, 16) == zero && (back == last) == known);
        return known ? session : part(back, 0, 16);
    }
    // A sealed read (no data) or write of 32 bytes.
    Answer sealed(const Bytes& session, unsigned offset, unsigned sequence, ByteSpan data = {}) {
        Bytes p(14);
        wr16(p, 0, static_cast<std::uint16_t>(offset));
        wr16(p, 2, 0x20);
        wr32(p, 4, sequence);
        p.insert(p.end(), data.begin(), data.end());
        const std::uint16_t sum = sealed_sum(p);
        p.push_back(static_cast<std::uint8_t>(sum));
        p.push_back(static_cast<std::uint8_t>(sum >> 8));
        Answer a = command(data.empty() ? 0xD2 : 0xD3, aes_cbc_encrypt(session, Bytes(16), p));
        if (a.result == 0) {
            a.data = aes_cbc_decrypt(session, Bytes(16), a.data);
            const std::size_t end = a.data.size() - 2;
            CHECK(rd16(a.data, 0) == offset && rd32(a.data, 4) == sequence &&
                  sealed_sum(part(a.data, 0, end)) == rd16(a.data, end));
            a.data = part(a.data, 14, end - 14);
        }
        return a;
    }
};

const KeysPage& real_keys() {
    static const KeysPage page = KeysPage::load(std::filesystem::path(env_or_skip("VITAEMU_KEYS")) / "keys_page.txt");
    return page;
}
Bytes at(unsigned offset, unsigned size = 0x20) {
    return {static_cast<std::uint8_t>(offset), static_cast<std::uint8_t>(offset >> 8), static_cast<std::uint8_t>(size)};
}

TEST(ernie_real_commands) {
    const Bytes nvs = ramp(0xB60, 7);
    const Bytes pad = ramp(0x100, 9);
    Soc soc(real(make_nvs_journal(nvs), true));
    CHECK(soc.good(0x0001) == (Bytes{0x0D, 0x06, 0x00, 0x01}));
    CHECK(soc.good(0x0010) == (Bytes{0x14, 0xFF}));
    CHECK(soc.good(0x1100) == Bytes(4, 0xFF));  // the updater we do not have
    soc.long_frames();
    soc.handshake(real_keys().keyset(0xB), 0xB);
    CHECK(soc.good(0x1082, at(0x480)) == part(nvs, 0x480, 0x20) &&
          soc.good(0x1082, at(0xB40)) == part(nvs, 0xB40, 0x20));
    CHECK(soc.good(0x0090, at(0xE0)) == part(pad, 0xE0, 0x20));
    CHECK(soc.command(0x7F00).result == 0x3F);  // no such command
    // The supply of the memory card slot
    std::vector<bool> supply;
    soc.rig.board.on_card_power([&](bool on) { supply.push_back(on); });
    CHECK(!soc.rig.board.card_power());
    for (const bool on : {true, true, false}) {
        soc.good(0x089B, Bytes{static_cast<std::uint8_t>(on)});
        must_run(soc.rig, soc.rig.board.now() + 20 * kMs);
        CHECK(soc.rig.board.card_power() == on);
    }
    CHECK(supply == (std::vector<bool>{true, false}));
    // The chip for Wi-Fi and Bluetooth: its supply, and then out of reset
    std::vector<bool> radio;
    soc.rig.board.on_wifi_power([&](bool on) { radio.push_back(on); });
    for (const bool on : {true, false}) {
        soc.good(0x088A, Bytes{static_cast<std::uint8_t>(on)});
        must_run(soc.rig, soc.rig.board.now() + 20 * kMs);
        CHECK(!soc.rig.board.wifi_power());
        soc.good(0x088F, Bytes{static_cast<std::uint8_t>(on), 16});
        must_run(soc.rig, soc.rig.board.now() + 20 * kMs);
        CHECK(soc.rig.board.wifi_power() == on);
    }
    CHECK(radio == (std::vector<bool>{true, false}));
    std::printf("longest frame %.0f us, %.1f ms\n", static_cast<double>(soc.longest) / 1e6, in_ms(soc.rig.board.now()));
    CHECK(soc.longest < 5 * kMs);
}

// Which panel a console has is in its syscon's second hardware info (docs/hardware/display.md,
// "OLED or LCD"). No syscon firmware in this update has one, so none of its boards has an LCD.
TEST(ernie_real_no_lcd_board) {
    const std::filesystem::path firmware = env_or_skip("VITAEMU_FW_365");
    const std::filesystem::path keys = env_or_skip("VITAEMU_KEYS");
    const PupImages pup = unpack_pup_to_memory(firmware / "PSP2UPDAT.PUP", KeyStore::load_sceutils_dir(keys));
    unsigned boards = 0;
    unsigned asked = 0;
    for (const Bytes& package : pup.syscon_updates) {
        const std::uint32_t board = syscon_update_header(package).hardware_info;
        CHECK(!(board & 0x20));  // bit 5: there is a second
        boards++;
        ErnieConfig config{syscon_flash_image(decrypt_syscon_update(package, real_keys().syscon_update_key(board))),
                           ramp(0x100, 9), true};
        // Its table of commands, by their numbers, eight bytes each: after 5 comes 0x10.
        unsigned tables = 0;
        for (std::size_t at = 0; at + 48 <= config.flash.size(); at++) {
            const auto number = [&](unsigned n) { return rd16(config.flash, at + 8 * n); };
            if (number(0) == 1 && number(1) == 2 && number(2) == 3 && number(3) == 4 && number(4) == 5) {
                tables++;
                CHECK(number(5) == 0x10);
            }
        }
        CHECK(tables == 1);
        if (board == 0x00601000)
            continue;  // it writes 0xFFFAB, a register our board does not have
        const Bytes journal = make_nvs_journal(ramp(0xB60, 7));
        std::ranges::copy(journal, config.flash.begin() + kNvsJournalBase);
        Soc soc(std::move(config));
        soc.long_frames();
        soc.handshake(real_keys().keyset(0xB), 0xB);
        CHECK(rd32(soc.good(0x0005), 0) == board);
        CHECK(soc.command(0x0006).result == 0x3F);  // no such command
        asked++;
    }
    CHECK(boards == 4 && asked == 3);
}

// Power with others held says why the console starts: 0xB is the kernel's sign to look at
// the buttons for the safe mode.
TEST(ernie_real_start_buttons) {
    using namespace button;
    const struct {
        std::uint32_t held;
        std::uint8_t why;
        std::uint8_t keys[2];  // a button that is down is a 0
    } starts[] = {{power, 0x14, {0xFF, 0xBF}},
                  {power | r, 0x14, {0xFF, 0xBB}},
                  {power | ps, 0x0B, {0xFF, 0xAF}},
                  {power | ps | r | square, 0x0B, {0x7F, 0xAB}}};
    // From the start on, and by a hand on a console that is off.
    // With a clock that was kept, too.
    for (const auto& [pressed, kept] : {std::pair{0 * kMs, false}, {1000 * kMs, false}, {0 * kMs, true}}) {
        for (const auto& s : starts) {
            ErnieConfig config = real(make_nvs_journal(ramp(0xB60, 7)), pressed == 0);
            if (kept)
                config.clock = 1000;
            Soc soc(std::move(config), s.held, pressed);
            CHECK(soc.good(0x0010)[0] == s.why);
            soc.long_frames();
            soc.handshake(real_keys().keyset(0xB), 0xB);
            const Bytes keys = soc.good(0x0100);
            CHECK(keys[0] == s.keys[0] && keys[1] == s.keys[1]);
        }
    }
}

// A console whose clock has been kept starts as one that is new does, and its clock goes on.
TEST(ernie_real_kept_clock) {
    for (const Picoseconds pressed : {0 * kMs, 1000 * kMs}) {
        ErnieConfig config = real(make_nvs_journal(ramp(0xB60, 7)), pressed == 0);
        config.clock = 1000;
        BoardRig rig(std::move(config));
        if (pressed) {
            must_run(rig, pressed);
            rig.board.set_controls({.buttons = button::power});
        }
        while (!rig.board.soc_on() && rig.board.now() < 6000 * kMs && rig.board.step()) {
        }
        must_run(rig, rig.board.now());
        std::printf("pressed at %.0f ms: on %d at %.2f ms, clock %u\n", in_ms(pressed), rig.board.soc_on(),
                    in_ms(rig.board.now()), rig.board.memory().clock);
        CHECK(rig.board.soc_on());
        CHECK(rig.board.memory().clock >= 1000 && rig.board.memory().clock < 1012);
    }
}

// What the kernel's last message does: a restart puts the SoC into reset for 15 ms, "off"
// switches the board's power off until somebody presses the button.
TEST(ernie_real_restart) {
    for (const bool restart : {true, false}) {
        Soc soc(real(make_nvs_journal(ramp(0xB60, 7)), true));
        soc.long_frames();
        soc.handshake(real_keys().keyset(0xB), 0xB);
        must_run(soc.rig, soc.rig.board.now() + 100 * kMs);
        ErnieBoard& b = soc.rig.board;
        soc.frame(restart ? Soc::packet(0x0801, {})
                          : Soc::packet(0x00C0, Bytes{0, 0, 0, 0}));  // off, and all that may wake it does
        const auto soc_goes = [&](bool on, Picoseconds patience) {
            const Picoseconds start = b.now();
            while (b.soc_on() != on && b.now() < start + patience && b.step()) {
            }
            CHECK(!soc.rig.diag.stopped());
            return b.soc_on() == on;
        };
        const Picoseconds asked = b.now();
        CHECK(soc_goes(false, 1'000 * kMs));
        std::printf("reset %.1f ms after the command\n", in_ms(b.now() - asked));
        if (restart) {
            CHECK(soc_goes(true, 1'000 * kMs));
            std::printf("on again %.1f ms after the command, P9.5 %d\n", in_ms(b.now() - asked), b.board_power());
        } else {
            // The power controller takes its switch-off at once, and the button works soon after.
            while (b.board_power() && b.now() < asked + 1'000 * kMs && b.step()) {
            }
            std::printf("P9.5 low %.1f ms after the command\n", in_ms(b.now() - asked));
            CHECK(!b.board_power());
            must_run(soc.rig, b.now() + 1'000 * kMs);
            CHECK(!b.soc_on() && !b.board_power());
            b.set_controls({.buttons = button::power});
            const Picoseconds pressed = b.now();
            CHECK(soc_goes(true, 5'000 * kMs));
            std::printf("on %.2f s after the button\n", in_s(b.now() - pressed));
            b.set_controls({});
        }
        must_run(soc.rig, b.now() + 100 * kMs);
        soc.long_frames();
        soc.handshake(real_keys().keyset(0xB), 0xB);
        CHECK(soc.good(0x0100).size() == 4);
    }
}

// The same firmware after the communication processor took its power away: it comes on again, or waits for the button.
TEST(ernie_real_anew) {
    for (const bool restart : {true, false}) {
        Soc soc(real(make_nvs_journal(ramp(0xB60, 7)), true));
        soc.long_frames();
        soc.handshake(real_keys().keyset(0xB), 0xB);
        must_run(soc.rig, soc.rig.board.now() + 100 * kMs);
        const ErnieBoard::Memory was = soc.rig.board.memory();
        const auto board = soc.rig.board.anew(restart);
        const Picoseconds from = board->now();
        CHECK(from == soc.rig.board.now() && !board->soc_on() &&
              std::ranges::equal(board->flash(), soc.rig.board.flash()));
        const auto comes_on = [&](Picoseconds patience) {
            const Picoseconds end = board->now() + patience;
            while (!board->soc_on() && board->now() < end && board->step()) {
            }
            CHECK(!soc.rig.diag.stopped());
            return board->soc_on();
        };
        CHECK(comes_on(5'000 * kMs) == restart);
        if (!restart) {
            board->set_controls({.buttons = button::power});
            CHECK(comes_on(5'000 * kMs));
        }
        std::printf("on after %.2f s\n", in_s(board->now() - from));
        const ErnieBoard::Memory is = board->memory();
        CHECK(std::ranges::equal(sub(is.nvs, 0, 0xB60), sub(was.nvs, 0, 0xB60)) &&
              is.clock >= was.clock);  // behind it the firmware notes that it was off
    }
}

// Everything that a board goes through an instruction at a time, once more on boards that go as far as
// they can in one go (ErnieBoard::run_until), one of them interpreted and one translated.
TEST(ernie_real_long_runs) {
    const auto made = [](bool translated, auto&& make) {
        const bool before = std::exchange(K0rCpu::translated_by_default, translated);
        auto out = make(real(make_nvs_journal(ramp(0xB60, 7)), true));
        K0rCpu::translated_by_default = before;
        return out;
    };
    const auto soc = made(false, [](ErnieConfig config) { return std::make_unique<Soc>(std::move(config)); });
    ErnieBoard& first = soc->rig.board;
    std::mt19937 random(1);
    soc->long_frames();
    soc->handshake(real_keys().keyset(0xB), 0xB);
    must_run(soc->rig, first.now() + 100 * kMs);
    for (unsigned n = 0; n < 40; n++) {
        soc->good(n % 3 ? 0x0100 : 0x0010);
        if (n % 5 == 0) {
            soc->happens(
                [n](ErnieBoard& b) { b.set_controls({.buttons = n % 2 ? button::up : 0u, .battery = {50, 1}}); });
        }
        must_run(soc->rig, first.now() + kMs / 1000 * (random() % 20'000));
    }
    soc->happens([](ErnieBoard& b) { b.set_controls({.battery = {50, 1}}); });
    soc->frame(Soc::packet(0x00C0, Bytes{1, 0, 0, 0}));
    const auto nothing = [](ErnieBoard&) {};
    for (const bool on : {false, true}) {
        while (first.soc_on() != on && first.now() < 10'000 * kMs && first.step()) {
        }
        CHECK(first.soc_on() == on && first.memory_kept());
        soc->happens(nothing);
        must_run(soc->rig, first.now() + 1'500 * kMs);  // it does not hear its button at once
        if (!on)
            soc->happens([](ErnieBoard& b) { b.press_power(); });
    }
    soc->happens(nothing);
    std::printf("%zu events, %llu instructions in %.1f s\n", soc->events.size(),
                static_cast<unsigned long long>(first.instructions()), in_s(first.now()));

    for (const bool translated : {false, true}) {
        const auto rig =
            made(translated, [](ErnieConfig config) { return std::make_unique<BoardRig>(std::move(config)); });
        ErnieBoard& b = rig->board;
        std::size_t heard = 0;
        b.on_byte([&](std::uint8_t) { return heard < soc->given.size() ? soc->given[heard++] : std::uint8_t{0}; });
        for (const Soc::Event& e : soc->events) {
            while (b.now() < e.time && b.run_until(e.time)) {  // it ends early where the SoC goes into reset
            }
            if (rig->diag.stopped() || b.now() != e.time || b.instructions() != e.instructions ||
                !std::ranges::equal(b.ram(), e.ram)) {
                throw TestFailure((translated ? "translated, at " : "interpreted, at ") +
                                  std::to_string(e.time / 1'000'000) + " us: " + std::to_string(b.now() / 1'000'000) +
                                  " us, " + std::to_string(b.instructions()) + " instructions, not " +
                                  std::to_string(e.instructions));
            }
            e.what(b);
        }
        CHECK(heard == soc->given.size() && rig->trace == soc->rig.trace);
        CHECK(std::ranges::equal(b.flash(), first.flash()) && b.battery() == first.battery() &&
              b.sleeping() == first.sleeping());
    }
}

// Asleep, the SoC is in reset as it is when the console is off, but its memory keeps its power,
// and the button wakes it. The syscon's answer to "why did you start" says so.
TEST(ernie_real_sleep) {
    for (const unsigned mode : {0u, 1u, 0x11u}) {
        Soc soc(real(make_nvs_journal(ramp(0xB60, 7)), true));
        soc.long_frames();
        soc.handshake(real_keys().keyset(0xB), 0xB);
        must_run(soc.rig, soc.rig.board.now() + 100 * kMs);
        ErnieBoard& b = soc.rig.board;
        soc.frame(Soc::packet(0x00C0, Bytes{static_cast<std::uint8_t>(mode), 0, 0, 0}));
        const auto soc_goes = [&](bool on, Picoseconds patience) {
            const Picoseconds start = b.now();
            while (b.soc_on() != on && b.now() < start + patience && b.step()) {
            }
            CHECK(!soc.rig.diag.stopped());
            return b.soc_on() == on;
        };
        b.set_controls({.battery = {50, 1}});
        CHECK(soc_goes(false, 1'000 * kMs) && b.memory_kept() == (mode != 0));
        if (mode != 0x11) {  // that one is not to stay
            must_run(soc.rig, b.now() + 2'000 * kMs);
            CHECK(!b.soc_on() && !b.board_power() && b.memory_kept() == (mode != 0));
            CHECK(b.battery().milliamps == (mode ? -5 : -1));
            b.set_controls({.buttons = button::power, .battery = {50, 1}});
        }
        const Picoseconds asked = b.now();
        CHECK(soc_goes(true, 5'000 * kMs) && b.memory_kept() == (mode != 0));
        std::printf("mode %x: on again after %.0f ms\n", mode, in_ms(b.now() - asked));
        b.set_controls({.battery = {50, 1}});
        must_run(soc.rig, b.now() + 100 * kMs);
        soc.long_frames();
        const Bytes why = soc.good(0x0010);  // bit 7: from its sleep
        CHECK(why.at(0) == (mode == 0 ? 0x14 : mode == 1 ? 0x80 : 0x8A) && why.at(1) == 0xFF);
    }
}

// The chip asleep, carried into another board: that one goes on as the first does.
TEST(ernie_real_state) {
    const ErnieConfig config = real(make_nvs_journal(ramp(0xB60, 7)), true);
    Soc soc(config);
    soc.long_frames();
    soc.handshake(real_keys().keyset(0xB), 0xB);
    must_run(soc.rig, soc.rig.board.now() + 100 * kMs);
    ErnieBoard& first = soc.rig.board;
    first.set_controls({.battery = {50, 1}});
    CHECK(throws<NotAtRest>([&] { (void)first.state(); }));  // the SoC is on
    soc.frame(Soc::packet(0x00C0, Bytes{1, 0, 0, 0}));
    while (first.soc_on() && first.step()) {
    }
    const auto rest = [](ErnieBoard& board) {
        for (unsigned n = 0; n < 1000; n++) {
            try {
                return board.state();
            } catch (const NotAtRest&) {
                CHECK(board.step());
            }
        }
        throw std::runtime_error("the syscon does not come to rest");
    };
    // It does not hear its button at once, and one that is held then is not heard later either.
    const Bytes early = rest(first);
    for (const unsigned after : {0u, 1000u}) {
        Diagnostics quiet;
        ErnieBoard board(config, early, quiet);
        CHECK(board.run_until(board.now() + after * kMs));
        board.press_power();
        CHECK(VitaMachine::wait_for_soc(board, quiet, 5'000 * kMs) == (after != 0));
    }
    must_run(soc.rig, first.now() + 1'500 * kMs);
    first.set_controls({.buttons = button::up, .battery = {50, 1}});
    CHECK(throws<NotAtRest>([&] { (void)first.state(); }));  // a button is held
    first.set_controls({.battery = {50, 1}});
    const Bytes kept = rest(first);
    std::printf("the syscon asleep: %zu bytes\n", kept.size());

    ErnieConfig again = config;
    again.battery_percent.reset();
    Diagnostics diag;
    ErnieBoard second(again, kept, diag);
    CHECK(!second.soc_on() && second.memory_kept() && second.now() == first.now() && second.sleeping());
    CHECK(second.battery() == first.battery() && second.instructions() == first.instructions());
    const auto alike = [&] {
        return first.now() == second.now() && first.instructions() == second.instructions() &&
               std::ranges::equal(first.ram(), second.ram()) && std::ranges::equal(first.flash(), second.flash()) &&
               first.soc_on() == second.soc_on() && first.battery() == second.battery();
    };
    CHECK(alike());
    for (unsigned n = 0; n < 30; n++) {
        const Picoseconds until = first.now() + 100 * kMs;
        CHECK(first.run_until(until) && second.run_until(until) && alike());
    }
    CHECK(second.state() == rest(first));
    // Its button wakes it, held until the link is open.
    for (ErnieBoard* board : {&first, &second}) {
        board->press_power();
        while (!board->soc_on() && board->step()) {
        }
        CHECK(board->soc_on() && board->memory_kept() && !diag.stopped());
    }
    CHECK(alike());

    // The time that has gone by meanwhile is on its clock, and nothing else differs.
    Diagnostics nobody;
    ErnieBoard late(again, kept, nobody);
    ErnieBoard soon(again, kept, nobody);
    late.time_passes(7200);
    CHECK(late.memory().clock == soon.memory().clock + 7200);
    CHECK(late.memory().nvs == soon.memory().nvs && late.memory().scratchpad == soon.memory().scratchpad);
    // Bytes of something else.
    Bytes broken = kept;
    broken.pop_back();
    CHECK(throws<FormatError>([&] { ErnieBoard(again, broken, nobody); }));
    broken = kept;
    broken.push_back(0);
    CHECK(throws<FormatError>([&] { ErnieBoard(again, broken, nobody); }));
    CHECK(throws<FormatError>([&] { ErnieBoard(again, Bytes(100), nobody); }));
}

// Values and events, written down and put back.
TEST(state_both_ways) {
    struct Model {
        std::uint16_t a = 1;
        bool b = false;
        std::array<std::uint32_t, 2> c{};
        std::uint64_t first = 0, second = 0, over = 0;
        std::string fired;
        void state(State& s, Scheduler& scheduler) {
            s.scheduler(scheduler);
            s.value(a);
            s.value(b);
            for (auto& v : c)
                s.value(v);
            s.event(scheduler, first, [this] { fired += "1"; });
            s.event(scheduler, second, [this] { fired += "2"; });
            s.event(scheduler, over, [this] { fired += "3"; });
            s.end(scheduler);
        }
    };
    Model one;
    one.a = 0x1234;
    one.b = true;
    one.c = {5, 0xFFFFFFFF};
    Scheduler time;
    time.advance(50);
    one.over = time.schedule(10, [] {});
    time.advance(20);
    one.second = time.schedule(100, [] {});  // for the same moment as the next, and before it
    one.first = time.schedule(100, [] {});
    State out;
    one.state(out, time);
    const Bytes kept = out.take();

    Model two;
    Scheduler later;
    State in(kept);
    two.state(in, later);
    CHECK(two.a == 0x1234 && two.b && two.c == one.c && later.now() == 70 && later.until_next_event() == 100);
    CHECK(two.first == one.first && two.second == one.second && two.over == 0);
    CHECK(later.schedule(500, [] {}) == time.schedule(500, [] {}));
    later.advance(100);
    CHECK(two.fired == "21");

    // An event that no model speaks for would be lost.
    CHECK(throws<NotAtRest>([&] {
        State lost;
        one.state(lost, time);
    }));
    State short_one(ByteSpan(kept).first(kept.size() - 1));
    Scheduler nobody;
    CHECK(throws<FormatError>([&] { two.state(short_one, nobody); }));
}

// A battery that empties, as the syscon's own firmware takes it: it says that it charges, from the
// charger or the USB cable, says when it is low, and switches the console off before it is empty.
TEST(ernie_real_charge) {
    // From the start, and with the charger alone. What is plugged in shows at once.
    {
        ErnieConfig config = real(make_nvs_journal(ramp(0xB60, 7)), false);
        BoardRig plain(config);
        plain.board.set_controls({.usb_cable = true});
        CHECK(plain.board.battery() == Battery{});
        plain.board.set_controls({.usb_cable = true, .charger = true});
        CHECK(plain.board.battery().percent == 80 && plain.board.battery().charger && plain.board.battery().usb);
        plain.board.set_controls({.usb_cable = true});
        CHECK(!plain.board.battery().charger && plain.board.battery().usb && plain.board.battery().left_mah);
        config.battery_percent = 15;
        BoardRig given(config);
        CHECK(given.board.battery().percent == 15);
        must_run(given, 1500 * kMs);
        CHECK(given.board.battery().milliamps == -1);  // off
    }
    Soc soc(real(make_nvs_journal(ramp(0xB60, 7)), true));
    soc.long_frames();
    soc.handshake(real_keys().keyset(0xB), 0xB);
    ErnieBoard& b = soc.rig.board;
    const auto wait = [&](unsigned seconds) { must_run(soc.rig, b.now() + seconds * 1000 * kMs); };
    const auto status = [&] { return soc.good(0x0800); };
    const auto supply = [&] {  // what every answer says of it: 0x08 the charger, 0x10 the USB cable
        soc.good(0x0100);
        return soc.rx[0] & 0x18;
    };
    const auto cap = [&] { return rd16(soc.good(0x0900), 0); };
    Controls c;
    const auto set = [&](unsigned percent) {
        c.battery.percent = static_cast<std::uint8_t>(percent);
        c.battery.turn++;
        b.set_controls(c);
    };
    const auto power = [&] {
        c.buttons = button::power;
        b.set_controls(c);
        wait(4);
        c.buttons = 0;
        b.set_controls(c);
        wait(3);
    };
    wait(1);
    CHECK(b.battery() == Battery{});  // nobody spoke of it yet

    set(50);
    wait(60);
    CHECK(status() == (Bytes{0x40, 0}) && supply() == 0 && cap() == 1112 && b.battery().milliamps == -250 &&
          !b.charging_light());
    c.charger = true;
    b.set_controls(c);
    wait(10);
    CHECK(status() == (Bytes{0xE6, 0}) && supply() == 0x08 && b.charging_light() &&
          b.battery().milliamps == 950);  // 1200 less the 250 it takes
    wait(300);
    CHECK(cap() > 1180);
    set(100);
    wait(10);
    CHECK(status() == (Bytes{0x64, 0}) && !b.charging_light() && b.battery().milliamps == 0 &&
          b.battery().percent == 100);
    c.charger = false;
    c.usb_cable = true;
    b.set_controls(c);
    set(50);
    wait(10);
    CHECK(status() == (Bytes{0x50, 1}) && supply() == 0x10 &&
          b.battery().milliamps == -150);  // 100 mA for one who has not asked
    soc.good(0x089A, Bytes{3});
    wait(10);
    CHECK(status() == (Bytes{0xD2, 1}) && b.battery().milliamps == 250);
    c.usb_cable = false;
    b.set_controls(c);

    // Low: the syscon tells the console, and only then.
    CHECK(soc.good(0x0003)[2] == 0);
    set(11);
    wait(40);
    CHECK(soc.good(0x0003)[2] == 0x0B);

    // Nearly empty: off, and the button does nothing until there is something in it.
    set(5);
    wait(40);
    CHECK(b.soc_on() && b.board_power());
    set(3);
    wait(30);
    CHECK(!b.soc_on() && !b.link_open() && !b.board_power() && !b.memory_kept() && b.battery().milliamps == -1);
    wait(130);
    power();
    CHECK(!b.board_power());
    c.charger = true;
    b.set_controls(c);
    wait(40);
    CHECK(b.battery().milliamps == 1199 && b.charging_light());  // it charges while it is off
    set(20);
    wait(130);
    power();
    CHECK(b.board_power() && b.soc_on());
}

// The battery commands of the kernel's driver, and a change at run time.
TEST(ernie_real_battery) {
    Soc soc(real(make_nvs_journal(ramp(0xB60, 7)), true));
    soc.long_frames();
    soc.handshake(real_keys().keyset(0xB), 0xB);
    must_run(soc.rig, soc.rig.board.now() + 100 * kMs);
    const auto word = [](unsigned v) { return Bytes{static_cast<std::uint8_t>(v), static_cast<std::uint8_t>(v >> 8)}; };
    const auto read = [&](std::uint16_t command) { return soc.good(command); };
    CHECK(read(0x0800) == (Bytes{0x40, 0}));  // a battery, and no charger
    CHECK(read(0x0900) == word(1768) && read(0x0901) == word(3950));
    CHECK(read(0x0981) == word(2981) && read(0x098B) == word(2981));  // tenths of a kelvin
    CHECK(read(0x0982) == word(2210) && read(0x098A) == word(2210));
    CHECK(read(0x0983) == word(0x10000 - 250) && read(0x0984) == word(1768 * 60 / 250));
    CHECK(read(0x0985) == (Bytes{100, 1}) && read(0x098C) == word(30));
    CHECK(read(0x0980).size() == 6);
    CHECK(read(0x0880).size() == 2 && read(0x0881).size() == 2);  // the chips' versions

    // The firmware asks again every few seconds.
    const auto after = [&](const Battery& battery) {
        soc.rig.board.set_battery(battery);
        must_run(soc.rig, soc.rig.board.now() + 6000 * kMs);
    };
    Battery next;
    next.percent = 42;
    next.charger = true;
    next.milliamps = 1200;
    next.millivolts = 3800;
    next.temperature = 310;
    after(next);
    CHECK(read(0x0800) == (Bytes{0xE6, 0}));  // on the adapter, a battery, charging
    CHECK(read(0x0900) == word(928) && read(0x0901) == word(3800) && read(0x0983) == word(1200) &&
          read(0x0981) == word(3041));
    next.percent = 100;
    next.milliamps = 0;
    after(next);
    CHECK(read(0x0800) == (Bytes{0x64, 0}) && read(0x0900) == word(2210));  // full: no longer charging
    after(Battery{});
    CHECK(read(0x0800) == (Bytes{0x40, 0}));
}

// The sticks, as the controller driver asks for them: left x and y, right x and y, 0 left or up. The chip
// converts them only after command 0x0180. The factory's calibration is why a stick that has only been to one
// side is in the middle again when it is let go.
TEST(ernie_real_sticks) {
    Soc soc(real(make_nvs_journal(ramp(0xB60, 7), factory_own_nvs()), true));
    soc.long_frames();
    soc.handshake(real_keys().keyset(0xB), 0xB);
    using Sticks = std::array<std::uint8_t, 4>;
    const auto held = [&](const Sticks& sticks, std::uint16_t command) {
        Controls c;
        c.sticks = sticks;
        soc.rig.board.set_controls(c);
        must_run(soc.rig, soc.rig.board.now() + 100 * kMs);
        const Bytes answer = soc.good(command);
        CHECK(answer.size() >= 8);
        return part(answer, 4, 4);
    };
    const Bytes rest(4, 0x80);
    CHECK(held({0, 255, 0, 255}, 0x0101) == rest);  // not asked to look yet
    soc.good(0x0180, Bytes{1});
    const Bytes calibration = soc.good(0x0182);
    CHECK(calibration == part(factory_own_nvs(), 0x30, 16));
    const auto near_rest = [](std::uint8_t v) { return v >= 0x7C && v <= 0x84; };
    const Bytes right = held({255, 0x80, 0x80, 0x80}, 0x0101);
    const Bytes let_go = held({0x80, 0x80, 0x80, 0x80}, 0x0101);
    CHECK(right[0] == 0xFF && std::ranges::all_of(let_go, near_rest));
    for (const std::uint16_t command : {std::uint16_t{0x0101}, std::uint16_t{0x0104}}) {
        CHECK(held({0, 0, 0, 0}, command) == Bytes(4, 0));
        CHECK(held({255, 255, 255, 255}, command) == Bytes(4, 0xFF));
        for (const std::uint8_t end : {std::uint8_t{0}, std::uint8_t{255}}) {
            for (unsigned axis = 0; axis < 4; axis++) {
                Sticks sticks{0x80, 0x80, 0x80, 0x80};
                sticks[axis] = end;
                const Bytes got = held(sticks, command);
                for (unsigned k = 0; k < 4; k++)
                    CHECK(k == axis ? got[k] == end : near_rest(got[k]));
            }
        }
        const Bytes part_way = held({64, 200, 180, 90}, command);  // more than half way on the right side of the middle
        CHECK(part_way[0] < 0x70 && part_way[1] > 0x90 && part_way[2] > 0x90 && part_way[3] < 0x70);
    }
    CHECK(soc.good(0x0182) == calibration);  // nothing wider was seen

    Soc untouched(real(make_nvs_journal(ramp(0xB60, 7), factory_own_nvs()), true));
    untouched.long_frames();
    untouched.handshake(real_keys().keyset(0xB), 0xB);
    untouched.good(0x0180, Bytes{1});
    must_run(untouched.rig, untouched.rig.board.now() + 100 * kMs);
    const Bytes answer = part(untouched.good(0x0101), 4, 4);
    CHECK(std::ranges::all_of(answer, near_rest));
}

// The buttons, as the SoC's drivers ask for them.
TEST(ernie_real_controls) {
    Soc soc(real(make_nvs_journal(ramp(0xB60, 7)), true));
    soc.long_frames();
    soc.handshake(real_keys().keyset(0xB), 0xB);
    must_run(soc.rig, soc.rig.board.now() + 50 * kMs);  // the button that switched it on is up
    const Bytes nothing = soc.good(0x0100);
    CHECK(nothing.size() == 4 && nothing[0] == 0xFF && nothing[1] == 0xFF && nothing[2] == 0xFF);
    // Each is one bit of the answer, low, in the place that the SoC's driver looks at
    const struct {
        std::uint32_t button;
        unsigned byte, bit;
    } places[] = {
        {button::up, 0, 0},       {button::right, 0, 1},  {button::down, 0, 2},      {button::left, 0, 3},
        {button::triangle, 0, 4}, {button::circle, 0, 5}, {button::cross, 0, 6},     {button::square, 0, 7},
        {button::select, 1, 0},   {button::l, 1, 1},      {button::r, 1, 2},         {button::start, 1, 3},
        {button::ps, 1, 4},       {button::power, 1, 6},  {button::volume_up, 2, 0}, {button::volume_down, 2, 1}};
    for (const auto& p : places) {
        Controls c;
        c.buttons = p.button;
        soc.rig.board.set_controls(c);
        Bytes wanted = nothing;
        Bytes got = soc.good(0x0100);
        wanted[p.byte] = static_cast<std::uint8_t>(wanted[p.byte] & ~(1u << p.bit));
        got[3] = wanted[3];
        CHECK(got == wanted);
        soc.rig.board.set_controls({});
        CHECK(part(soc.good(0x0100), 0, 3) == part(nothing, 0, 3));
    }
}

// The fingers, as the SoC's touch driver asks for them: 60 bytes for each side, six for each finger, which
// begin with its number, or 0x80 for none. The lines of the back begin at the pad's own upper edge.
TEST(ernie_real_touch) {
    Soc soc(real(make_nvs_journal(ramp(0xB60, 7)), true));
    soc.long_frames();
    soc.handshake(real_keys().keyset(0xB), 0xB);
    soc.good(0x088F, Bytes{0, 12});  // the driver starts both panels anew and asks what they are
    must_run(soc.rig, soc.rig.board.now() + 1 * kMs);
    soc.good(0x088F, Bytes{1, 12});
    must_run(soc.rig, soc.rig.board.now() + 100 * kMs);
    CHECK(soc.good(0x0380).size() >= 8);
    soc.good(0x0381, Bytes{1, 0x06, 1, 0xB4});  // both sides, with six fingers and four, every 11 ms
    const auto look = [&](const Controls& c) {
        soc.rig.board.set_controls(c);
        for (int again = 0; again < 3; again++) {  // it answers with what it has, and looks anew
            must_run(soc.rig, soc.rig.board.now() + 20 * kMs);
            (void)soc.good(0x0300);
        }
        must_run(soc.rig, soc.rig.board.now() + 20 * kMs);
        const Bytes answer = soc.good(0x0300);
        CHECK(answer.size() >= 120);
        return answer;
    };
    const auto finger = [](const Bytes& answer, unsigned side, unsigned n) {
        return part(answer, 60 * side + 6 * n, 6);
    };
    const auto made = [](std::uint8_t id, unsigned x, unsigned y) {
        return Bytes{id,
                     static_cast<std::uint8_t>(x),
                     static_cast<std::uint8_t>(x >> 8),
                     static_cast<std::uint8_t>(y),
                     static_cast<std::uint8_t>(y >> 8),
                     128};
    };
    const auto none = [&](const Bytes& answer, unsigned side, unsigned n) {
        return (finger(answer, side, n)[0] & 0x80) != 0;
    };
    const Bytes nobody = look({});
    for (unsigned n = 0; n < 6; n++)
        CHECK(none(nobody, 0, n) && (n >= 4 || none(nobody, 1, n)));
    Controls c;
    c.front[0] = {true, 0, 0};
    c.front[2] = {true, 1919, 1087};
    c.front[5] = {true, 700, 300};
    c.back[0] = {true, 5, 108};
    c.back[1] = {true, 1000, 500};
    c.back[3] = {true, 1919, 889};
    const Bytes many = look(c);
    CHECK(finger(many, 0, 0) == made(0, 0, 0) && none(many, 0, 1) && finger(many, 0, 2) == made(2, 1919, 1087) &&
          finger(many, 0, 5) == made(5, 700, 300));
    CHECK(finger(many, 1, 0) == made(0, 5, 0) && finger(many, 1, 1) == made(1, 1000, 392) && none(many, 1, 2) &&
          finger(many, 1, 3) == made(3, 1919, 781));
    c.front[2].down = c.back[1].down = false;
    c.back[0].y = 0;
    c.back[3].y = 1087;  // beside the pad: its edge
    const Bytes fewer = look(c);
    CHECK(none(fewer, 0, 2) && !none(fewer, 0, 0) && none(fewer, 1, 1) && finger(fewer, 1, 0) == made(0, 5, 0) &&
          finger(fewer, 1, 3) == made(3, 1919, 781));
    CHECK(none(look({}), 1, 0));
}

// The headphones' socket, as the SoC's drivers ask for it, and the supply of the remote in their cable.
TEST(ernie_real_headphones) {
    Soc soc(real(make_nvs_journal(ramp(0xB60, 7)), true));
    soc.long_frames();
    soc.handshake(real_keys().keyset(0xB), 0xB);
    must_run(soc.rig, soc.rig.board.now() + 50 * kMs);
    const Bytes empty = soc.good(0x0100);
    CHECK(empty.size() == 4 && !(empty[3] & 8));
    for (const Jack jack : {Jack::headphones, Jack::headset, Jack::headphones}) {
        soc.rig.board.set_controls({.jack = jack});
        must_run(soc.rig, soc.rig.board.now() + 20 * kMs);
        Bytes in = soc.good(0x0100);
        CHECK(in[3] & 8);
        in[3] &= ~8;
        CHECK(in == empty);  // and nothing else changes
        if (jack == Jack::headset)
            continue;  // one goes out as the other goes in
        soc.rig.board.set_controls({});
        must_run(soc.rig, soc.rig.board.now() + 20 * kMs);
        CHECK(soc.good(0x0100) == empty);
    }
    // The driver has the remote's supply switched on, and is told once it is.
    const auto told = [&] {
        must_run(soc.rig, soc.rig.board.now() + 20 * kMs);
        return (soc.good(0x0003).at(0) & 2) != 0;
    };
    CHECK(!told());
    soc.good(0x0899, Bytes{1});
    CHECK(told());
    soc.good(0x0899, Bytes{0});
    CHECK(!told());
}

// What is in the multi connector, as the kernel's USB driver asks for it: with none of the bits
// 0xFB00 set, it makes port 2 a host's. A network adapter goes in, out, and in again.
TEST(ernie_real_connector) {
    Soc soc(real(make_nvs_journal(ramp(0xB60, 7)), true));
    soc.long_frames();
    soc.handshake(real_keys().keyset(0xB), 0xB);
    const auto plug = [&] {
        must_run(soc.rig, soc.rig.board.now() + 500 * kMs);
        const Bytes answer = soc.good(0x0103);
        CHECK(answer.size() >= 2);
        std::printf("%02x%02x\n", answer[1], answer[0]);
        return (answer[1] << 8 | answer[0]) & 0xFB00;
    };
    const int empty = plug();
    CHECK(empty != 0);
    for (int again = 0; again < 2; again++) {
        soc.rig.board.set_controls({.network_adapter = true});
        CHECK(plug() == 0);
        soc.rig.board.set_controls({});
        CHECK(plug() == empty);
    }
}

// The NVS is closed until the handshake with keyset 0xB; to one who asks before
// it closes the link and lowers P1.7. The board keeps its power (P9.5).
TEST(ernie_real_too_early) {
    Soc soc(real(make_nvs_journal(ramp(0xB60, 7)), true));
    CHECK(soc.rig.board.board_power() && soc.frame(Soc::packet(0x1082, at(0x480))).result == 0x80);
    must_run(soc.rig, soc.rig.board.now() + 50 * kMs);
    CHECK(!soc.rig.board.link_open() && !soc.rig.board.drives_high(1, 7) && soc.rig.board.board_power());
}

TEST(ernie_real_sealed) {
    Bytes phrase;
    {
        Soc stranger(real(make_nvs_journal(ramp(0xB60, 7)), true));
        stranger.long_frames();
        stranger.handshake(real_keys().keyset(0xB), 0xB);
        phrase = stranger.handshake(real_keys().keyset(0xF), 0xF);
    }
    const auto run = [&phrase] {
        Bytes nvs = ramp(0xB60, 7);
        Soc soc(real(make_nvs_journal(nvs), true));
        soc.long_frames();
        soc.handshake(real_keys().keyset(0xB), 0xB);
        const Bytes key = soc.handshake(real_keys().keyset(0xF), 0xF, phrase);
        const Bytes data = ramp(0x20, 0x90);
        CHECK(soc.sealed(key, 0x40, 1).data == part(nvs, 0x40, 0x20));
        CHECK(soc.sealed(key, 0x60, 2, data).result == 0);
        CHECK(soc.sealed(key, 0x60, 3).data == data);
        CHECK(soc.sealed(key, 0x60, 9).result == 0x14);  // out of order
        std::ranges::copy(data, nvs.begin() + 0x60);
        CHECK(part(read_nvs_journal(journal_of(soc.rig)), 0, 0xB60) == nvs);
        std::size_t longest = 0;  // run of hex digits in a trace line: no contents
        for (const std::string& line : soc.rig.trace) {
            for (std::size_t at = 0; at < line.size(); ++at) {
                longest =
                    std::max(longest, std::min(line.find_first_not_of("0123456789abcdefABCDEF", at), line.size()) - at);
            }
        }
        CHECK(longest <= 8);
        const ByteSpan ram = soc.rig.board.ram();
        return std::make_tuple(soc.rig.board.now(), soc.rig.board.instructions(),
                               sha256(Bytes(ram.begin(), ram.end())));
    };
    CHECK(run() == run());
}

}  // namespace

}  // namespace vitaemu
