// Venezia's cores, with programs of our own: docs/hardware/venezia.md.
#include <memory>
#include <vector>

#include "hw/venezia/venezia.h"
#include "mep_asm.h"
#include "test_util.h"

using namespace vitaemu;
using namespace vitaemu::mepasm;

namespace {
constexpr Addr kImageAt = 0x4080'0000, kSharedAt = 0x1F84'0000;
constexpr std::uint32_t kStart = 0x0080'0000, kShared = 0xF184'0000, kBells = 0xE310'6000, kBetween = 0x004F'1000;

struct Media {
    Diagnostics diag;
    std::shared_ptr<Ram> image = std::make_shared<Ram>(0x80'0000), shared = std::make_shared<Ram>(0x2'0000);
    Venezia venezia{{{kImageAt, image}, {kSharedAt, shared}}, diag, 6};
    std::vector<std::pair<unsigned, bool>> line;
    unsigned work = 0;

    Media() {
        venezia.windows = [] { return VeneziaWindows{kImageAt, {0x1800'0000, 0x2000'0000, 0x4000'0000, 0x4800'0000}, {0x1E00'0000, 0x2000'0000, 0x2200'0000, 0x4000'0000}}; };
        venezia.on_interrupt = [this](unsigned slot, bool level) { line.emplace_back(slot, level); };
        venezia.on_work = [this] { work++; };
    }
    void load(const Asm& a) {
        const Bytes code = a.bytes();
        std::copy(code.begin(), code.end(), image->bytes().begin());
    }
    std::uint32_t word(std::size_t at) const {
        const auto b = shared->bytes().subspan(at, 4);
        return b[0] | b[1] << 8 | b[2] << 16 | static_cast<std::uint32_t>(b[3]) << 24;
    }
};

// All eight begin at the image, each with a number of its own; the ARM's ring reaches core
// 7, which passes it to core 2, which rings back.
void venezia_cores() {
    Media m;
    Asm a(kStart);
    a.jmp24(kStart + 0x200);
    a.org(kStart + 0x30 + 4 * 15);
    a.jmp24(kStart + 0x300);
    a.org(kStart + 0x30 + 4 * 17);
    a.jmp24(kStart + 0x380);
    a.org(kStart + 0x200);
    a.li(r1, 0x00C0'0018); a.stc(r1, c_cfg);  // vectors in the image, one for each channel
    a.ldc(r1, c_id); a.srli(r1, 16); a.and3(r1, r1, 7);
    a.mov(r8, r1); a.slli(r8, 2);
    a.li(r2, kShared + 0x10); a.add3(r2, r2, r8); a.or3(r3, r1, 0x100); a.sw(r3, r2);
    a.li(r2, 0x004E'0000); a.add3(r2, r2, r8); a.sw(r3, r2);  // the RAM they share
    a.li(r7, kBetween); a.mov(r4, r1); a.slli(r4, 5); a.add3(r7, r7, r4);
    a.movu16(r2, 0xFF); a.sw16(r2, 8, r7);  // hears everyone
    a.movu24(r2, 0xA0); a.stcb(r2, 6);
    a.movh(r2, 2); a.stcb(r2, 2);
    a.bnei(r1, 7, "wait");
    a.movh(r2, 0xF000); a.stcb(r2, 5);
    a.li(r2, 0x0002'8000); a.stcb(r2, 2);
    a.label("wait");
    a.movu16(r2, 0x101); a.stc(r2, c_psw);
    a.label("again"); a.sleep(); a.bra("again");
    a.org(kStart + 0x300);  // core 7: the ARM rings
    a.li(r2, kBells + 0x110); a.lw(r3, r2); a.sw(r3, r2);
    a.movi8(r3, 4); a.sw16(r3, 0x10, r7);
    a.reti();
    a.org(kStart + 0x380);  // core 2: core 7 calls
    a.lw(r3, r7); a.movi8(r2, 0); a.sw(r2, r7);
    a.li(r2, kShared + 0x40); a.sw(r3, r2);
    a.li(r2, 0x004E'001C); a.lw(r3, r2); a.li(r2, kShared + 0x44); a.sw(r3, r2);
    a.li(r2, kBells + 0x10); a.movi8(r3, 1); a.sw(r3, r2);
    a.reti();
    m.load(a);

    CHECK(m.venezia.held() && m.venezia.stays_asleep() && m.venezia.run(100).cycles == 0);
    m.venezia.hold(false);
    CHECK(m.work == 1 && !m.venezia.stays_asleep());
    const RunResult r = m.venezia.run(1000);
    CHECK(r.reason == StopReason::Sleep && r.cycles > 20 && r.cycles < 100 && m.venezia.instructions() == r.cycles && m.venezia.stays_asleep());
    for (unsigned n = 0; n < 8; n++)
        CHECK(m.word(0x10 + 4 * n) == 0x100 + n);

    m.venezia.write(0x110, 4, 1);
    CHECK(m.work == 2 && !m.venezia.stays_asleep() && m.venezia.read(0x110, 4) == 1);
    CHECK(m.venezia.run(1000).reason == StopReason::Sleep && m.venezia.stays_asleep());
    CHECK(m.word(0x40) == 0x80 && m.word(0x44) == 0x107);  // core 7 called; what it left in the shared RAM
    CHECK(m.venezia.read(0x110, 4) == 0 && m.venezia.read(0x10, 4) == 1 && m.line == (std::vector<std::pair<unsigned, bool>>{{0, true}}));
    m.venezia.write(0x10, 4, 1);
    CHECK(m.line.size() == 2 && !m.line.back().second && !m.diag.stopped());

    // Held again it hears nothing, and nothing is left of the ring back.
    m.venezia.write(0x110, 4, 1);
    m.venezia.run(1000);
    m.venezia.hold(true);
    CHECK(m.line.size() == 4 && !m.line.back().second && m.venezia.read(0x10, 4) == 0);
    m.venezia.write(0x110, 4, 1);
    CHECK(m.diag.stopped());
}

// A lock is taken by reading it: the first read of all finds 0. The timer counts the clock.
void venezia_locks() {
    Media m;
    Asm a(kStart);
    a.ldc(r1, c_id); a.srli(r1, 16); a.and3(r1, r1, 7); a.slli(r1, 2);
    a.li(r2, 0x004F'D03C); a.lw(r3, r2);
    a.li(r4, kShared); a.add3(r4, r4, r1); a.sw(r3, r4);
    a.bnei(r1, 0, "others");
    a.li(r6, 0x004F'D080); a.lw(r7, r6); a.nop(); a.nop(); a.lw(r8, r6); a.sub(r8, r7);
    a.li(r4, kShared + 0x40); a.sw(r8, r4);
    a.li(r5, 0x004F'D038); a.lw(r3, r5); a.li(r4, kShared + 0x44); a.sw(r3, r4);  // one of its own
    a.movi8(r3, 0); a.sw(r3, r5); a.lw(r3, r5); a.li(r4, kShared + 0x48); a.sw(r3, r4);  // given back, taken
    a.lw(r3, r5); a.li(r4, kShared + 0x4C); a.sw(r3, r4);
    a.li(r5, 0x004F'D568); a.lw(r3, r5); a.sw(r3, r5); a.li(r4, kShared + 0x50); a.sw(r3, r4);  // counters that are off, kept over a sleep
    a.label("others"); a.sleep(); a.bra("others");
    m.load(a);
    m.venezia.clock = [] { return std::uint64_t{0x1'0000'1000}; };
    m.venezia.hold(false);
    CHECK(m.venezia.run(1000).reason == StopReason::Sleep && !m.diag.stopped());
    unsigned got = 0;
    for (unsigned n = 0; n < 8; n++)
        got += m.word(4 * n) == 0;
    CHECK(got == 1);
    CHECK(m.word(0x40) > 0 && m.word(0x40) <= 32);
    CHECK(m.word(0x44) == 0 && m.word(0x48) == 0 && m.word(0x4C) == 1 && m.word(0x50) == 0);
}

// The counters: the clocks that passed, and those in which each core was awake. Started, stopped, cleared, chosen.
void venezia_counters() {
    Media m;
    Asm a(kStart);
    a.li(r9, 0x004F'D500); a.li(r10, kShared);
    a.ldc(r1, c_id); a.srli(r1, 16); a.and3(r1, r1, 7);
    a.bnei(r1, 0, "others");
    a.movi8(r5, 0);
    const auto keep = [&a](std::int16_t from) { a.lw16(r3, from, r9); a.add3(r4, r10, r5); a.sw(r3, r4); a.add3i(r5, r5, 4); };
    const auto command = [&a](std::int8_t v) { a.movi8(r3, v); a.sw16(r3, 0x68, r9); };
    const auto pass = [&a] { for (unsigned i = 0; i < 100; i++) a.nop(); };
    a.movu16(r3, 0x1FF); a.sw16(r3, 0x40, r9);
    pass(); keep(0x48); keep(0x80);             // 0, 1: not started yet
    command(3); keep(0x68); pass(); command(0); keep(0x68);  // 2, 3
    keep(0x48); keep(0x80); keep(0x88); pass(); keep(0x48);  // 4 to 7
    command(1); pass(); command(0); keep(0x48); // 8: it goes on from there
    a.movu16(r3, 0x100); a.sw16(r3, 0x40, r9);  // without the cores
    command(3); pass(); command(0); keep(0x48); keep(0x80);  // 9, 10
    a.label("others"); a.sleep(); a.bra("others");
    m.load(a);
    m.venezia.hold(false);
    CHECK(m.venezia.run(4000).reason == StopReason::Sleep && !m.diag.stopped());
    const auto got = [&](unsigned n) { return m.word(4 * n); };
    CHECK(got(0) == 0 && got(1) == 0 && got(2) == 1 && got(3) == 0);
    // A hundred instructions and a few more, at 21/16 clocks each.
    CHECK(got(4) >= 131 && got(4) < 151 && got(5) == got(4) && got(6) <= 21 && got(7) == got(4));
    CHECK(got(8) >= got(4) + 131 && got(8) < got(4) + 151);
    CHECK(got(9) >= 131 && got(9) < 151 && got(10) == 0);
}

// How long the turns are changes nothing, as long as they are whole ones and end where another
// processor is to hear something: cores that wake each other at odd times, and one that runs alone.
void venezia_long_turns() {
    constexpr std::uint32_t kLog = 0x2000, kLogSize = 0x400;
    Asm a(kStart);
    a.jmp24(kStart + 0x200);
    a.org(kStart + 0x30 + 4 * 17);
    a.jmp24(kStart + 0x380);
    a.org(kStart + 0x200);
    a.li(r1, 0x00C0'0018); a.stc(r1, c_cfg);
    a.ldc(r1, c_id); a.srli(r1, 16); a.and3(r1, r1, 7);
    a.li(r7, kBetween); a.mov(r4, r1); a.slli(r4, 5); a.add3(r7, r7, r4);
    a.li(r10, kShared + kLog); a.mov(r4, r1); a.slli(r4, 10); a.add3(r10, r10, r4);  // where its handler writes
    a.li(r8, 0x004F'D080);
    a.movu16(r2, 0xFF); a.sw16(r2, 8, r7);
    a.movu24(r2, 0xA0); a.stcb(r2, 6);
    a.movh(r2, 2); a.stcb(r2, 2);
    a.movu16(r2, 0x101); a.stc(r2, c_psw);
    a.bnei(r1, 0, "wait");
    a.li(r6, kShared + kLog + 8 * kLogSize);
    a.movu16(r5, 200);
    a.label("round");  // core 0: some work, the time, and a call to one of the others or to itself
    a.mov(r1, r5); a.slli(r1, 3); a.sub(r1, r5); a.and3(r1, r1, 0xFF);
    a.label("work"); a.addi(r1, -1); a.bgei(r1, 0, "work");
    a.lw(r2, r8); a.sw(r2, r6); a.addi(r6, 4);
    a.and3(r3, r5, 7); a.movi8(r2, 1); a.sll(r2, r3); a.sw16(r2, 0x10, r7);
    a.and3(r3, r5, 15); a.bnez(r3, "quiet");
    a.li(r3, kBells + 0x10); a.movi8(r2, 1); a.sw(r2, r3);  // and now and then the ARM
    a.label("quiet"); a.addi(r5, -1); a.bnez(r5, "round");
    a.label("wait"); a.sleep(); a.bra("wait");
    a.org(kStart + 0x380);  // called: the time, and after a while a call to the next one, up to core 0
    a.movi8(r9, 0); a.sw(r9, r7);
    a.lw(r9, r8); a.sw(r9, r10); a.addi(r10, 4);
    a.ldc(r9, c_id); a.srli(r9, 16); a.and3(r9, r9, 7); a.beqz(r9, "done");
    a.mov(r11, r9); a.slli(r11, 2);
    a.label("while"); a.addi(r11, -1); a.bnez(r11, "while");
    a.addi(r9, 1); a.and3(r9, r9, 7); a.movi8(r11, 1); a.sll(r11, r9); a.sw16(r11, 0x10, r7);
    a.label("done"); a.reti();

    struct Seen {
        Bytes shared;
        std::vector<std::uint64_t> rung;
        std::uint64_t instructions = 0, runs = 0;
    };
    const auto with = [&](std::uint64_t length) {
        Media m;
        Seen seen;
        m.load(a);
        m.venezia.clock = [&] { return m.venezia.instructions(); };
        m.venezia.on_interrupt = [&](unsigned, bool) {
            seen.rung.push_back(m.venezia.instructions());
            m.venezia.end_turn();
        };
        m.venezia.hold(false);
        while (!m.venezia.stays_asleep() && seen.runs < 100'000) {
            const RunResult r = m.venezia.run(length);
            CHECK(r.cycles && r.cycles <= length && r.reason != StopReason::Fault && (r.reason == StopReason::Sleep || r.cycles % 64 == 0));
            seen.runs++;
            if (m.venezia.read(0x10, 4))
                m.venezia.write(0x10, 4, 1);
        }
        seen.shared.assign(m.shared->bytes().begin(), m.shared->bytes().end());
        seen.instructions = m.venezia.instructions();
        return seen;
    };
    const Seen usual = with(64);
    CHECK(usual.instructions > 50'000 && usual.rung.size() == 24);
    for (const std::uint64_t length : {128, 7 * 64, 4096, 64'000'000}) {
        const Seen longer = with(length);
        CHECK(longer.shared == usual.shared && longer.rung == usual.rung && longer.instructions == usual.instructions);
        CHECK(longer.runs < usual.runs * 2 / 3);
    }
}

void venezia_stops() {
    const auto first = [](auto&& program) {
        auto m = std::make_unique<Media>();
        Asm a(kStart);
        program(a);
        m->load(a);
        m->venezia.hold(false);
        CHECK(m->venezia.run(1000).reason == StopReason::Fault && m->diag.stopped());
        return m->diag.report().detail;
    };
    // Where nothing is known to be: the core that asked is named.
    CHECK(!first([](Asm& a) { a.li(r1, 0x004F'6000); a.lw(r2, r1); }).empty());
    CHECK(!first([](Asm& a) { a.li(r1, 0x6000'0000); a.lw(r2, r1); }).empty());
    // A lock is not made taken by a write, and there are sixteen; the timer is not set.
    CHECK(!first([](Asm& a) { a.li(r1, 0x004F'D000); a.movi8(r2, 1); a.sw(r2, r1); }).empty());
    CHECK(!first([](Asm& a) { a.li(r1, 0x004F'D040); a.lw(r2, r1); }).empty());
    CHECK(!first([](Asm& a) { a.li(r1, 0x004F'D080); a.movi8(r2, 0); a.sw(r2, r1); }).empty());
    // Of the counters: a command and an event that are not known, and what cannot be set.
    CHECK(!first([](Asm& a) { a.li(r1, 0x004F'D568); a.movi8(r2, 2); a.sw(r2, r1); }).empty());
    CHECK(!first([](Asm& a) { a.li(r1, 0x004F'D540); a.movu16(r2, 0x200); a.sw(r2, r1); }).empty());
    CHECK(!first([](Asm& a) { a.li(r1, 0x004F'D548); a.movi8(r2, 0); a.sw(r2, r1); }).empty());
    CHECK(!first([](Asm& a) { a.li(r1, 0x004F'D584); a.lw(r2, r1); }).empty());
    // The second set of a core's registers takes no call.
    CHECK(!first([](Asm& a) { a.li(r1, kBetween + 0x810); a.movi8(r2, 1); a.sw(r2, r1); }).empty());
}
}  // namespace

void register_venezia_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["venezia_cores"] = venezia_cores;
    tests["venezia_locks"] = venezia_locks;
    tests["venezia_counters"] = venezia_counters;
    tests["venezia_long_turns"] = venezia_long_turns;
    tests["venezia_stops"] = venezia_stops;
}
