// The interrupt controller on its own. docs/hardware/arm-mpcore.md.
#include <algorithm>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/diagnostics.h"
#include "hw/arm/core_watch.h"
#include "hw/arm/gic.h"
#include "test_util.h"

namespace vitaemu {

namespace {

// Offsets, by the names of the GIC architecture's first version.
constexpr Addr ICCICR = 0x00, ICCPMR = 0x04, ICCBPR = 0x08, ICCIAR = 0x0C, ICCEOIR = 0x10, ICCRPR = 0x14,
               ICCHPIR = 0x18, ICCABPR = 0x1C;
constexpr Addr ICDDCR = 0x000, ICDICTR = 0x004, ICDISR = 0x080, ICDISER = 0x100, ICDICER = 0x180, ICDISPR = 0x200,
               ICDIPR = 0x400, ICDIPTR = 0x800, ICDSGIR = 0xF00;

struct Rig {
    Diagnostics diag;
    Gic gic{diag};
    std::shared_ptr<Device> cpu = gic.cpu_interface(), dist = gic.distributor();
    Gic::Who as;
    bool irq[4] = {}, fiq[4] = {};
    std::vector<std::string> trace;
    Rig() {
        gic.who = [this] { return as; };
        gic.on_line = [this](unsigned core, ArmLine line, bool level) {
            bool& now = (line == ArmLine::Irq ? irq : fiq)[core];
            CHECK(now != level);  // told of changes only
            now = level;
        };
        gic.on_trace = [this](const std::string& what) { trace.push_back(what); };
    }
    Rig& on(unsigned core, bool secure) {
        as = {core, secure};
        return *this;
    }
    std::uint32_t c(Addr o) const { return cpu->read(o, 4); }
    void c(Addr o, std::uint32_t v) const { cpu->write(o, 4, v); }
    std::uint32_t d(Addr o) const { return dist->read(o, 4); }
    void d(Addr o, std::uint32_t v) const { dist->write(o, 4, v); }
    std::uint32_t b(Addr o) const { return dist->read(o, 1); }  // one byte
    void b(Addr o, std::uint32_t v) const { dist->write(o, 1, v); }

    bool said(const std::string& what) const { return std::ranges::find(trace, what) != trace.end(); }

