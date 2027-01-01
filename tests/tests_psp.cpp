// The PSP side: its address space, system devices, lines, DMA and display (src/hw/psp). The
// ARM's part is played here; where the core runs, it runs small programs of ours.
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "allegrex_asm.h"
#include "core/bus.h"
#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "hw/psp/kermit.h"
#include "test_util.h"

namespace vitaemu {

using namespace allegrexasm;

namespace {

constexpr Picoseconds kSecond = 1'000'000'000'000, kMillisecond = kSecond / 1000, kMicrosecond = kSecond / 1'000'000;
constexpr Addr kVideo = 0x20000000, kDram = 0x40000000;  // the ARM's memories here
constexpr Addr kArmLines = 0xE5070000, kLcdDma = 0xE5071000, kArmSram = 0xE8100000, kRegbus = 0xE8000000,
               kGrab = 0xE8300000, kGrabPorts = 0xE8301000;

struct Rig {
    Scheduler scheduler;
    Diagnostics diag;
    std::shared_ptr<Ram> edram = std::make_shared<Ram>(0x200000);
    std::shared_ptr<Ram> video = std::make_shared<Ram>(0x4000000);
    std::shared_ptr<Ram> dram = std::make_shared<Ram>(0x100000);
    Kermit kermit{scheduler, diag, edram, {{kVideo, video}, {kDram, dram}}};
    Bus arm;  // what the ARM sees of it all
    std::vector<unsigned> raised;
    unsigned pictures = 0;

    Rig() {
        arm.map_ram(kVideo, video, 0, 0x4000000, "video RAM");
        arm.map_ram(kDram, dram, 0, 0x100000, "DRAM");
        arm.map_ram(0x1C000000, edram, 0, 0x200000, "on-chip video RAM");
        arm.map_device(kArmLines, 0x1000, kermit.arm_lines());
        arm.map_device(kLcdDma, 0x1000, kermit.lcd_dma());
        arm.map_device(kArmSram, 0x1000, kermit.arm_sram());
        arm.map_device(kRegbus, 0x1000, kermit.arm_regbus());
        arm.map_device(kGrab, 0x1000, kermit.arm_grab());
        arm.map_device(kGrabPorts, 0x1000, kermit.arm_grab_ports());
        kermit.on_arm_interrupt = [this](unsigned line) { raised.push_back(line); };
        kermit.on_picture = [this] { pictures++; };
    }