    // As SKBL sets the controller up: interrupts 128 to 159 secure, everything else not,
    // secure ones are FIQs.
    void start(std::uint32_t cpu_control = 0xB) {
        for (unsigned core = 0; core < 4; core++) {
            on(core, true);
            d(ICDISR, 0xFFFFFFFF);
            c(ICCPMR, 0xF8);
            c(ICCICR, cpu_control);
        }
        on(0, true);
        for (unsigned w = 1; w < 8; w++)
            d(ICDISR + 4 * w, w == 4 ? 0 : 0xFFFFFFFF);
        d(ICDDCR, 3);
    }
    void give(unsigned id, std::uint32_t priority, std::uint32_t targets) {
        const Gic::Who before = as;
        on(0, true);
        b(ICDIPR + id, priority);
        b(ICDIPTR + id, targets);
        d(ICDISER + 4 * (id / 32), 1u << (id % 32));
        as = before;
    }
};

TEST(gic_registers) {
    Rig g;
    // After reset nothing is enabled but the software-generated interrupts, which
    // always are, and everything is secure.
    CHECK(g.c(ICCICR) == 0 && g.c(ICCPMR) == 0 && g.c(ICCBPR) == 2 && g.c(ICCABPR) == 3);
    CHECK(g.c(ICCRPR) == 0xFF && g.c(ICCHPIR) == 1023 && g.c(ICCIAR) == 1023);
    CHECK(g.d(ICDDCR) == 0 && g.d(ICDICTR) == 0xFC67 && g.d(ICDISR) == 0 && g.d(ICDISER) == 0xFFFF &&
          g.d(ICDISER + 4) == 0);
    // Set and clear.
    g.d(ICDISER + 8, 0x80000001);
    g.d(ICDISER + 8, 0x00000010);
    CHECK(g.d(ICDISER + 8) == 0x80000011 && g.d(ICDICER + 8) == 0x80000011);
    g.d(ICDICER + 8, 1);
    CHECK(g.d(ICDISER + 8) == 0x80000010);
    // Interrupts 16 to 26 do not exist, and 0 to 15 cannot be disabled.
    g.d(ICDISER, 0xFFFFFFFF);
    CHECK(g.d(ICDISER) == 0xF800FFFF);
    g.d(ICDICER, 0xFFFFFFFF);
    CHECK(g.d(ICDISER) == 0x0000FFFF);
    g.d(ICDISR, 0xFFFFF7FF);
    CHECK(g.d(ICDISR) == 0xF800F7FF);
    // Priorities have five bits, bytes and words.
    g.d(ICDIPR + 0x40, 0xA7FF3412);
    CHECK(g.d(ICDIPR + 0x40) == 0xA0F83010 && g.b(ICDIPR + 0x43) == 0xA0);
    g.b(ICDIPR + 0x41, 0x48);
    CHECK(g.d(ICDIPR + 0x40) == 0xA0F84810);
    // Targets: four cores. Those of 0 to 31 say which core is asking.
    g.d(ICDIPTR + 0x40, 0xFF020103);
    CHECK(g.d(ICDIPTR + 0x40) == 0x0F020103 && g.b(ICDIPTR + 0x43) == 0x0F);
    CHECK(g.on(2, true).d(ICDIPTR) == 0x04040404 && g.d(ICDIPTR + 0x1C) == 0x04040404);
    g.d(ICDIPTR, 0x01010101);
    CHECK(g.d(ICDIPTR) == 0x04040404 && g.d(ICDIPTR + 0x10) == 0);
    // Settings of 0 to 31 and the CPU interface are a core's own; the rest is shared.
    CHECK(g.d(ICDISR) == 0 && g.d(ICDISER + 8) == 0x80000010);
    g.b(ICDIPR, 0x20);
    g.c(ICCPMR, 0xFF);
    g.c(ICCICR, 0xFFFFFFFF);
    g.c(ICCBPR, 0);
    g.c(ICCABPR, 0xFF);
    CHECK(g.c(ICCPMR) == 0xF8 && g.c(ICCICR) == 0x1F && g.c(ICCBPR) == 2 && g.c(ICCABPR) == 7);
    g.on(0, true);
    CHECK(g.b(ICDIPR) == 0 && g.c(ICCPMR) == 0 && g.c(ICCICR) == 0 && g.c(ICCABPR) == 3);
    // What is not modelled, or cannot be read or written, stops.
    const auto stops = [](const std::function<void()>& f) { return throws<UnmappedOffset>(f); };
    for (Addr o : {0x20u, 0xF8u, Addr{ICCEOIR}})
        CHECK(stops([&] { (void)g.c(o); }));
    for (Addr o : {0x20u, 0xFCu, Addr{ICCIAR}, Addr{ICCRPR}, Addr{ICCHPIR}})
        CHECK(stops([&] { g.c(o, 0); }));
    for (Addr o : {0x00Cu, 0x0A0u, 0x120u, 0x220u, 0x320u, 0x3A0u, 0x500u, 0x900u, 0xC40u, 0xD00u, 0xD20u,
                   Addr{ICDSGIR}, 0xFCCu})
        CHECK(stops([&] { (void)g.d(o); }));
    for (Addr o : {Addr{ICDICTR}, 0x008u, 0x220u, 0x300u, 0x3A0u, 0xC00u, 0xD04u, 0xFE0u})
        CHECK(stops([&] { g.d(o, 0); }));
    CHECK(stops([&] { (void)g.cpu->read(ICCPMR, 1); }) && stops([&] { (void)g.dist->read(ICDISER, 1); }));
    CHECK(stops([&] { (void)g.dist->read(ICDIPR, 2); }) && stops([&] { g.dist->write(ICDIPTR, 2, 0); }));
    CHECK(throws<std::logic_error>([&] { g.gic.set_line(31, true); }));
    CHECK(throws<std::logic_error>([&] { g.gic.set_line(256, true); }));
    CHECK(!g.diag.stopped());
    // A reset puts everything back.
    g.gic.reset();
    CHECK(g.d(ICDISER + 8) == 0 && g.d(ICDIPR + 0x40) == 0 && g.d(ICDIPTR + 0x40) == 0 && g.d(ICDISR) == 0);
    CHECK(g.on(2, true).c(ICCPMR) == 0 && g.c(ICCICR) == 0 && g.c(ICCABPR) == 3);
}

// What the non-secure world sees and can change.
// An access that is not aligned is none of the controller's: refused, and nothing changed.
TEST(gic_unaligned) {
    Rig g;
    const auto refused = [&](Addr offset) {
        return throws<UnmappedOffset>([&] { g.d(offset); }) && throws<UnmappedOffset>([&] { g.d(offset, 0xFFFFFFFF); });
    };
    CHECK(refused(ICDIPR + 0xFD) && refused(ICDIPTR + 0xFF) && refused(ICDIPR + 0x21));
    CHECK(refused(ICDISR + 6) && refused(ICDISER + 5) && refused(ICDICER + 0x1D));
    CHECK(g.d(ICDIPR + 0x20) == 0 && g.d(ICDIPR + 0xFC) == 0 && g.d(ICDIPTR + 0xFC) == 0);
    CHECK(g.d(ICDISR + 4) == 0 && g.d(ICDISER + 4) == 0);
    g.b(ICDIPR + 0xFF, 0xF8);  // a byte is aligned anywhere
    CHECK(g.b(ICDIPR + 0xFF) == 0xF8);
}

TEST(gic_views) {
    Rig g;
    g.start();
    g.give(135, 0x40, 1);  // secure
    g.give(40, 0xC0, 3);   // not
    g.give(41, 0x20, 1);   // not, with a priority only the secure world can give
    g.on(0, false);
    // A secure interrupt's settings read 0, and writing them does nothing.
    CHECK(g.d(ICDISR + 4) == 0 && g.d(ICDISER + 16) == 0 && g.b(ICDIPR + 135) == 0 && g.b(ICDIPTR + 135) == 0);
    g.d(ICDISR + 16, 0xFFFFFFFF);
    g.d(ICDICER + 16, 0xFFFFFFFF);
    g.d(ICDISER + 16, 0xFFFFFFFF);
    g.b(ICDIPR + 135, 0xF8);
    g.d(ICDIPTR + 132, 0x0F0F0F0F);
    g.on(0, true);
    CHECK(g.d(ICDISR + 16) == 0 && g.d(ICDISER + 16) == 0x80 && g.b(ICDIPR + 135) == 0x40 &&
          g.d(ICDIPTR + 132) == 0x01000000);
    // Its own: a priority is the lower half of the range, shifted.
    g.on(0, false);
    CHECK(g.d(ICDISER + 4) == 0x300 && g.b(ICDIPR + 40) == 0x80 && g.b(ICDIPR + 41) == 0x40 &&
          g.d(ICDIPTR + 40) == 0x0103);
    g.b(ICDIPR + 40, 0x55);
    CHECK(g.b(ICDIPR + 40) == 0x50);
    g.d(ICDICER + 4, 0x200);
    g.on(0, true);
    CHECK(g.b(ICDIPR + 40) == 0xA8 && g.d(ICDISER + 4) == 0x100);
    // The distributor's enable and the CPU interface's are the second bit of the secure word.
    g.on(0, false);
    CHECK(g.d(ICDDCR) == 1 && g.c(ICCICR) == 1 && g.d(ICDICTR) == 0xFC67);
    g.d(ICDDCR, 0);
    g.c(ICCICR, 0xFFFFFFFE);
    CHECK(g.on(0, true).d(ICDDCR) == 1 && g.c(ICCICR) == 9);
    g.on(0, false).d(ICDDCR, 0xFFFFFFFF);
    g.c(ICCICR, 1);
    CHECK(g.on(0, true).d(ICDDCR) == 3 && g.c(ICCICR) == 0xB);
    // The priority mask: shifted too, and out of reach while the secure world has it in
    // the upper half.
    g.on(0, false);
    CHECK(g.c(ICCPMR) == 0xF0);
    g.c(ICCPMR, 0x80);
    CHECK(g.c(ICCPMR) == 0x80 && g.on(0, true).c(ICCPMR) == 0xC0);
    g.c(ICCPMR, 0x78);
    g.on(0, false).c(ICCPMR, 0xFF);
    CHECK(g.c(ICCPMR) == 0 && g.on(0, true).c(ICCPMR) == 0x78);
    // The binary point: a register of its own, which the secure world has at +0x1C.
    g.on(0, false).c(ICCBPR, 5);
    CHECK(g.c(ICCBPR) == 5 && g.c(ICCABPR) == 0);
    g.c(ICCABPR, 7);
    CHECK(g.on(0, true).c(ICCBPR) == 2 && g.c(ICCABPR) == 5);
    g.on(0, false).c(ICCBPR, 0);
    CHECK(g.c(ICCBPR) == 3);
    // ... unless the secure world keeps one for both.
    g.on(0, true).c(ICCICR, 0x1B);
    g.on(0, false).c(ICCBPR, 6);
    CHECK(g.c(ICCBPR) == 3 && g.on(0, true).c(ICCABPR) == 3);
    g.c(ICCBPR, 7);
    CHECK(g.on(0, false).c(ICCBPR) == 7);
    CHECK(!g.diag.stopped());
}

TEST(gic_delivery) {
    Rig g;
    // Each thing that keeps an interrupt from a core, one at a time.
    g.gic.set_line(135, true);
    CHECK(!g.fiq[0] && !g.irq[0]);
    g.start();
    CHECK(!g.fiq[0]);  // not enabled
    g.give(135, 0x40, 1);
    CHECK(g.fiq[0] && !g.irq[0] && !g.fiq[1] && g.trace.back() == "core 0: FIQ line high");
    g.b(ICDIPTR + 135, 2);
    CHECK(!g.fiq[0] && g.fiq[1]);
    g.b(ICDIPTR + 135, 3);
    CHECK(g.fiq[0] && g.fiq[1]);
    g.c(ICCPMR, 0x40);  // only what is more urgent than the mask
    CHECK(!g.fiq[0] && g.fiq[1]);
    g.c(ICCPMR, 0x48);
    CHECK(g.fiq[0]);
    g.c(ICCICR, 0xA);
    CHECK(!g.fiq[0]);
    g.c(ICCICR, 0x3);  // secure ones as IRQs
    CHECK(!g.fiq[0] && g.irq[0]);
    g.c(ICCICR, 0xB);
    g.d(ICDDCR, 2);
    CHECK(!g.fiq[0] && !g.fiq[1]);
    g.d(ICDDCR, 3);
    g.d(ICDICER + 16, 0x80);
    CHECK(!g.fiq[0]);
    g.d(ICDISER + 16, 0x80);
    CHECK(g.fiq[0] && g.fiq[1] && g.c(ICCHPIR) == 135);
    // Taken by one core: gone for both, though its line is still high.
    CHECK(g.c(ICCIAR) == 135 && g.said("core 0: takes interrupt 135"));
    CHECK(!g.fiq[0] && !g.fiq[1] && g.c(ICCRPR) == 0x40 && g.c(ICCHPIR) == 1023 && g.on(1, true).c(ICCIAR) == 1023);
    // Ended with the line still high: pending again. With the line low: not.
    g.on(0, true).c(ICCEOIR, 135);
    CHECK(g.fiq[0] && g.fiq[1] && g.c(ICCRPR) == 0xFF);
    CHECK(g.on(1, true).c(ICCIAR) == 135);
    g.gic.set_line(135, false);
    g.c(ICCEOIR, 135);
    CHECK(!g.fiq[0] && !g.fiq[1] && g.trace.back() == "core 1: ends interrupt 135");
    // Low before anyone takes it: a level, so nothing is left.
    g.gic.set_line(135, true);
    g.gic.set_line(135, false);
    CHECK(!g.fiq[0] && g.on(0, true).c(ICCIAR) == 1023);
    // A non-secure one is an IRQ. Lowest priority value first, then lowest number.
    g.c(ICCPMR, 0xF8);
    g.give(200, 0xC0, 1);
    g.give(50, 0xC0, 1);
    g.give(60, 0xB8, 1);
    g.gic.set_line(200, true);
    g.gic.set_line(50, true);
    CHECK(g.irq[0] && !g.fiq[0] && g.on(0, false).c(ICCHPIR) == 50);
    g.gic.set_line(60, true);
    CHECK(g.c(ICCHPIR) == 60 && g.c(ICCIAR) == 60 && g.c(ICCRPR) == 0x70);
    CHECK(!g.irq[0]);  // 50 waits: it is less urgent than what is running
    g.gic.set_line(60, false);
    g.c(ICCEOIR, 60);
    CHECK(g.irq[0] && g.c(ICCIAR) == 50);
    CHECK(!g.diag.stopped());
}

// The clear-pending registers drop what was remembered of an edge. A line that is high
// is not theirs to clear, nor is what a core sent, nor what is of the other world.
// By the manual of the A9 MPCore, r4p1.
TEST(gic_identification) {
    Rig g;
    CHECK(g.d(0x008) == 0x0102043B && g.c(0xFC) == 0x3901243B);
    constexpr std::uint32_t kPeripheral[] = {0x04, 0, 0, 0, 0x90, 0xB3, 0x1B, 0, 0x0D, 0xF0, 0x05, 0xB1};
    for (Addr n = 0; n < std::size(kPeripheral); n++)
        CHECK(g.d(0xFD0 + 4 * n) == kPeripheral[n]);
    g.on(3, false);
    CHECK(g.d(0x008) == 0x0102043B && g.c(0xFC) == 0x3901243B && g.d(0xFFC) == 0xB1);
}

// Which interrupts a core has taken and not ended, and how high the inputs are.
TEST(gic_active) {
    constexpr Addr kActive = 0x300;
    constexpr Addr kInputs = 0xD04;  // from interrupt 32 on
    Rig g;
    g.start();
    g.give(40, 0xA0, 1);
    g.give(130, 0x20, 2);  // a secure one
    g.on(0, false);
    CHECK(g.d(kActive + 4) == 0 && g.d(kInputs) == 0);
    g.gic.set_line(40, true);
    g.gic.set_line(130, true);
    CHECK(g.d(kActive + 4) == 0 && g.d(kInputs) == 0x100 && g.d(kInputs + 12) == 0);
    CHECK(g.c(ICCIAR) == 40 && g.d(kActive + 4) == 0x100 && g.d(ICDISPR + 4) == 0x100);
    g.gic.set_line(40, false);
    CHECK(g.d(kActive + 4) == 0x100 && g.d(kInputs) == 0);
    g.c(ICCEOIR, 40);
    CHECK(g.d(kActive + 4) == 0);
    CHECK(g.on(1, true).c(ICCIAR) == 130 && g.d(kActive + 16) == 4 && g.d(kInputs + 12) == 4);
    CHECK(g.on(1, false).d(kActive + 16) == 0);
    // Those below 32 are a core's own.
    g.on(0, false).d(ICDSGIR, 0x0002'0003);
    CHECK(g.on(2, false).d(kActive) == 0);
    g.on(1, true).c(ICCEOIR, 130);
    CHECK(g.on(1, false).c(ICCIAR) == 3 && g.d(kActive) == 8 && g.on(0, false).d(kActive) == 0);
}

// An interrupt that a program makes wait comes once, however its input is.
TEST(gic_set_pending) {
    constexpr Addr kClear = 0x280;
    Rig g;
    g.start();
    g.give(40, 0xA0, 1);
    g.on(0, false).d(ICDISPR + 4, 0x300);  // 41 has no core to go to
    CHECK(g.irq[0] && g.d(ICDISPR + 4) == 0x100 && g.d(kClear + 4) == 0x100);
    CHECK(g.c(ICCIAR) == 40 && g.d(ICDISPR + 4) == 0);
    g.d(ICDISPR + 4, 0x100);  // once more while it runs
    CHECK(!g.irq[0] && g.d(ICDISPR + 4) == 0x100);
    g.c(ICCEOIR, 40);
    CHECK(g.irq[0]);
    g.d(kClear + 4, 0x100);
    CHECK(!g.irq[0] && g.d(ICDISPR + 4) == 0);
    // The non-secure world reaches its own only, and what a core sends is not made this way.
    g.give(130, 0x20, 1);
    g.on(0, false).d(ICDISPR + 16, 4);
    CHECK(g.on(0, true).d(ICDISPR + 16) == 0);
    g.d(ICDISPR + 16, 4);
    CHECK(g.fiq[0] && g.d(kClear + 16) == 4 && g.c(ICCIAR) == 130);
    g.c(ICCEOIR, 130);
    g.on(2, true).d(ICDISPR, 0xFFFF'FFFF);
    CHECK(g.d(ICDISPR) == 0xF800'0000 && g.on(1, true).d(ICDISPR) == 0);
    // Linux clears the active registers of a later version of the architecture: there is nothing there.
    g.d(0x380, 0xFFFF'FFFF);
    g.d(0x39C, 0xFFFF'FFFF);
    CHECK(g.d(0x380) == 0 && g.d(0x39C) == 0);
}

TEST(gic_clear_pending) {
    constexpr Addr kSet = 0x200;
    constexpr Addr kClear = 0x280;
    Rig g;
    g.start();
    g.on(0, true).d(0xC00 + 4 * (40 / 16), 0xAAAAAAAA);  // 32 to 47 by their edge
    for (unsigned id : {40u, 41u, 50u})
        g.gic.set_line(id, true);
    g.gic.set_line(40, false);
    g.gic.set_line(41, false);
    CHECK(g.d(kSet + 4) == 0x40300);
    g.on(0, false).d(kClear + 4, 0xFFFFFFFF & ~0x200u);
    CHECK(g.d(kSet + 4) == 0x40200);
    g.d(kClear + 4, 0x200);
    CHECK(g.d(kSet + 4) == 0x40000);
    g.gic.set_line(50, false);
    CHECK(g.d(kSet + 4) == 0);
    g.on(0, true).d(0xC00 + 4 * (130 / 16), 0xAAAAAAAA);
    g.gic.set_line(130, true);
    g.gic.set_line(130, false);
    g.on(0, false).d(kClear + 16, 0xFFFFFFFF);
    CHECK(g.on(0, true).d(kSet + 16) == 4);
    g.d(kClear + 16, 0xFFFFFFFF);
    CHECK(g.d(kSet + 16) == 0);
    g.d(ICDSGIR, 0x00018003);
    const std::uint32_t sent = g.d(kSet);
    g.d(kClear, 0xFFFFFFFF);
    CHECK(sent == 8 && g.d(kSet) == sent);
}

// An interrupt that counts by its edge is remembered when the line has gone low again.
TEST(gic_edges) {
    Rig g;
    g.start();
    g.give(200, 0x80, 1);
    g.on(0, true).d(0xC00 + 4 * (200 / 16), 2u << (2 * (200 % 16)));
    CHECK(g.d(0xC00 + 4 * (200 / 16)) >> (2 * (200 % 16)) == (0x55555555u >> (2 * (200 % 16)) | 2));
    CHECK(g.d(0xC00) == 0xAAAAAAAA);
    g.gic.set_line(200, true);
    g.gic.set_line(200, false);
    CHECK(g.irq[0]);
    g.on(0, false);
    CHECK((g.c(ICCIAR) & 0x3FF) == 200 && !g.irq[0]);
    g.c(ICCEOIR, 200);
    CHECK(!g.irq[0]);
    // A line that stays high is one edge.
    g.gic.set_line(200, true);
    CHECK((g.c(ICCIAR) & 0x3FF) == 200);
    g.c(ICCEOIR, 200);
    CHECK(!g.irq[0]);
}

// A core's own edge: its copy of the interrupt's settings, and pending until it takes it.
TEST(gic_private_edge) {
    Rig g;
    g.start();
    CHECK(g.d(0xC04) == 0x7DC00000);
    g.on(1, false).d(ICDISER, 1u << 27);
    g.b(ICDIPR + 27, 0x40);
    g.gic.raise_private(2, 27);  // not enabled there: it waits
    g.gic.raise_private(1, 27);
    CHECK(g.irq[1] && !g.irq[0] && !g.irq[2]);
    CHECK(g.d(ICDISPR) == 1u << 27);
    g.on(0, false);
    CHECK(g.d(ICDISPR) == 0);
    g.on(1, false);
    CHECK(g.c(ICCIAR) == 27 && !g.irq[1] && g.d(ICDISPR) == 0);
    g.gic.raise_private(1, 27);  // again, while the first is being handled
    CHECK(!g.irq[1]);
    g.c(ICCEOIR, 27);
    CHECK(g.irq[1]);
    g.d(0x280, 1u << 27);
    CHECK(!g.irq[1]);
    g.on(2, false).d(ICDISER, 1u << 27);
    g.b(ICDIPR + 27, 0x40);
    CHECK(g.irq[2]);
    g.gic.reset();
    CHECK(!g.irq[2] && g.d(ICDISPR) == 0);
    for (const unsigned id : {15u, 26u, 28u, 31u, 32u})
        CHECK(throws<std::logic_error>([&] { g.gic.raise_private(0, id); }));
    CHECK(throws<std::logic_error>([&] { g.gic.raise_private(4, 27); }));
}

TEST(gic_preemption) {
    Rig g;
    g.start();
    g.give(130, 0x60, 1);
    g.give(131, 0x58, 1);
    g.give(132, 0x40, 1);
    g.gic.set_line(130, true);
    CHECK(g.c(ICCIAR) == 130);
    // Every step of priority counts with binary point 2.
    g.gic.set_line(131, true);
    CHECK(g.fiq[0]);
    g.c(ICCBPR, 4);  // bits 7:5 only: 0x58 is in the group of 0x40, 0x60 above it
    CHECK(g.fiq[0]);
    g.c(ICCBPR, 5);  // bits 7:6: all three together
    CHECK(!g.fiq[0]);
    g.gic.set_line(132, true);
    CHECK(!g.fiq[0]);
    CHECK(g.c(ICCIAR) == 1023 && g.c(ICCHPIR) == 132);  // it does not get through by asking
    g.c(ICCBPR, 7);
    CHECK(!g.fiq[0]);
    g.c(ICCBPR, 2);
    CHECK(g.fiq[0] && g.c(ICCIAR) == 132 && g.c(ICCRPR) == 0x40);
    CHECK(!g.fiq[0]);  // 131 waits for 132
    // Ended in the opposite order.
    g.gic.set_line(132, false);
    g.c(ICCEOIR, 132);
    CHECK(g.c(ICCRPR) == 0x60 && g.fiq[0] && g.c(ICCIAR) == 131);
    g.gic.set_line(131, false);
    g.c(ICCEOIR, 131);
    g.gic.set_line(130, false);
    g.c(ICCEOIR, 130);
    CHECK(g.c(ICCRPR) == 0xFF && !g.fiq[0]);
    // With nothing running even a point of 7 lets one through.
    g.c(ICCBPR, 7);
    g.gic.set_line(130, true);
    CHECK(g.fiq[0] && g.c(ICCIAR) == 130);
    g.gic.set_line(130, false);
    g.c(ICCEOIR, 130);
    // Non-secure ones use their own point, which counts one bit more.
    g.give(40, 0xC0, 1);
    g.give(41, 0xA0, 1);
    g.gic.set_line(40, true);
    g.on(0, false);
    CHECK(g.c(ICCIAR) == 40);
    g.gic.set_line(41, true);
    CHECK(g.irq[0]);
    g.c(ICCBPR, 7);  // bit 7 only
    CHECK(!g.irq[0]);
    g.c(ICCBPR, 6);  // bits 7:6
    CHECK(g.irq[0]);
    // A secure one comes through whatever the non-secure world runs, and its running
    // priority reads 0 there.
    g.on(0, true).c(ICCBPR, 2);
    g.gic.set_line(132, true);
    CHECK(g.fiq[0] && !g.irq[0] && g.c(ICCIAR) == 132 && g.on(0, false).c(ICCRPR) == 0);
    CHECK(!g.diag.stopped());
}

// The set-pending registers say what waits, whether or not it is enabled or has a target.
TEST(gic_pending) {
    Rig g;
    g.on(0, true);
    for (unsigned w = 0; w < 8; w++)
        CHECK(g.d(ICDISPR + 4 * w) == 0);
    g.gic.set_line(177, true);
    g.gic.set_line(184, true);
    CHECK(g.d(ICDISPR + 20) == (1u << 17 | 1u << 24));
    g.gic.set_line(177, false);
    CHECK(g.d(ICDISPR + 20) == 1u << 24);
    g.d(ICDSGIR, 0x02000005);  // a software interrupt to this core
    CHECK(g.d(ICDISPR) == 1u << 5);
    // The non-secure world sees what is its own.
    CHECK(g.on(0, false).d(ICDISPR + 20) == 0 && g.d(ICDISPR) == 0);
    g.on(0, true).d(ICDISR + 20, 1u << 24);
    CHECK(g.on(0, false).d(ICDISPR + 20) == 1u << 24);
}

TEST(gic_sgi) {
    Rig g;
    g.start();
    // Interrupt 3 is non-secure on every core but 2.
    g.on(2, true).d(ICDISR, 0xFFFFFFF7);
    for (unsigned core = 0; core < 4; core++)
        g.on(core, true).b(ICDIPR + 3, 0xA0);
    // To a list, from the non-secure world: only where it is non-secure.
    g.on(1, false).d(ICDSGIR, 0x000D0003);
    CHECK(g.irq[0] && !g.irq[1] && !g.irq[2] && !g.fiq[2] && g.irq[3]);
    CHECK(g.said("core 1: sends interrupt 3 to cores 0 3") && g.on(0, false).c(ICCHPIR) == 0x403);
    // The same from another core stays apart: one answer for each sender.
    g.on(3, false).d(ICDSGIR, 0x00010003);
    CHECK(g.on(0, false).c(ICCIAR) == 0x403 && !g.irq[0]);
    g.c(ICCEOIR, 0x403);
    CHECK(g.irq[0] && g.c(ICCIAR) == 0xC03);
    g.c(ICCEOIR, 0xC03);
    CHECK(!g.irq[0] && g.c(ICCIAR) == 1023 && g.irq[3]);
    CHECK(g.on(3, false).c(ICCIAR) == 0x403);
    g.c(ICCEOIR, 0x403);
    // From the secure world bit 15 says which kind is meant.
    g.on(0, true).d(ICDSGIR, 0x000F0003);
    CHECK(g.fiq[2] && !g.irq[0] && !g.irq[1] && !g.irq[3]);
    g.d(ICDSGIR, 0x000F8003);
    CHECK(g.irq[0] && g.irq[1] && g.irq[3] && g.on(2, true).c(ICCIAR) == 0x003);
    g.c(ICCEOIR, 3);
    CHECK(!g.fiq[2] && !g.irq[2]);
    for (unsigned core : {0u, 1u, 3u}) {
        CHECK(g.on(core, false).c(ICCIAR) == 3);
        g.c(ICCEOIR, 3);
    }
    // To everyone else, and to oneself; the list is not looked at.
    g.on(1, false).d(ICDSGIR, 0x01020005);
    CHECK(g.irq[0] && !g.irq[1] && g.irq[2] && g.irq[3]);
    g.d(ICDSGIR, 0x020D0006);
    CHECK(g.irq[1] && g.c(ICCIAR) == 0x406);
    CHECK(!g.diag.stopped());
    g.d(ICDSGIR, 0x03010006);
    CHECK(g.diag.stopped() && g.diag.report().kind == "unknown interrupt request");
}

// What each world is told of an interrupt that is the other's.
TEST(gic_special_ids) {
    Rig g;
    g.start();
    g.give(135, 0x40, 1);
    g.gic.set_line(135, true);
    CHECK(g.on(0, false).c(ICCHPIR) == 1023 && g.c(ICCIAR) == 1023 && g.fiq[0]);  // not taken
    g.on(0, true).d(ICDICER + 16, 0x80);
    g.give(40, 0xA0, 1);
    g.gic.set_line(40, true);
    CHECK(g.irq[0] && g.c(ICCHPIR) == 1022 && g.c(ICCIAR) == 1022 && g.irq[0]);  // not taken either
    g.c(ICCICR, 0xF);  // the secure world may take non-secure ones
    CHECK(g.c(ICCHPIR) == 40 && g.c(ICCIAR) == 40 && !g.irq[0]);
    g.gic.set_line(40, false);
    g.c(ICCEOIR, 40);
    // Ending a special number does nothing.
    g.c(ICCEOIR, 1022);
    g.c(ICCEOIR, 1023);
    CHECK(!g.diag.stopped() && g.c(ICCRPR) == 0xFF);
    // The non-secure world cannot end a secure interrupt.
    g.d(ICDISER + 16, 0x80);
    CHECK(g.c(ICCIAR) == 135);
    g.on(0, false).c(ICCEOIR, 135);
    CHECK(!g.diag.stopped() && g.on(0, true).c(ICCRPR) == 0x40);
}

// A core that sleeps in an interrupt's handler ends the interrupt when it wakes, and the
// controller has been reset since. With nothing running the write changes nothing.
TEST(gic_end_after_reset) {
    Rig g;
    g.start();
    g.give(130, 0x60, 1);
    g.on(1, true).c(ICCEOIR, 0x0C0A);  // interrupt 10, sent by core 3
    g.on(0, true).c(ICCEOIR, 130);
    CHECK(!g.diag.stopped());
    g.gic.set_line(130, true);
    CHECK(g.on(0, true).c(ICCIAR) == 130);
    g.c(ICCEOIR, 130);
    CHECK(!g.diag.stopped());
}

// An end that does not fit what is running is a mistake of the guest's, or of this model: a stop.
TEST(gic_bad_end) {
    const auto stop_of = [](const std::function<void(Rig&)>& f) {
        Rig g;
        g.start();
        g.give(130, 0x60, 1);
        g.give(131, 0x40, 1);
        g.gic.set_line(130, true);
        CHECK(g.c(ICCIAR) == 130);
        g.gic.set_line(131, true);
        CHECK(g.c(ICCIAR) == 131);
        CHECK(!g.diag.stopped());
        f(g);
        CHECK(g.diag.stopped() && g.diag.report().kind == "bad end of interrupt");
        return g.diag.report().detail;
    };
    CHECK(stop_of([](Rig& g) { g.c(ICCEOIR, 140); }).find("140") != std::string::npos);
    CHECK(stop_of([](Rig& g) { g.c(ICCEOIR, 130); }).find("131") != std::string::npos);  // not the last one taken
    // An SGI's end has to name its sender.
    CHECK(stop_of([](Rig& g) {
              g.b(ICDIPR, 0x08);
              g.d(ICDISR, 0);
              g.on(2, true).d(ICDSGIR, 0x00010000);
              CHECK(g.on(0, true).c(ICCIAR) == 0x800);
              g.c(ICCEOIR, 0);
          }).find("interrupt 0") != std::string::npos);
}

// The page of a core's floating-point exceptions and branches, with a core of the test's own.
TEST(core_watch_registers) {
    using K = ArmWay::Kind;
    CoreWatch watch;
    bool line = false;
    watch.on_interrupt = [&](bool level) { line = level; };
    // Without a core it is storage, and there was no branch.
    watch.write(0, 4, 0x87);
    watch.write(0x100, 4, 1);
    CHECK(watch.read(0x100, 4) == 1 && watch.read(0x004, 4) == 0 && watch.read(0x20C, 4) == 0 &&
          watch.read(0x3FC, 4) == 0 && !line);
    for (Addr at : {0x000u, 0x008u, 0x104u, 0x1FCu, 0x400u})
        CHECK(throws<UnmappedOffset>([&] { watch.read(at, 4); }));
    CHECK(throws<UnmappedOffset>([&] { watch.read(0x200, 2); }));
    CHECK(throws<UnmappedOffset>([&] { watch.write(0x200, 4, 0); }));

    std::uint32_t asked = ~0u;
    std::uint32_t set = 0;
    ArmWays w;
    watch.watch_float = [&](std::uint32_t flags) {
        asked = flags;
        return set & flags;
    };
    watch.watch_ways = [&](bool on) { w.on = on; };
    watch.ways = [&] { return w; };
    // The first exceptions stay in the status until it is cleared; and are back if the core still has them.
    watch.write(0, 4, 0x87);
    CHECK(asked == 0x87 && !line);
    set = 0x12;
    watch.float_flags(0x02);
    CHECK(asked == 0 && line && watch.read(0x004, 4) == 0x02);
    watch.write(0, 4, 0x10);  // not looked at while there is a status
    CHECK(asked == 0 && line && watch.read(0x004, 4) == 0x02);
    watch.write(0x004, 4, 0);
    CHECK(line);
    watch.write(0x004, 4, 1);
    CHECK(line && watch.read(0x004, 4) == 0x10 && asked == 0);
    set = 0;
    watch.write(0x004, 4, 1);
    CHECK(!line && watch.read(0x004, 4) == 0 && asked == 0x10);

    // Four words for a branch.
    CHECK(watch.read(0x100, 4) == 0);
    w.last = 5;
    watch.write(0x100, 4, 1);
    CHECK(w.on && watch.read(0x100, 4) == 0x501);
    const auto four = [&](unsigned n) {
        return std::vector<std::uint32_t>{watch.read(0x200 + 16 * n, 4), watch.read(0x204 + 16 * n, 4),
                                          watch.read(0x208 + 16 * n, 4), watch.read(0x20C + 16 * n, 4)};
    };
    using Four = std::vector<std::uint32_t>;
    w.all[0] = {K::Branch, true, true, true, 0, 0x1001, 0x2001, 7};
    w.all[1] = {K::Branch, false, false, false, 0, 0x1000, 0x2000, 7};
    w.all[2] = {K::Indirect, true, false, true, 0, 0x1000, 0x2001, 7};
    w.all[3] = {K::Barrier, false, false, true, 0, 0x1000, 0x1004, 7};
    w.all[31] = {K::Exception, false, false, true, 4, 0x1000, 0x10, 7};
    CHECK(four(0) == (Four{7, 0x1000, 0x2000, 0x8000'1700}) && four(1) == (Four{7, 0x1000, 0x2000, 0x8000'0000}));
    CHECK(four(2) == (Four{7, 0x1000, 0x2000, 0x8000'1501}) && four(3) == (Four{7, 0x1000, 0x1004, 0x8000'0403}));
    CHECK(four(4) == (Four{0, 0, 0, 0}) && four(31) == (Four{7, 0x1000, 0x10, 0x8000'04C2}));
    for (const auto& [number, shown] :
         {std::pair{1u, 9u}, {2u, 0xAu}, {3u, 0xBu}, {5u, 0xEu}, {6u, 0xFu}, {7u, 0xBu}, {13u, 2u}}) {
        w.all[31].exception = static_cast<std::uint8_t>(number);
        CHECK((four(31)[3] >> 4 & 0xF) == shown);
    }
    watch.float_flags(0x80);
    CHECK(line);
    watch.reset();
    CHECK(!line && watch.read(0x004, 4) == 0 && asked == 0);
}

}  // namespace

}  // namespace vitaemu