    // The ARM's words, and the PSP's (physical addresses).
    void aw(Addr at, std::uint32_t v) { CHECK(arm.write(at, 4, v)); }
    std::uint32_t ar(Addr at) {
        std::uint32_t v = 0;
        CHECK(arm.read(at, 4, v));
        return v;
    }
    void pw(Addr at, std::uint32_t v) {
        if (!kermit.bus().bus().write(at, 4, v))
            throw TestFailure("write refused: " + diag.report().detail);
    }
    std::uint32_t pr(Addr at) {
        std::uint32_t v = 0;
        if (!kermit.bus().bus().read(at, 4, v))
            throw TestFailure("read refused: " + diag.report().detail);
        return v;
    }
    // The four banks as the driver sets them: 0, 1, 1 again, 3 of the 64 MiB.
    void banks() {
        const std::uint32_t at[4] = {0, 0x1000000, 0x1000000, 0x3000000};
        for (unsigned n = 0; n < 4; n++)
            aw(kGrab + 0x120 + 4 * n, (kVideo + at[n]) | 1);
    }
    // A program in the SRAM, where the core starts.
    void boot(const Asm& a) {
        CHECK(kermit.bus().bus().write_block(pspmap::sram, a.bytes()));
        kermit.set_reset(false);
    }
    void healthy() const {
        if (diag.stopped())
            throw TestFailure("stopped: " + diag.report().kind + ": " + diag.report().detail);
    }
    // True if this stopped the run; the report's detail must say `about`.
    bool stops(const std::function<void()>& f, const std::string& about) const {
        CHECK(!diag.stopped());
        (void)throws<TestFailure>(f);  // a check in f may fail, as the run has stopped
        return diag.stopped() && diag.report().detail.find(about) != std::string::npos;
    }
};

constexpr std::uint32_t kBoot = 0xBFC00000, kUncachedMain = 0xA8000000;

// Stores `value` at a physical address, through the uncached segment.
void set(Asm& a, Addr at, std::uint32_t value) {
    a.li(t0, 0xA0000000u | at);
    a.li(t1, value);
    a.sw(t1, 0, t0);
}

TEST(psp_memories) {
    Rig rig;
    rig.banks();
    // One word, seen from both sides through each window.
    rig.pw(pspmap::edram + 0x1234 * 4, 11);
    CHECK(rig.ar(0x1C000000 + 0x1234 * 4) == 11);
    CHECK(rig.pr(pspmap::edram + 3 * pspmap::edram_size + 0x1234 * 4) == 11);
    const std::uint32_t at[4] = {0, 0x1000000, 0x1000000, 0x3000000};
    for (unsigned n = 0; n < 4; n++) {
        rig.aw(kVideo + at[n] + 0x40, 100 + n);
        CHECK(rig.pr(pspmap::main + n * pspmap::bank_size + 0x40) == 100 + n);
        rig.pw(pspmap::main + n * pspmap::bank_size + 0x44, 200 + n);
        CHECK(rig.ar(kVideo + at[n] + 0x44) == 200 + n);
        CHECK(rig.ar(kGrab + 0x120 + 4 * n) == ((kVideo + at[n]) | 1));
    }
    rig.pw(pspmap::main + pspmap::bank_size + 0x80, 7);
    CHECK(rig.pr(pspmap::main + 2 * pspmap::bank_size + 0x80) == 7);  // bank 2 is bank 1
    rig.aw(kRegbus + 4, 10);
    rig.aw(kArmSram + 0x120, 33);
    CHECK(rig.pr(pspmap::sram + 0x120) == 33);
    rig.pw(pspmap::sram + 0x124, 44);
    CHECK(rig.ar(kArmSram + 0x124) == 44);
    rig.pw(pspmap::scratchpad + 8, 55);
    CHECK(rig.pr(pspmap::scratchpad + 8) == 55);

    // The core's segments: what it writes uncached in kernel space the ARM has at once.
    Asm a(kBoot);
    a.li(t0, kUncachedMain + 0x3000100);  // bank 3
    a.li(t1, 0x600D);
    a.sw(t1, 0, t0);
    a.li(t2, 0x40000000u | pspmap::scratchpad);  // the uncached user mirror
    a.lw(t3, 8, t2);
    a.sw(t3, 4, t0);
    a.halt();
    rig.boot(a);
    rig.kermit.run(kMillisecond);
    rig.healthy();
    CHECK(rig.ar(kVideo + 0x3000100) == 0x600D);
    CHECK(rig.ar(kVideo + 0x3000104) == 55);

    // An empty bank has nothing behind it.
    rig.aw(kGrab + 0x120, 0);
    std::uint32_t v = 0;
    CHECK(!rig.kermit.bus().bus().read(pspmap::main + 0x40, 4, v));
    Asm b(kBoot);
    b.li(t0, kUncachedMain);
    b.lw(t1, 0, t0);
    b.halt();
    rig.kermit.set_reset(true);
    rig.boot(b);
    rig.kermit.run(kMillisecond);
    CHECK(rig.diag.stopped() && rig.diag.report().detail.find("08000000") != std::string::npos);
}

TEST(psp_refusals) {
    {
        Rig rig;  // the SRAM is the PSP's alone while the access mode is 0
        rig.aw(kRegbus + 4, 0);
        CHECK(rig.stops([&] { rig.ar(kArmSram); }, "PSP's"));
    }
    {
        Rig rig;
        CHECK(rig.stops([&] { rig.aw(kGrab + 0x120, 0x60000001); }, "no memory"));
    }
    const struct {
        Addr at;
        std::uint32_t value;
        const char* about;
    } writes[] = {
        {pspmap::dmacplus + 0x140, 0, "calls to the ARM"},
        {pspmap::interrupts, 1u << 25, "PSP interrupt controller"},
        {pspmap::sysreg + 0x80, 0, "PSP system control"},
        {pspmap::sysreg + 0x4C, 1, "whole PSP"},
        {pspmap::sysreg + 0x68, 6, "PLL"},
        {pspmap::sysreg + 0x68, 0x15, "PLL"},
        {pspmap::sysreg + 0x48, 3, "semaphore"},
        {pspmap::dividers, 0, "not a ratio"},
        {pspmap::lines + 4, 0, "PSP lines"},
        {pspmap::lcdc + 0x180, 1, "scaler"},
        {pspmap::lcdc, 1, "without a picture"},
    };
    for (const auto& w : writes) {
        Rig rig;
        CHECK(rig.stops([&] { rig.pw(w.at, w.value); }, w.about));
    }
    Rig rig;  // KIRK is there, without keys: a command that needs one says which
    rig.banks();
    rig.pw(pspmap::main + 0x60, 1);  // a block of command 1
    rig.pw(pspmap::main + 0x70, 16);
    rig.pw(pspmap::kirk + 0x10, 1);
    rig.pw(pspmap::kirk + 0x2C, pspmap::main);
    rig.pw(pspmap::kirk + 0x30, pspmap::main + 0x1000);
    CHECK(rig.stops([&] { rig.pw(pspmap::kirk + 0x0C, 1); }, "KIRK1_KEY"));

    // With a key it gets as far as finding this block wrong, and says so on line 24.
    Rig keyed;
    keyed.banks();
    KeyStore keys;
    keys.load_sceutils_text("KIRK1_KEY = binascii.a2b_hex('" + std::string(32, '1') + "')\n");
    keyed.kermit.set_keys(keys, Bytes(8, 7));
    keyed.pw(pspmap::main + 0x60, 1);
    keyed.pw(pspmap::main + 0x70, 16);
    keyed.pw(pspmap::kirk + 0x10, 1);
    keyed.pw(pspmap::kirk + 0x2C, pspmap::main);
    keyed.pw(pspmap::kirk + 0x30, pspmap::main + 0x1000);
    keyed.pw(pspmap::kirk + 0x20, 1);
    keyed.pw(pspmap::kirk + 0x0C, 1);
    keyed.healthy();
    CHECK(keyed.pr(pspmap::kirk + 0x14) == Kirk::kHeaderHash);
    CHECK(keyed.pr(pspmap::interrupts) & 1u << pspirq::kirk);
}

TEST(psp_system) {
    Rig rig;
    CHECK(rig.pr(pspmap::sysreg) == 0);  // no cause of an NMI
    rig.pw(pspmap::sysreg + 4, ~0u);     // and all of them cleared
    CHECK(rig.pr(pspmap::sysreg) == 0);
    rig.pw(pspmap::sysreg + 0x3C, 3);
    CHECK(rig.pr(pspmap::sysreg + 0x3C) == 3 && rig.pr(pspmap::sysreg + 0x98) == 0);
    CHECK((rig.pr(pspmap::sysreg + 0x40) & 0xFF000000) == 0xF0000000);
    rig.pw(pspmap::sysreg + 0x40, 0x102);
    CHECK(rig.pr(pspmap::sysreg + 0x40) == 0xF0000102);
    rig.pw(pspmap::sysreg + 0x50, 0x4080);
    CHECK(rig.pr(pspmap::sysreg + 0x50) == 0x4080);
    rig.pw(pspmap::protection + 0x44, 9);
    CHECK(rig.pr(pspmap::protection + 0x44) == 9);
    rig.pw(pspmap::protection + 0x7C, ~0u);  // the last of sixteen
    CHECK(rig.pr(pspmap::protection + 0x7C) == ~0u);
    CHECK(rig.pr(pspmap::memory_control) == 0xF);
    rig.pw(pspmap::memory_control + 4, 0xF);
    CHECK(rig.pr(pspmap::memory_control + 4) == 0);
    // The dividers set the core's clock.
    CHECK(rig.kermit.cpu().clock_hz() == 333'000'000);
    rig.pw(pspmap::dividers, 1u << 16 | 3);
    CHECK(rig.kermit.cpu().clock_hz() == 111'000'000);
    rig.kermit.set_compat_clock(222'000'000);
    CHECK(rig.kermit.cpu().clock_hz() == 74'000'000);
    rig.kermit.set_compat_clock(333'000'000);
    rig.pw(pspmap::dividers, 511u << 16 | 511);
    // So does the PLL, for which the kernel has a table in MHz: 37, 148, 190.3, 222, 266.4 and
    // 333, and with bit 3 the half of each. Bit 7 starts the change, which is over at once.
    CHECK(rig.pr(pspmap::sysreg + 0x68) == 5);
    const std::uint64_t hz[] = {37'000'000, 148'000'000, 190'285'714, 222'000'000, 266'400'000, 333'000'000};
    for (std::uint32_t n = 0; n < 6; n++) {
        rig.pw(pspmap::sysreg + 0x68, 0x80 | n);
        CHECK(rig.pr(pspmap::sysreg + 0x68) == n && rig.kermit.cpu().clock_hz() == hz[n]);
        rig.pw(pspmap::sysreg + 0x68, 0x88 | n);
        CHECK(rig.pr(pspmap::sysreg + 0x68) == (8 | n) && rig.kermit.cpu().clock_hz() == hz[n] / 2);
    }
    rig.pw(pspmap::sysreg + 0x68, 0x83);  // 222 MHz and two thirds of it
    rig.pw(pspmap::dividers, 2u << 16 | 3);
    CHECK(rig.kermit.cpu().clock_hz() == 148'000'000);
    rig.kermit.set_reset(false);
    rig.kermit.set_reset(true);  // both are new after a reset
    CHECK(rig.pr(pspmap::sysreg + 0x68) == 5 && rig.kermit.cpu().clock_hz() == 333'000'000);
    // The words that go with it in the memory controller. Bit 8 of +0x40 is never set.
    for (const Addr at : {0x30u, 0x34u, 0x44u})
        rig.pw(pspmap::memory_control + at, 0x1234);
    CHECK(rig.pr(pspmap::memory_control + 0x30) == 0x1234);
    rig.pw(pspmap::memory_control + 0x40, 0x2B);
    CHECK(rig.pr(pspmap::memory_control + 0x40) == 0x2B);
    // The semaphore between the chip's two processors: who has it keeps it until a 0.
    const Addr semaphore = pspmap::sysreg + 0x48;
    CHECK(rig.pr(semaphore) == 0);
    rig.pw(semaphore, 1);
    rig.pw(semaphore, 2);
    CHECK(rig.pr(semaphore) == 1);
    rig.pw(semaphore, 0);
    CHECK(rig.pr(semaphore) == 0);
    rig.pw(semaphore, 2);
    CHECK(rig.pr(semaphore) == 2);
    rig.healthy();
    CHECK(rig.stops([&] { rig.pw(pspmap::sysreg + 0x3C, 4); }, "timer event"));

    // The bit "SC": the core starts again from the SRAM, which by now says something else,
    // and the devices are as they were.
    Rig again;
    again.banks();
    Asm a(kBoot);
    a.li(t0, kUncachedMain + 0x10);
    a.lw(t1, 0, t0);
    a.bne(t1, zero, "second");
    a.nop();
    set(a, pspmap::main + 0x10, 1);
    set(a, pspmap::sysreg + 0x4C, 2);
    set(a, pspmap::main + 0x14, 99);  // not reached: the reset is at once
    a.label("second");
    set(a, pspmap::main + 0x18, 2);
    a.halt();
    again.boot(a);
    again.pw(pspmap::protection, 5);
    again.kermit.run(kMillisecond);
    again.healthy();
    CHECK(again.ar(kVideo + 0x18) == 2);
    CHECK(again.ar(kVideo + 0x14) == 0);
    CHECK(again.pr(pspmap::protection) == 5);
    CHECK(again.pr(pspmap::sysreg + 0x4C) == 0);
}

TEST(psp_power) {
    Rig rig;
    rig.banks();
    Asm a(kBoot);  // counts for ever
    a.li(t0, kUncachedMain);
    a.label("again");
    a.addiu(t1, t1, 1);
    a.b("again");
    a.sw(t1, 0, t0);
    CHECK(rig.kermit.bus().bus().write_block(pspmap::sram, a.bytes()));
    rig.kermit.run(kMillisecond);
    CHECK(rig.ar(kVideo) == 0);  // held in reset
    CHECK(rig.scheduler.now() == kMillisecond);
    rig.kermit.set_hold(true);
    rig.kermit.set_reset(false);
    rig.kermit.run(kMillisecond);
    CHECK(rig.ar(kVideo) == 0);  // and held
    rig.kermit.set_hold(false);
    rig.kermit.run(kMicrosecond * 30);
    const std::uint32_t first = rig.ar(kVideo);
    // 30 us at 333 MHz are 9990 instructions, three to a round.
    CHECK(first > 3300 && first < 3340);
    rig.kermit.set_hold(true);
    rig.kermit.run(kMillisecond);
    CHECK(rig.ar(kVideo) == first);
    rig.kermit.set_hold(false);
    rig.kermit.run(kMicrosecond * 30);
    CHECK(rig.ar(kVideo) > first + 3300);  // it went on, it did not start again
    rig.pw(pspmap::protection, 5);
    rig.kermit.set_reset(true);
    CHECK(rig.pr(pspmap::protection) == 0);
    rig.kermit.set_reset(false);
    rig.kermit.run(kMicrosecond * 3);
    CHECK(rig.ar(kVideo) < 400);
    rig.healthy();
}

// Reset of the SonyRegbus: its access words are as after power-on.
TEST(psp_regbus_reset) {
    Rig rig;
    for (Addr at = 0; at < 0x10; at += 4) {
        CHECK(rig.ar(kRegbus + at) == 4);
        rig.aw(kRegbus + at, 0);
    }
    CHECK(rig.stops([&] { rig.ar(kArmSram); }, "the SRAM is the PSP's"));
    Rig again;
    again.aw(kRegbus + 4, 0);
    again.kermit.set_regbus_reset(true);
    again.kermit.set_regbus_reset(false);
    CHECK(again.ar(kRegbus + 4) == 4);
    again.aw(kArmSram, 7);
    again.aw(kRegbus + 4, 10);
    again.kermit.set_regbus_reset(false);  // nothing new
    CHECK(again.ar(kRegbus + 4) == 10 && again.ar(kArmSram) == 7);
    again.healthy();
    again.kermit.set_regbus_reset(true);
    CHECK(again.stops([&] { again.aw(kRegbus + 4, 4); }, "reset"));
}

// The chip's serial number: this console's own, made of what the console is told apart by.
TEST(psp_serial) {
    const auto of = [](Rig& r, std::uint8_t seed) {
        r.kermit.set_keys(KeyStore{}, Bytes(16, seed));
        const std::uint64_t low = r.pr(pspmap::sysreg + 0x90);
        return low | std::uint64_t{r.pr(pspmap::sysreg + 0x94)} << 32;
    };
    Rig a;
    Rig b;
    Rig c;
    Rig none;
    const std::uint64_t one = of(a, 0x5A);
    CHECK(one != 0 && one >> 32 != 0 && (one & 0xFFFFFFFF) != 0 && (one >> 32) != (one & 0xFFFFFFFF));
    CHECK(of(b, 0x5A) == one && of(c, 0x5B) != one);
    a.kermit.set_reset(false);
    a.kermit.set_reset(true);  // it is in fuses
    CHECK(a.pr(pspmap::sysreg + 0x90) == (one & 0xFFFFFFFF));
    a.healthy();
    CHECK(a.stops([&] { a.pw(pspmap::sysreg + 0x90, 1); }, "0x090"));
    CHECK(none.stops([&] { none.pr(pspmap::sysreg + 0x90); }, "serial number"));
}

TEST(psp_lines) {
    Rig rig;
    rig.kermit.set_hold(true);
    rig.kermit.set_reset(false);
    for (unsigned n = 0; n < 32; n++) {
        // ARM to PSP, only when let through.
        rig.aw(kArmLines + 4 * n, ~0u);
        CHECK(rig.pr(pspmap::lines) == 0);
        rig.aw(kArmLines + 0x80 + 4 * n, ~0u);
        rig.aw(kArmLines + 4 * n, ~0u);
        CHECK(rig.pr(pspmap::lines) == 1u << n);
        CHECK(!(rig.pr(pspmap::interrupts) >> 31));  // pending, not enabled
        rig.pw(pspmap::lines + 0x08, 1u << n);
        CHECK(rig.pr(pspmap::interrupts) >> 31);
        rig.pw(pspmap::lines, 1u << n);  // written off
        CHECK(rig.pr(pspmap::lines) == 0 && !(rig.pr(pspmap::interrupts) >> 31));
        // PSP to ARM, on the way from 0 to 1 only.
        rig.raised.clear();
        rig.pw(pspmap::lines + 0x20, 1u << n);
        rig.pw(pspmap::lines + 0x20, 1u << n);
        CHECK(rig.raised == std::vector<unsigned>{n});
        rig.pw(pspmap::lines + 0x20, 0);
        CHECK(rig.raised.size() == 1);
        rig.pw(pspmap::lines + 0x20, 1u << n);
        CHECK((rig.raised == std::vector<unsigned>{n, n}));
        rig.pw(pspmap::lines + 0x20, 0);
    }
    rig.healthy();

    // The core takes the interrupt: it sleeps until the ARM's line, and answers on the same.
    Rig core;
    core.banks();
    Asm a(kBoot);
    a.li(t0, kBoot + 0x800);
    a.mtc0(t0, 25);
    set(a, pspmap::lines + 0x08, 1u << 5);
    set(a, pspmap::interrupts + 0x08, 1u << 31);
    a.li(t0, 0x10000401);  // coprocessor 0, IP2, interrupts on
    a.mtc0(t0, 12);
    a.halt();
    a.label("wait");
    a.b("wait");
    a.nop();
    a.org(kBoot + 0x800);
    set(a, pspmap::lines, 1u << 5);
    set(a, pspmap::lines + 0x20, 1u << 5);
    a.eret();
    core.boot(a);
    core.kermit.run(kMillisecond);
    CHECK(core.raised.empty());
    core.aw(kArmLines + 0x80 + 20, ~0u);
    core.aw(kArmLines + 20, ~0u);
    core.kermit.run(kMicrosecond);
    core.healthy();
    CHECK(core.raised == std::vector<unsigned>{5});
}

TEST(psp_timers) {
    Rig rig;
    const Addr t2 = pspmap::timers + 0x20;
    const Addr copy = pspmap::timers + 0x120;
    rig.pw(t2, 0x80000000);  // as the driver takes a timer
    rig.pw(t2 + 8, 1);
    rig.pw(t2 + 12, 48);                                 // a tick a microsecond
    rig.pw(t2, 0x80000000 | 1u << 22 | 1u << 23 | 999);  // a round of 1000, interrupting
    rig.kermit.run(kMicrosecond * 400);
    CHECK(rig.pr(t2 + 4) == 599);
    CHECK(!(rig.pr(pspmap::interrupts) & 1u << 17));
    rig.kermit.run(kMicrosecond * 599);
    CHECK(!(rig.pr(pspmap::interrupts) & 1u << 17));
    rig.kermit.run(kMicrosecond);
    CHECK(rig.pr(pspmap::interrupts) & 1u << 17);
    rig.kermit.run(kMicrosecond * 2000);
    CHECK(rig.pr(copy) >> 24 == 3);  // the copy leaves them
    CHECK(rig.pr(copy) >> 24 == 3);
    CHECK(rig.pr(pspmap::interrupts) & 1u << 17);
    CHECK(rig.pr(t2) == (3u << 24 | 1u << 22 | 1u << 23 | 999));
    CHECK(!(rig.pr(pspmap::interrupts) & 1u << 17));  // reading the word takes them
    CHECK(rig.pr(copy) >> 24 == 0);
    rig.kermit.run(kMicrosecond * 1000);
    CHECK(rig.pr(pspmap::interrupts) & 1u << 17);  // and it goes on
    rig.pw(t2, rig.pr(copy) & ~(1u << 23));        // stopped
    const std::uint32_t left = rig.pr(t2 + 4);
    rig.pr(t2);
    rig.kermit.run(kMillisecond * 5);
    CHECK(rig.pr(t2 + 4) == left && rig.pr(copy) >> 24 == 0);
    rig.healthy();

    // In the core: asleep until the timer's interrupt, ten times.
    Rig core;
    core.banks();
    Asm a(kBoot);
    a.li(t0, kBoot + 0x800);
    a.mtc0(t0, 25);
    set(a, pspmap::timers + 8, 1);
    set(a, pspmap::timers + 12, 48);
    set(a, pspmap::interrupts + 0x08, 1u << 15);
    set(a, pspmap::timers, 0x80000000 | 1u << 22 | 1u << 23 | 99);
    a.li(t0, 0x10000401);
    a.mtc0(t0, 12);
    a.label("wait");
    a.halt();
    a.b("wait");
    a.nop();
    a.org(kBoot + 0x800);
    a.li(k0, 0xA0000000u | pspmap::timers);
    a.lw(k1, 0, k0);  // takes the round
    a.li(k0, kUncachedMain);
    a.lw(k1, 0, k0);
    a.addiu(k1, k1, 1);
    a.sw(k1, 0, k0);
    a.eret();
    core.boot(a);
    core.kermit.run(kMicrosecond * 1050);
    core.healthy();
    CHECK(core.ar(kVideo) == 10);
}

// A program that polls a timer's word, which also takes the rounds, gets no further and no
// less far than one that polls the copy of it: looking does not break up the core's turn.
TEST(psp_timer_poll) {
    const auto cycles = [](Addr word, bool rounds_too) {
        Rig rig;
        rig.banks();
        Asm a(kBoot);
        set(a, pspmap::timers + 8, 1);
        set(a, pspmap::timers + 12, 48);
        // A round of 4 seconds or, with the rounds, of 500 microseconds.
        set(a, pspmap::timers, 0x80000000 | 1u << 22 | 1u << 23 | (rounds_too ? 499 : 0x3FFFFF));
        a.li(t0, 0xA0000000u | word);
        a.li(t3, 0);
        a.li(t4, kUncachedMain);
        a.label("poll");
        a.lw(t1, 0, t0);
        a.srl(t2, t1, 24);  // the rounds since the last look
        a.addu(t3, t3, t2);
        a.b("poll");
        a.sw(t3, 0, t4);
        rig.boot(a);
        rig.kermit.run(kMillisecond * 5 + 250 * kMicrosecond);
        rig.healthy();
        if (rounds_too)
            CHECK(rig.ar(kVideo) == 10);  // each was seen once
        return rig.kermit.cpu().cycles();
    };
    CHECK(cycles(pspmap::timers, false) == cycles(pspmap::timers + 0x100, false));
    cycles(pspmap::timers, true);
}

TEST(psp_system_time) {
    Rig rig;
    const Addr t = pspmap::system_time;
    const auto due = [&] { return (rig.pr(pspmap::interrupts) & 1u << pspirq::system_time) != 0; };
    rig.kermit.run(kMicrosecond * 10);
    CHECK(rig.pr(t) == 0);  // stands still until it is told how fast to go
    rig.pw(t + 0xC, 1);     // as the kernel does: 48 MHz / 48 * 1
    rig.pw(t + 8, 48);
    rig.pw(t + 0x10, 0);
    rig.pw(t + 4, 1000);
    rig.kermit.run(kMicrosecond * 999);
    CHECK(rig.pr(t) == 999 && !due());
    rig.kermit.run(kMicrosecond);
    CHECK(rig.pr(t) == 1000 && due());
    rig.kermit.run(kMicrosecond * 50);
    CHECK(due());  // it stays
    rig.pw(t + 4, 1100);
    CHECK(!due() && rig.pr(t + 4) == 1100);  // until there is something new to wait for
    rig.kermit.run(kMicrosecond * 49);
    CHECK(!due());
    rig.kermit.run(kMicrosecond);
    CHECK(due());
    // A comparison that is past is due when the word has gone round.
    rig.pw(t, 0xFFFFFFF0);
    CHECK(!due() && rig.pr(t) == 0xFFFFFFF0);
    rig.pw(t + 4, 4);
    rig.kermit.run(kMicrosecond * 19);
    CHECK(rig.pr(t) == 3 && !due());
    rig.kermit.run(kMicrosecond);
    CHECK(rig.pr(t) == 4 && due());
    rig.pw(t + 4, 4);  // equal now: not again before the next round
    rig.kermit.run(kMicrosecond * 100);
    CHECK(!due());
    // Another speed goes on from where it is.
    rig.pw(t + 8, 24);
    rig.kermit.run(kMicrosecond * 10);
    CHECK(rig.pr(t) == 124);
    rig.healthy();
    CHECK(rig.stops([&] { rig.pw(t + 0x10, 1); }, "a mode"));
    Rig other;
    CHECK(other.stops([&] { other.pr(t + 0x10); }, "read"));
}

// With be_exact the second and the last mirror of the video RAM have its depth buffers in the order of their rows,
// for the core, whatever the size, and for copies.
TEST(psp_mirrors) {
    Rig rig;
    rig.banks();
    constexpr Addr kOdd = pspmap::edram + pspmap::edram_size;
    constexpr Addr kWide = pspmap::edram + 3 * pspmap::edram_size;
    rig.pw(kOdd + 0x40, 5);
    CHECK(rig.pr(pspmap::edram + 0x40) == 5);  // all alike to begin with
    rig.kermit.be_exact();
    rig.pw(pspmap::ge_edram + 0x70, 0);
    rig.pw(pspmap::ge_edram + 0x80,
           0x100);  // rows of 0x200 bytes: with the low bits, bits 6 and 12 the other way round
    rig.pw(kOdd + 0x40, 6);
    CHECK(rig.pr(pspmap::edram + 0x40) == 5 && rig.pr(pspmap::edram + 0x1000) == 6);
    CHECK(rig.pr(pspmap::edram + 2 * pspmap::edram_size + 0x1000) == 6);
    rig.pw(pspmap::edram + (0x40 ^ 0x1040), 0x11223344);  // the last one turns bits 5 to 8 round first: 0x20 is 0x40
    CHECK(rig.pr(kWide + 0x20) == 0x11223344);

    const std::uint32_t words = 2u << 18 | 2u << 21 | 1u << 26 | 1u << 27;
    for (std::uint32_t i = 0; i < 256; i++)
        rig.pw(kWide + 0x4000 + 4 * i, i * 7 + 3);
    int moved = 0;
    for (std::uint32_t i = 0; i < 256; i++)
        moved += rig.pr(pspmap::edram + 0x4000 + 4 * i) != i * 7 + 3;
    CHECK(moved > 200);
    rig.pw(pspmap::dmacplus + 0x1C0, kWide + 0x4000);
    rig.pw(pspmap::dmacplus + 0x1C4, pspmap::main + 0x9000);
    rig.pw(pspmap::dmacplus + 0x1C8, 0);
    rig.pw(pspmap::dmacplus + 0x1CC, words | 256);
    rig.pw(pspmap::dmacplus + 0x1D0, 0xC001);
    for (std::uint32_t i = 0; i < 256; i++)
        CHECK(rig.pr(pspmap::main + 0x9000 + 4 * i) == i * 7 + 3);

    Asm a(kBoot);
    a.li(t0, 0xA0000000u | (kWide + 0x4004));
    a.li(t2, kUncachedMain);
    a.lw(t1, 0, t0);
    a.sw(t1, 0, t2);
    a.lbu(t1, 0, t0);
    a.sw(t1, 4, t2);
    a.li(t1, 0x55);
    a.sb(t1, 5, t0);
    a.halt();
    rig.boot(a);
    rig.kermit.run(kMillisecond);
    rig.healthy();
    CHECK(rig.pr(pspmap::main) == 10 && rig.pr(pspmap::main + 4) == 10 && rig.pr(kWide + 0x4008) == 0x5511);
    // Another bank does not take the order away, and one that no driver sets stops.
    rig.aw(kGrab + 0x120, 0);
    CHECK(rig.pr(kWide + 0x20) == 0x11223344);
    rig.pw(pspmap::ge_edram + 0x80, 0x180);
    CHECK(rig.stops([&] { rig.pr(kWide); }, "order"));
}

TEST(psp_dma) {
    Rig rig;
    rig.banks();
    const Addr list = pspmap::main + 0x1000;
    const Addr src = pspmap::main + 0x2000;
    const Addr dst = pspmap::main + 0x8000;
    for (std::uint32_t i = 0; i < 256; i++)
        rig.pw(src + 4 * i, i * 3 + 1);
    const std::uint32_t words = 2u << 18 | 2u << 21 | 1u << 26 | 1u << 27;
    // DMACplus, channel 4: 64 words here and 64 more from the list, then the interrupt.
    rig.pw(list, src + 256);
    rig.pw(list + 4, dst + 256);
    rig.pw(list + 8, 0);
    rig.pw(list + 12, words | 0x80000000u | 64);
    rig.pw(pspmap::interrupts + 0x08, 1u << 21);
    rig.pw(pspmap::dmacplus + 0x1C0, src);
    rig.pw(pspmap::dmacplus + 0x1C4, dst);
    rig.pw(pspmap::dmacplus + 0x1C8, list);
    rig.pw(pspmap::dmacplus + 0x1CC, words | 64);
    CHECK(rig.pr(dst) == 0);
    rig.pw(pspmap::dmacplus + 0x1D0, 0xC001);
    for (std::uint32_t i = 0; i < 128; i++)
        CHECK(rig.pr(dst + 4 * i) == i * 3 + 1);
    CHECK(rig.pr(dst + 512) == 0);
    CHECK(rig.pr(pspmap::dmacplus + 0x04) == 1u << 4 && rig.pr(pspmap::dmacplus + 0x14) == 1u << 4);
    CHECK(rig.pr(pspmap::interrupts) & 1u << 21);
    rig.pw(pspmap::dmacplus + 0x08, 1u << 4);
    CHECK(!(rig.pr(pspmap::interrupts) & 1u << 21));
    CHECK((rig.pr(pspmap::dmacplus + 0x1D0) & 1) == 0);

    // A general controller: it does nothing until the controller is enabled.
    const Addr dmac = pspmap::dmac1;
    const Addr c3 = dmac + 0x160;
    rig.pw(pspmap::interrupts + 0x08, 1u << 23);
    rig.pw(c3, src);
    rig.pw(c3 + 4, dst + 0x1000);
    rig.pw(c3 + 8, 0);
    rig.pw(c3 + 12, words | 0x80000000u | 8);
    rig.pw(c3 + 16, 0xC001);
    CHECK(rig.pr(dst + 0x1000) == 0);
    rig.pw(dmac + 0x30, 1);
    CHECK(rig.pr(dst + 0x1000) == 1 && rig.pr(dst + 0x101C) == 22 && rig.pr(dst + 0x1020) == 0);
    CHECK(rig.pr(dmac + 0x04) == 1u << 3 && rig.pr(c3 + 16) == 0xC000);
    CHECK(rig.pr(pspmap::interrupts) & 1u << 23);
    rig.pw(dmac + 0x08, 1u << 3);
    CHECK(!(rig.pr(pspmap::interrupts) & 1u << 23));
    // A source that stays fills; without the list's bit 31 nothing is told.
    rig.pw(c3, src);
    rig.pw(c3 + 4, dst + 0x2000);
    rig.pw(c3 + 12, (words & ~(1u << 26)) | 4);
    rig.pw(c3 + 16, 0xC001);
    CHECK(rig.pr(dst + 0x2000) == 1 && rig.pr(dst + 0x200C) == 1 && rig.pr(dst + 0x2010) == 0);
    CHECK(rig.pr(dmac + 0x04) == 0);
    rig.healthy();
    CHECK(rig.stops([&] { rig.pw(c3 + 16, 0xC801); }, "peripheral"));
}

// With take_time a copy is over when the bus can have done it: at 111 MHz, 126, 222, 308 and 240 million bytes a
// second, as they were measured on a PSP.
TEST(psp_dma_takes_time) {
    Rig rig;
    rig.banks();
    rig.kermit.take_time();
    rig.pw(pspmap::dividers, 340 << 16 | 511);      // of 333 MHz: 222
    rig.pw(pspmap::dividers + 4, 340 << 16 | 511);  // and 111
    CHECK(rig.kermit.bus_hz() / 100'000 == 1107 || rig.kermit.bus_hz() / 100'000 == 1108);
    const std::uint32_t kBytes = 0x3000;
    const std::uint32_t words = 2u << 18 | 2u << 21 | 1u << 26 | 1u << 27 | 1u << 31 | kBytes / 4;
    const Addr main = pspmap::main + 0x2000;
    const Addr video = pspmap::edram + 0x2000;
    rig.pw(pspmap::dmac0 + 0x30, 1);
    rig.pw(pspmap::interrupts + 0x08, 1u << 21 | 1u << 22);
    struct Way {
        Addr from, to;
        double rate;
    };
    for (const Way way : {Way{main, main + 0x10000, 126e6},
                          {main, video, 222e6},
                          {video, main, 308e6},
                          {video, video + 0x10000, 240e6}}) {
        for (const bool plus : {true, false}) {
            const Addr c = plus ? pspmap::dmacplus + 0x1C0 : pspmap::dmac0 + 0x140;
            const Addr controller = plus ? pspmap::dmacplus : pspmap::dmac0;
            const std::uint32_t channel = plus ? 1u << 4 : 1u << 2;
            const std::uint32_t line = plus ? 1u << 21 : 1u << 22;
            rig.pw(way.from, rig.pr(way.from) + 77);
            rig.pw(c, way.from);
            rig.pw(c + 4, way.to);
            rig.pw(c + 8, 0);
            rig.pw(c + 12, words);
            rig.pw(c + 16, 0xC001);
            const auto busy = [&] {
                return (rig.pr(c + 16) & 1) && !(rig.pr(controller + 0x14) & channel) &&
                       !(rig.pr(pspmap::interrupts) & line);
            };
            CHECK(busy() && (plus || rig.pr(controller + 0x1C) == channel));
            const double picoseconds = kBytes / way.rate * 1e12;
            rig.kermit.run(static_cast<Picoseconds>(picoseconds * 0.97));
            CHECK(busy());
            rig.kermit.run(static_cast<Picoseconds>(picoseconds * 0.06));
            CHECK(!(rig.pr(c + 16) & 1) && (rig.pr(controller + 0x14) & channel) &&
                  (rig.pr(pspmap::interrupts) & line));
            CHECK(rig.pr(way.to) == rig.pr(way.from) && (plus || rig.pr(controller + 0x1C) == 0));
            rig.pw(controller + 0x08, channel);
        }
    }
    // One that is taken back tells nothing, and neither does one that a reset ends.
    const Addr c = pspmap::dmac0 + 0x140;
    for (const bool reset : {false, true}) {
        rig.pw(pspmap::dmac0 + 0x30, 1);
        rig.pw(c, main);
        rig.pw(c + 4, video);
        rig.pw(c + 8, 0);
        rig.pw(c + 12, words);
        rig.pw(c + 16, 0xC001);
        CHECK(rig.pr(c + 16) & 1);
        if (reset) {
            rig.kermit.set_reset(false);
            rig.kermit.set_reset(true);
        } else {
            rig.pw(c + 16, 0xC000);
        }
        rig.kermit.run(1'000'000'000);
        CHECK(rig.pr(pspmap::dmac0 + 0x14) == 0 && !(rig.pr(c + 16) & 1));
    }
    rig.healthy();
}

// The driver's LCD timing: a line of 525 pixels of three dots, 286 lines.
void lcdc_on(Rig& rig) {
    const std::uint32_t timing[8] = {123, 6, 6, 1440, 2, 2, 10, 272};
    for (unsigned i = 0; i < 8; i++)
        rig.pw(pspmap::lcdc + 0x10 + 4 * i, timing[i]);
    rig.pw(pspmap::lcdc + 0x70, 1);
    rig.pw(pspmap::lcdc, 3);
}

TEST(psp_line_timer) {
    Rig rig;
    const Addr t = pspmap::line_timer;
    const auto start = [&](Rig& r) {  // as the display driver does
        CHECK(r.pr(t + 0x20) == 0);
        r.pw(t, 0);
        r.pw(t + 4, 0);
        r.pw(t + 0xC, 0xFFFFFFFF);
        r.pw(t + 0x10, 0);
        r.pw(t + 0x14, 0);
        r.pw(t, 0x20201);
        r.pw(pspmap::sysreg + 0x60, 7u << 4);
        r.pw(t + 0x24, 1);
    };
    const auto lines = [&](std::uint64_t n) { return n * 1575 * kSecond / 27'000'000; };
    lcdc_on(rig);  // 272 lines shown, 2 of front porch, 2 of sync, 10 of back porch
    rig.kermit.run(lines(100) + kMicrosecond);
    start(rig);
    CHECK(rig.pr(t + 4) == 0 && rig.pr(t + 8) == 0);
    rig.kermit.run(lines(175));
    CHECK(rig.pr(t + 4) == 175 && rig.pr(t + 8) == 0);
    rig.kermit.run(lines(1));
    CHECK(rig.pr(t + 4) == 176 && rig.pr(t + 8) == 175);                                  // the sync's end
    const auto in_blank = [&] { return (rig.pr(t + 4) - rig.pr(t + 8) - 1 + 4) % 286; };  // the driver's sum
    CHECK(in_blank() == 4);
    rig.kermit.run(lines(282));  // the first line of the blank, which has the interrupt
    CHECK(rig.pr(t + 4) == 458 && in_blank() == 0);
    rig.kermit.run(lines(3));
    CHECK(rig.pr(t + 4) == 461 && rig.pr(t + 8) == 175);
    rig.kermit.run(lines(1));
    CHECK(rig.pr(t + 4) == 462 && rig.pr(t + 8) == 461);  // the next, 286 lines later
    // With the controller off there are no lines, and with it on again they go on.
    rig.pw(pspmap::lcdc, 0);
    rig.kermit.run(lines(500));
    CHECK(rig.pr(t + 4) == 462 && rig.pr(t + 8) == 461);
    rig.pw(pspmap::lcdc, 3);
    rig.kermit.run(lines(3) + kMicrosecond);
    CHECK(rig.pr(t + 4) == 465 && rig.pr(t + 8) == 461);
    rig.healthy();
    CHECK(rig.stops([&] { rig.pw(t + 4, 5); }, "display driver"));
    Rig wrong;  // counting something else than lines
    wrong.pw(t, 0x20201);
    CHECK(wrong.stops([&] { wrong.pw(t + 0x24, 1); }, "display driver"));
}

void display_on(Rig& rig, std::uint32_t address, std::uint32_t format, std::uint32_t stride) {
    rig.pw(pspmap::dmacplus + 0x100, address);
    rig.pw(pspmap::dmacplus + 0x104, format);
    rig.pw(pspmap::dmacplus + 0x108, 480);
    rig.pw(pspmap::dmacplus + 0x10C, stride);
    rig.pw(pspmap::dmacplus + 0x110, 3);
}

// The values of compat.c's enter-running-state.
void lcd_dma_start(Rig& rig, Addr buffer) {
    const std::pair<Addr, std::uint32_t> writes[] = {
        {0x24, 0xFF0000}, {0x28, 0}, {0xC0, 0},    {0x34, 480}, {0x38, 0}, {0x3C, 272},       {0x40, 0}, {0x4C, buffer},
        {0x78, 0},        {0x84, 0}, {0x50, 2048}, {0x94, 2},   {0x98, 1}, {0xC0, 0x1000000}, {0x04, 1}};
    for (const auto& [at, value] : writes)
        rig.aw(kLcdDma + at, value);
}

// The driver's way to switch the PSP off: its two ports stopped, then the banks emptied under
// the running core, then the power. The core must not get at a memory that has gone.
TEST(psp_ports) {
    Rig rig;
    rig.banks();
    unsigned let_go = 0;
    rig.kermit.on_let_go = [&] { let_go++; };
    Asm a(kBoot);  // counts for ever
    a.li(t0, kUncachedMain);
    a.label("again");
    a.addiu(t1, t1, 1);
    a.b("again");
    a.sw(t1, 0, t0);
    rig.boot(a);
    CHECK(let_go == 1);
    display_on(rig, pspmap::main + 0x100000, 3, 512);
    lcdc_on(rig);
    lcd_dma_start(rig, kDram);
    rig.kermit.run(20 * kMillisecond);
    CHECK(rig.pictures == 1);
    std::uint32_t before = rig.ar(kVideo);
    CHECK(before > 1000);
    // Each of its ports, for reading and for writing, holds it; the GPU's do not.
    for (const Addr word : {0x200u, 0x204u}) {
        for (const std::uint32_t port : {0x40u, 0x80u, 0xFFFu}) {
            rig.aw(kGrabPorts + word, port);
            CHECK(rig.ar(kGrabPorts + word) == port);
            CHECK(rig.ar(kGrabPorts + 0x208) == 0 && rig.ar(kGrabPorts + 0x20C) == 0);
            CHECK(!rig.kermit.running());
            const std::uint64_t cycles = rig.kermit.cpu().cycles();
            rig.kermit.run(kMillisecond);
            CHECK(rig.ar(kVideo) == before);
            rig.aw(kGrabPorts + word, 0);
            CHECK(rig.kermit.running());
            rig.kermit.run(kMicrosecond * 30);
            CHECK(rig.kermit.cpu().cycles() - cycles < 10'100);  // its count stood still too
            const std::uint32_t after = rig.ar(kVideo);          // it went on, and did not start again
            CHECK(after > before + 3300 && after < before + 3340);
            before = after;
        }
    }
    CHECK(let_go == 7);
    rig.aw(kGrabPorts + 0x204, 0xF00);
    CHECK(rig.kermit.running());
    rig.aw(kGrabPorts + 0x204, 0xF00 | 0xC0);
    rig.aw(kGrabPorts + 0x200, 0xF00 | 0xC0);
    for (unsigned n = 0; n < 8; n++)
        rig.aw(kGrab + 0x120 + 4 * n, 0);
    const unsigned pictures = rig.pictures;
    rig.kermit.run(40 * kMillisecond);  // two frames, of a picture whose memory has gone
    CHECK(rig.pictures == pictures);
    rig.healthy();
    rig.kermit.set_reset(true);
    rig.aw(kGrabPorts + 0x204, 0);
    rig.aw(kGrabPorts + 0x200, 0);
    rig.kermit.run(40 * kMillisecond);
    CHECK(rig.pictures == pictures && !rig.kermit.running());
    rig.healthy();
    // Settings are only taken; the rest of the page is not there.
    rig.aw(kGrabPorts + 0x210, 1);
    for (Addr port = 2; port < 6; port++) {
        rig.aw(kGrabPorts + 0x600 + 0x100 * port + 0x0C, 1);
        rig.aw(kGrabPorts + 0x600 + 0x100 * port + 0x80, 1);
    }
    CHECK(!rig.arm.write(kGrabPorts + 0x208, 4, 1));
    CHECK(!rig.arm.write(kGrabPorts + 0x604, 4, 1));
    Rig secure;  // and the ports are not in the secure page
    CHECK(secure.stops([&] { secure.aw(kGrab + 0x200, 0xC0); }, "0x200"));
}

TEST(psp_display) {
    Rig rig;
    rig.banks();
    const Addr picture = pspmap::main + 0x100000;
    const Addr buffer = kDram + 0x1000;
    lcd_dma_start(rig, buffer);
    CHECK(rig.ar(kLcdDma + 0xC0) & 0x1000000);
    CHECK((rig.ar(kLcdDma + 0x30) & 3) == 0);
    display_on(rig, picture, 3, 512);
    lcdc_on(rig);
    // The beam, and the blank after the lines that are shown: 1575 dots of 27 MHz a line.
    rig.kermit.run(kMicrosecond * 100);
    CHECK(rig.pr(pspmap::lcdc + 0x34) == 1);
    CHECK(rig.pr(pspmap::lcdc + 0x30) == 2700 - 1575);
    CHECK(rig.pr(pspmap::lcdc + 0x50) == 0);
    rig.kermit.run(272 * 1575 * kSecond / 27'000'000 - kMicrosecond * 101);
    CHECK(rig.pictures == 0 && !(rig.pr(pspmap::interrupts) & 1u << 30));
    rig.kermit.run(kMicrosecond * 2);
    CHECK(rig.pictures == 1);
    CHECK(rig.pr(pspmap::interrupts) & 1u << 30);
    CHECK(rig.pr(pspmap::lcdc + 0x50) == 1);
    rig.pw(pspmap::lcdc + 0x50, 1);
    rig.pw(pspmap::interrupts, 1u << 30);
    CHECK(rig.pr(pspmap::lcdc + 0x50) == 0 && !(rig.pr(pspmap::interrupts) & 1u << 30));
    // 59.94 frames a second from the moment it was switched on.
    rig.kermit.run(10 * kSecond - rig.scheduler.now());
    CHECK(rig.pictures == 599);

    // The four formats, red lowest, each with room to spare at the end of a line.
    const struct {
        std::uint32_t format, pixel, expected;
    } cases[] = {
        {0, 0x001F, 0xFF0000FF},     {0, 0x07E0, 0xFF00FF00}, {0, 0xF800, 0xFFFF0000}, {0, 0x8410, 0xFF848284},
        {1, 0x801F, 0xFF0000FF},     {1, 0x03E0, 0xFF00FF00}, {1, 0x7C00, 0xFFFF0000}, {1, 0x4210, 0xFF848484},
        {2, 0xF00F, 0xFF0000FF},     {2, 0x00F0, 0xFF00FF00}, {2, 0x0F00, 0xFFFF0000}, {2, 0x0321, 0xFF332211},
        {3, 0x00563412, 0xFF563412},
    };
    for (const auto& c : cases) {
        const unsigned bytes = c.format == 3 ? 4 : 2;
        // Line 2, pixel 479 of a 512-pixel line, and the first of the spare ones.
        const Addr at = picture + (2 * 512 + 479) * bytes;
        CHECK(rig.kermit.bus().bus().write(at, bytes, c.pixel));
        CHECK(rig.kermit.bus().bus().write(at + bytes, bytes, 0xFFFF));
        rig.pw(pspmap::dmacplus + 0x104, (c.format + 1) & 3);
        rig.kermit.run(kMillisecond * 17);
        CHECK(rig.ar(buffer + 2 * 2048 + 479 * 4) == c.expected);
        CHECK(rig.ar(buffer + 2 * 2048 + 480 * 4) == 0);  // past the picture, the buffer is left
        CHECK(rig.ar(buffer + 3 * 2048) == 0xFF000000);
    }
    // The channel off: black.
    rig.pw(pspmap::dmacplus + 0x110, 2);
    rig.kermit.run(kMillisecond * 17);
    CHECK(rig.ar(buffer + 2 * 2048 + 479 * 4) == 0xFF000000);

    // The driver's way of stopping the LCD DMA.
    rig.aw(kLcdDma + 0xBC, 0x1000000);
    CHECK(rig.ar(kLcdDma + 0xBC) & 0x1000000);
    rig.aw(kLcdDma + 0x00, 1);
    CHECK(rig.ar(kLcdDma + 0x08) == 0);
    rig.aw(kLcdDma + 0xBC, 0x11100000);
    CHECK(rig.ar(kLcdDma + 0xBC) == 0 && !(rig.ar(kLcdDma + 0xC0) & 0x1000000));
    const unsigned had = rig.pictures;
    rig.kermit.run(kSecond / 10);
    CHECK(rig.pictures == had);
    // And the controller off: no blank any more.
    rig.pw(pspmap::lcdc, 0);
    rig.pw(pspmap::interrupts, 1u << 30);
    rig.kermit.run(kSecond / 10);
    CHECK(!(rig.pr(pspmap::interrupts) & 1u << 30));
    rig.healthy();
}

// Count goes on while the core is halted and not run: the time it slept is made up when
// something wakes it.
TEST(psp_sleep_counts) {
    Rig rig;
    rig.banks();
    Asm a(kBoot);
    set(a, pspmap::lines + 0x08, 1u << 5);
    set(a, pspmap::interrupts + 0x08, 1u << 31);
    a.li(t0, 0x10000400);  // IP2 ends a halt and is not taken
    a.mtc0(t0, 12);
    a.mfc0(t2, 9);
    a.halt();
    a.mfc0(t3, 9);
    a.subu(t3, t3, t2);
    a.li(t0, kUncachedMain);
    a.sw(t3, 0, t0);
    a.label("done");
    a.b("done");
    a.nop();
    rig.boot(a);
    rig.kermit.run(kMillisecond);
    rig.aw(kArmLines + 0x80 + 20, 1);
    rig.aw(kArmLines + 20, 1);
    rig.kermit.run(kMicrosecond);
    rig.healthy();
    // A millisecond at 333 MHz.
    CHECK(rig.ar(kVideo) > 332'900 && rig.ar(kVideo) < 333'100);
}

// The PSP brings its display in step with the ARM's over line 10: it switches the
// controller off, asks, waits for the answer and switches it on.
TEST(psp_in_step) {
    Rig rig;
    lcdc_on(rig);
    Asm a(kBoot);
    set(a, pspmap::lcdc, 0);
    set(a, pspmap::lines + 0x20, 1u << 10);
    a.li(t0, 0xA0000000u | pspmap::lines);
    a.label("wait");
    a.lw(t1, 0, t0);
    a.andi(t1, t1, 0x400);
    a.beq(t1, zero, "wait");
    a.nop();
    set(a, pspmap::lines, 0x400);
    set(a, pspmap::lcdc, 3);
    a.halt();
    rig.boot(a);
    rig.kermit.run(kMillisecond * 7);
    rig.healthy();
    CHECK(rig.raised == std::vector<unsigned>{10});
    CHECK((rig.pr(pspmap::lcdc) & 1) == 0);
    rig.aw(kArmLines + 0x80 + 40, ~0u);
    rig.aw(kArmLines + 40, ~0u);
    rig.kermit.run(kMicrosecond * 100);
    rig.healthy();
    // It counts from the answer, not from before: line 1 after 100 us.
    CHECK(rig.pr(pspmap::lcdc) == 3);
    CHECK(rig.pr(pspmap::lcdc + 0x34) == 1);
}

// Stage 3's aim: the ARM's part played, a PSP program that shows a picture, and the picture
// in the ARM's buffer 60 times a second.
TEST(psp_picture_to_arm) {
    Rig rig;
    rig.banks();  // compat.c's four windows
    const Addr buffer = kDram;
    // A hand-made picture at PSP address 0x08200000, 5-6-5, lines of 512.
    const auto colour = [](std::uint32_t x, std::uint32_t y) { return ((x / 16) & 31) | (y & 63) << 5 | 0x0800; };
    for (std::uint32_t y = 0; y < 272; y++) {
        for (std::uint32_t x = 0; x < 480; x++)
            CHECK(rig.arm.write(kVideo + 0x200000 + (y * 512 + x) * 2, 2, colour(x, y)));
    }

    Asm a(kBoot);
    const std::uint32_t timing[8] = {123, 6, 6, 1440, 2, 2, 10, 272};
    for (unsigned i = 0; i < 8; i++)
        set(a, pspmap::lcdc + 0x10 + 4 * i, timing[i]);
    set(a, pspmap::dmacplus + 0x100, pspmap::main + 0x200000);
    set(a, pspmap::dmacplus + 0x104, 1);  // 5-6-5
    set(a, pspmap::dmacplus + 0x108, 480);
    set(a, pspmap::dmacplus + 0x10C, 512);
    set(a, pspmap::dmacplus + 0x110, 3);
    set(a, pspmap::lcdc + 0x70, 1);
    set(a, pspmap::lcdc, 3);
    a.halt();
    rig.aw(kRegbus + 4, 4);
    for (std::size_t i = 0; i < a.bytes().size(); i++)
        CHECK(rig.arm.write(kArmSram + static_cast<Addr>(i), 1, a.bytes()[i]));
    rig.aw(kRegbus + 4, 0);
    rig.kermit.set_reset(false);
    lcd_dma_start(rig, buffer);

    rig.kermit.run(kMillisecond * 1001);  // 60 frames of 59.94 a second
    rig.healthy();
    CHECK(rig.pictures == 60);
    for (std::uint32_t y = 0; y < 272; y += 17) {
        for (std::uint32_t x = 0; x < 480; x += 19) {
            const std::uint32_t r = (x / 16) & 31;
            const std::uint32_t g = y & 63;
            const std::uint32_t expected = (r << 3 | r >> 2) | (g << 2 | g >> 4) << 8 | 8u << 16 | 0xFF000000u;
            CHECK(rig.ar(buffer + y * 2048 + x * 4) == expected);
        }
    }
    // A picture changed by the ARM is in the buffer a frame later.
    CHECK(rig.arm.write(kVideo + 0x200000, 2, 0xFFFF));
    rig.kermit.run(kMillisecond * 17);
    CHECK(rig.ar(buffer) == 0xFFFFFFFF);
}

}  // namespace

}  // namespace vitaemu
