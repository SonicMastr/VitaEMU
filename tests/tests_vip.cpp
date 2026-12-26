// The VIP's two big-endian cores, with programs of our own: docs/hardware/vip.md.
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cpu/mep/mep.h"
#include "hw/vip/vip.h"
#include "hw/vip/vip_control.h"
#include "hw/vip/vip_units.h"
#include "mep_asm.h"
#include "test_util.h"

using namespace vitaemu;
using namespace vitaemu::mepasm;

namespace {

// Puts a program where a core that swaps lanes finds it.
void load_swapped(std::span<std::uint8_t> to, const Asm& a) {
    const Bytes code = a.bytes();
    for (std::size_t i = 0; i < code.size(); i++)
        to[i ^ 6] = code[i];
}

struct Swapped {
    Bus bus;
    Diagnostics diag;
    std::shared_ptr<Ram> low = std::make_shared<Ram>(0x1000), vectors = std::make_shared<Ram>(0x1000), main = std::make_shared<Ram>(0x1000);
    MepCpu cpu{bus, diag};

    Swapped() {
        bus.map_ram(0, low, 0, 0x1000, "low");
        bus.map_ram(0x0020'0000, vectors, 0, 0x1000, "vectors");
        bus.map_ram(0x0080'0000, main, 0, 0x1000, "main");
        cpu.swapped_lanes = cpu.own_vectors = true;
        cpu.ctrl[mepreg::cfg] = 0;
        cpu.set_pc(0x0080'0000);
    }
    void run(const Asm& a, std::uint64_t count) {
        load_swapped(main->bytes(), a);
        cpu.run(count);
    }
};

// A 32-bit instruction that lies across two groups of 8 bytes, and every size of access.
void mep_swapped_lanes() {
    Swapped s;
    const std::uint8_t bytes[8] = {0x10, 0x11, 0x12, 0x13, 0x94, 0x95, 0x96, 0x97};
    std::copy(std::begin(bytes), std::end(bytes), s.main->bytes().begin() + 0x100);
    Asm a(0x0080'0000);
    a.nop();
    a.movh(r1, 0x80); a.or3(r1, r1, 0x100);  // 2, 6: the second is at 6 to 9
    a.lw(r2, r1); a.lhu(r3, r1); a.lbu(r4, r1); a.lb(r5, r1); a.lh(r6, r1);
    a.addi(r1, 4); a.lw(r7, r1); a.lbu(r8, r1);
    a.addi(r1, 8); a.movi8(r9, 0x5A); a.sb(r9, r1);
    a.addi(r1, 4); a.li(r9, 0x1122'3344); a.sw(r9, r1);
    s.run(a, 18);
    CHECK(!s.diag.stopped());
    CHECK(s.cpu.gpr[1] == 0x0080'0110);
    CHECK(s.cpu.gpr[2] == 0x9796'9594 && s.cpu.gpr[7] == 0x1312'1110);
    CHECK(s.cpu.gpr[3] == 0x9796 && s.cpu.gpr[4] == 0x97 && s.cpu.gpr[8] == 0x13);
    CHECK(s.cpu.gpr[5] == 0xFFFF'FF97 && s.cpu.gpr[6] == 0xFFFF'9796);
    const auto m = s.main->bytes();
    CHECK(m[0x10C ^ 7] == 0x5A);  // the byte at 10C
    CHECK(m[0x114] == 0x44 && m[0x117] == 0x11);

    // Words that lie across two: these cores read bytes from the high end, so the shift is the other way.
    for (unsigned at = 0; at < 4; at++) {
        Swapped u;
        std::copy(std::begin(bytes), std::end(bytes), u.main->bytes().begin() + 0x100);
        Asm b(0x0080'0000);
        b.movh(r1, 0x80); b.or3(r1, r1, static_cast<std::uint16_t>(0x100 + at));
        b.ssarb(0, r1); b.lw(r2, r1); b.addi(r1, 4); b.lw(r3, r1); b.fsft(r2, r3);
        u.run(b, 7);
        std::uint32_t expected = 0;
        for (unsigned i = 0; i < 4; i++)
            expected = expected << 8 | u.main->bytes()[(0x100 + at + i) ^ 7];
        CHECK(!u.diag.stopped() && u.cpu.gpr[2] == expected);
    }
}

void mep_own_vectors() {
    Swapped s;
    Asm ints(0x0020'0030 + 4 * 6);
    ints.reti();
    load_swapped(s.vectors->bytes().subspan(0x48), ints);
    Asm a(0x0080'0000);
    a.movi8(r1, 0x10); a.stc(r1, c_cfg);
    a.movi8(r1, 1); a.slli(r1, 24); a.stcb(r1, 4);
    a.movi8(r1, 0x40); a.stcb(r1, 2);
    a.movu16(r1, 0x101); a.stc(r1, c_psw);
    a.nop();
    s.cpu.set_irq(6, true);
    s.run(a, 9);
    CHECK(s.cpu.pc() == 0x0080'0000 + 24);
    s.cpu.run(1);  // the interrupt is taken and reti runs
    CHECK(s.cpu.pc() == 0x0080'0000 + 24 && (s.cpu.ctrl[mepreg::psw] & 1));

    // An exception before the core has moved its vectors.
    Swapped early;
    Asm d(0x0080'0000);
    d.movi8(r1, 5); d.movi8(r2, 0); d.divu(r1, r2);
    early.run(d, 3);
    CHECK(early.cpu.pc() == 0x0C);
}

struct Asked : MepCpu::ControlRegisters {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> written;
    bool read(std::uint32_t reg, std::uint32_t& value) override { value = reg * 2; return reg != 0x900; }
    bool write(std::uint32_t reg, std::uint32_t value) override { written.emplace_back(reg, value); return true; }
};

void mep_control_registers() {
    Swapped s;
    Asked asked;
    s.cpu.control_registers = &asked;
    CHECK(s.cpu.control_bus_read(1) == 2 && s.cpu.control_bus_read(3) == 6 && s.cpu.control_bus_read(0x800) == 0x1000);
    s.cpu.control_bus_write(3, 7);
    s.cpu.control_bus_write(2, 9);  // the core's own
    CHECK(asked.written == (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{3, 7}}) && s.cpu.control_bus_read(2) == 9);
    CHECK(!s.diag.stopped());
    s.cpu.control_bus_read(0x900);
    CHECK(s.diag.stopped());
}

constexpr Addr kImageAt = 0x4080'0000, kMemory = 0x4000'0000;

struct Chip {
    Diagnostics diag;
    std::shared_ptr<Ram> memory = std::make_shared<Ram>(0x100'0000), video = std::make_shared<Ram>(0x1000);
    Vip vip{{{kMemory, memory}, {0x2000'0000, video}}, diag, 6};
    std::vector<std::pair<unsigned, bool>> line;

    Chip() {
        vip.windows = [] { return VipWindows{kImageAt, {0x4020'0000, 0x4040'0000}}; };
        vip.on_interrupt = [this](unsigned slot, bool level) { line.emplace_back(slot, level); };
    }
    void load(const Asm& a) { load_swapped(memory->bytes().subspan(kImageAt - kMemory), a); }
    std::uint32_t word(Addr at) const {  // as the ARM reads it
        const auto b = memory->bytes().subspan(at - kMemory, 4);
        return b[0] | b[1] << 8 | b[2] << 16 | static_cast<std::uint32_t>(b[3]) << 24;
    }
};

// Both begin at the image, each with its number and RAM of its own; what one writes at 100
// the ARM finds at 104. The locks and the mailbox cross in the same way.
void vip_cores() {
    Chip c;
    Asm a(0x0080'0000);
    a.ldc(r1, c_id); a.srli(r1, 16);
    a.mov(r8, r1); a.slli(r8, 3);
    a.li(r2, 0x4000'0100); a.add3(r2, r2, r8); a.or3(r3, r1, 0x50); a.sw(r3, r2);
    a.li(r4, 0x0020'0000); a.sw(r3, r4);           // the same place in the RAM of each
    a.li(r5, 0xE310'8004); a.lw(r6, r5); a.sw(r6, r2);  // lock 0: one gets it
    a.nop(); a.nop(); a.nop(); a.nop(); a.nop(); a.nop(); a.nop(); a.nop();
    a.lw(r7, r4); a.addi(r2, 16); a.sw(r7, r2);
    a.li(r2, 0xE310'6054); a.mov(r8, r1); a.slli(r8, 2); a.sub(r2, r8);
    a.movi8(r3, 4); a.sw(r3, r2);
    a.halt();
    c.load(a);
    CHECK(c.vip.held() && c.vip.stays_asleep());
    c.vip.hold(false);
    const RunResult r = c.vip.run(1000);
    CHECK(!c.diag.stopped());
    CHECK(r.reason == StopReason::Sleep && c.vip.stays_asleep());
    CHECK(c.word(0x4000'0104) == 0 && c.word(0x4000'010C) == 1);
    CHECK(c.word(0x4000'0114) == 0x50 && c.word(0x4000'011C) == 0x51);
    CHECK(c.vip.read(0x50, 4) == 4 && c.vip.read(0x54, 4) == 4);
    CHECK(c.line == (std::vector<std::pair<unsigned, bool>>{{0, true}, {1, true}}));
    c.vip.write(0xD0, 4, 4);
    CHECK(c.vip.read(0x50, 4) == 0 && c.line.back() == std::pair(0u, false));
    const auto locks = c.vip.locks();
    CHECK(locks->read(0, 4) == 1 && locks->read(0x3000, 4) == 0 && locks->read(0x3000, 4) == 1);
    locks->write(0x3000, 4, 0);
    CHECK(locks->read(0x3004, 4) == 0 && locks->read(0x3000, 4) == 1);  // two words, one lock
    locks->write(0x3004, 4, 0);
    CHECK(locks->read(0x3000, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { locks->read(0x3008, 4); }));
    c.vip.hold(true);
    CHECK(c.vip.read(0x54, 4) == 0 && c.line.back() == std::pair(1u, false));
}

// The ARM rings core 1, which sleeps; its interrupt is number 1. With 0 for it in register 3 it
// asks as long as the mailbox holds something, else once, until the core takes it back.
void vip_mailbox_taken(bool by_level) {
    Chip c;
    Asm jump(0x0020'0034);
    jump.jmp24(0x0080'0100);
    const Bytes j = jump.bytes();
    Asm a(0x0080'0000);
    a.movi8(r1, 0x10); a.stc(r1, c_cfg);
    a.li(r1, 0x0020'0034); a.movu16(r2, j[0] | j[1] << 8); a.sh(r2, r1);
    a.addi(r1, 2); a.movu16(r2, j[2] | j[3] << 8); a.sh(r2, r1);
    a.movi8(r1, 0x30); a.stcb(r1, 4);
    a.movi8(r1, by_level ? ~2 : ~0); a.stcb(r1, 3);
    a.movi8(r1, 2); a.stcb(r1, 2);
    a.movu16(r1, 0x101); a.stc(r1, c_psw);
    a.label("again"); a.halt(); a.bra("again");
    a.org(0x0080'0100);
    a.li(r1, 0xE310'6150); a.lw(r2, r1);
    if (by_level) {  // one at a time: the line stays while there are more
        a.neg(r3, r2); a.and_(r2, r3);
    }
    a.sw(r2, r1);  // what is written back is gone
    if (!by_level) {
        a.movi8(r3, -3); a.stcb(r3, 1);
    }
    a.li(r1, 0x4000'0000); a.lw(r3, r1); a.add3(r2, r2, r3); a.sw(r2, r1);  // summed: once for each
    a.reti();
    c.load(a);
    c.vip.hold(false);
    c.vip.run(1000);
    CHECK(!c.diag.stopped() && c.vip.stays_asleep());
    c.vip.write(0x154, 4, 0x21);
    CHECK(!c.vip.stays_asleep() && c.vip.read(0x154, 4) == 0x21);
    c.vip.run(1000);
    CHECK(!c.diag.stopped() && c.vip.stays_asleep());
    CHECK(c.vip.read(0x154, 4) == 0 && c.word(0x4000'0004) == 0x21);
    c.vip.write(0x154, 4, 0x100);
    c.vip.run(1000);
    CHECK(!c.diag.stopped() && c.vip.stays_asleep() && c.word(0x4000'0004) == 0x121);
}

void vip_mailbox() {
    vip_mailbox_taken(false);
    vip_mailbox_taken(true);
}

struct Control {
    Bus bus;
    Diagnostics diag;
    std::shared_ptr<Ram> bank0 = std::make_shared<Ram>(0x4000), bank1 = std::make_shared<Ram>(0x1'0000), memory = std::make_shared<Ram>(0x80'0000);
    std::vector<unsigned> raised;
    std::uint64_t now = 0;
    std::unique_ptr<VipControl> regs;

    explicit Control(unsigned core = 1) {
        bus.map_ram(0x0020'0000, bank0, 0, 0x4000, "bank 0");
        bus.map_ram(0x0060'0000, bank1, 0, core ? 0x1'0000 : 0x1A00, "bank 1");
        bus.map_ram(kMemory, memory, 0, 0x80'0000, "memory");
        regs = std::make_unique<VipControl>(core, bus, *bank0, *bank1, std::array<Addr, 2>{kMemory + 0x10'0000, kMemory});
        regs->on_interrupt = [this](unsigned n, bool level) { if (level) raised.push_back(n); };
        regs->clock = [this] { return now; };
        for (std::size_t i = 0; i < 0x80'0000; i++)
            memory->bytes()[i] = static_cast<std::uint8_t>(i * 7 + (i >> 8));
    }
    std::uint32_t get(std::uint32_t reg) { std::uint32_t v = 0; CHECK(regs->read(reg, v)); return v; }
    void put(std::uint32_t reg, std::uint32_t v) { CHECK(regs->write(reg, v)); }
    void dma(std::uint32_t flags, std::uint32_t external, std::uint32_t local, std::uint32_t p0 = 0, std::uint32_t p1 = 0) {
        put(0x1002, flags); put(0x1003, external); put(0x1004, local); put(0x1005, p0); put(0x1006, p1);
    }
    void word0(std::size_t at, std::uint32_t v) {  // as a core writes one into bank 0
        for (unsigned i = 0; i < 4; i++)
            bank0->bytes()[(at ^ 4) + i] = static_cast<std::uint8_t>(v >> 8 * i);
    }
    static bool same(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) { return std::equal(a.begin(), a.end(), b.begin(), b.end()); }
};

// Two requests, the second given while the first is the engine's: an interrupt for each.
void vip_dma_plain() {
    Control c;
    c.put(1, 0);
    c.put(0x1001, 1);
    c.dma(1, kMemory + 0x40, 0x2010 << 16 | 0x20);
    c.put(0x1000, 1);
    CHECK(c.get(0x1000) == 0 && c.raised == std::vector<unsigned>{0});
    c.put(0x1000, 0);  // stops it: nothing is under way any more
    CHECK(c.get(0x1000) == 0 && c.raised.size() == 1 && !c.regs->write(0x1000, 2));
    CHECK(Control::same(c.bank0->bytes().subspan(0x2010, 0x20), c.memory->bytes().subspan(0x40, 0x20)));
    c.dma(2, kMemory + 0x80, 0x100 << 16 | 0x10);
    CHECK(c.raised.size() == 1 && c.get(1) == 1);
    c.put(1, ~1u);
    CHECK(c.get(1) == 0);
    c.bank1->bytes()[0x103] = 0xA5;
    c.put(0x1000, 1);
    CHECK(c.raised.size() == 2 && c.memory->bytes()[0x83] == 0xA5);
    // With the engine's own switch off nobody is told.
    c.put(0x1001, 0);
    c.put(0x1000, 1);
    CHECK(c.raised.size() == 2);
    std::uint32_t v = 0;
    c.dma(1, 0xD000'0000, 0x20);
    CHECK(!c.regs->write(0x1000, 1));  // nothing is there
    c.dma(1, kMemory + 4, 0x20);
    CHECK(!c.regs->write(0x1000, 1));  // the engine moves 8 bytes at a time
    c.dma(0x4001, kMemory, 0x20);
    CHECK(!c.regs->write(0x1000, 1) && !c.regs->read(0x1007, v));
}

// A list in bank 0; columns of 8 bytes of a picture in the work memory, 8 KB from one row
// to the next, gathered into bank 1 and put back one column on.
void vip_dma_columns() {
    Control c;
    c.put(0x1001, 1);
    const std::uint32_t at = 3u << 19 | 5u << 3;  // column 3, row 5 of space 0
    c.word0(0x80, at); c.word0(0x84, 0x6000u << 16 | 2);
    c.word0(0x88, at + 0x2000'0000); c.word0(0x8C, 0x6100u << 16 | 1);
    c.dma(0x31203 | 0x800, 0, 0x80u << 16 | 16, 16, 0x2'0000);
    c.put(0x1000, 1);
    const auto m = c.memory->bytes();
    const auto cell = [&](std::size_t base, unsigned column, unsigned row) { return m.subspan(base + row * 0x2000 + column * 8, 8); };
    const auto b = c.bank1->bytes();
    CHECK(Control::same(b.subspan(0x6000, 8), cell(0x10'0000, 3, 5)) && Control::same(b.subspan(0x6008, 8), cell(0x10'0000, 3, 6)));
    CHECK(Control::same(b.subspan(0x6010, 8), cell(0x10'0000, 5, 5)) && Control::same(b.subspan(0x6018, 8), cell(0x10'0000, 5, 6)));
    CHECK(Control::same(b.subspan(0x6100, 8), cell(0, 3, 5)));
    c.word0(0x80, at + (1u << 19));
    c.dma(0x31102 | 0x800, 0, 0x80u << 16 | 8, 16, 0x2'0000);
    c.put(0x1000, 1);
    CHECK(Control::same(b.subspan(0x6010, 8), cell(0x10'0000, 6, 5)));
}

// Fills repeat 8 bytes so many times; the RAMs copy to each other.
void vip_dma_fill() {
    Control c;
    c.put(0x1001, 1);
    c.word0(0x20, 0x8080'8080); c.word0(0x24, 0x0102'0304);
    c.word0(0x80, 0x0020'0020); c.word0(0x84, 0x3B40u << 16 | 3);
    std::fill(c.bank1->bytes().begin(), c.bank1->bytes().end(), std::uint8_t{0xEE});
    c.dma(0xA04, 0, 0x80u << 16 | 8, 8);
    c.put(0x1000, 1);
    const auto b = c.bank1->bytes();
    CHECK(b[0x3B3F] == 0xEE && b[0x3B58] == 0xEE);
    for (std::size_t i = 0; i < 24; i++)
        CHECK(b[0x3B40 + i] == c.bank0->bytes()[0x20 + i % 8]);
    // A word of the work memory, from bank 0.
    c.word0(0x80, 2u << 19 | 9u << 3); c.word0(0x84, 0x20u << 16 | 1);
    c.dma(0x31A00, 0, 0x80u << 16 | 8, 8);
    c.put(0x1000, 1);
    CHECK(Control::same(c.memory->bytes().subspan(0x10'0000 + 9 * 0x2000 + 16, 8), c.bank0->bytes().subspan(0x20, 8)));
    // Bank 0 to bank 1 without a pattern.
    c.word0(0x80, 0x0020'0020); c.word0(0x84, 0x200u << 16 | 8);
    c.dma(0x804, 0, 0x80u << 16 | 8);
    c.put(0x1000, 1);
    CHECK(Control::same(b.subspan(0x200, 8), c.bank0->bytes().subspan(0x20, 8)));
}

// The first core sees part of bank 1 a second time, each 8 bytes turned round: what the ARM
// wrote as bytes is then in the order the core counts them.
void vip_turned_view() {
    Control c(0);
    c.put(0x1001, 1);
    for (unsigned i = 0; i < 16; i++)
        c.bank1->bytes()[0x1608 + i] = static_cast<std::uint8_t>(0x40 + i);
    c.word0(0x80, 0x0060'1A08); c.word0(0x84, 0x2100u << 16 | 16);
    c.dma(0x805, 0, 0x80u << 16 | 8);
    c.put(0x1000, 1);
    for (unsigned i = 0; i < 16; i++)
        CHECK(c.bank0->bytes()[(0x2100 + i) ^ 7] == 0x40 + i);
    // The second firmware has the engine write there, from memory. Beside it nothing turns, nor in bank 0.
    for (unsigned i = 0; i < 16; i++)
        c.memory->bytes()[0x40 + i] = static_cast<std::uint8_t>(0x80 + i);
    c.word0(0x80, kMemory + 0x40); c.word0(0x84, 0x1A00u << 16 | 16);
    c.word0(0x88, kMemory + 0x40); c.word0(0x8C, 0x1E00u << 16 | 16);
    c.dma(0x803, 0, 0x80u << 16 | 16);
    c.put(0x1000, 1);
    c.dma(1, kMemory + 0x40, 0x1A00u << 16 | 16);
    c.put(0x1000, 1);
    for (unsigned i = 0; i < 16; i++) {
        CHECK(c.bank1->bytes()[(0x1600 + i) ^ 7] == 0x80 + i);
        CHECK(c.bank1->bytes()[0x1E00 + i] == 0x80 + i && c.bank0->bytes()[0x1A00 + i] == 0x80 + i);
    }
    Control second(1);
    second.memory->bytes()[0x40] = 0x77;
    second.dma(3, kMemory + 0x40, 0x1A00u << 16 | 8);
    second.put(0x1000, 1);
    CHECK(second.bank1->bytes()[0x1A00] == 0x77);
}

void vip_timer_and_kept() {
    Control c;
    CHECK(c.get(0x4030) == 0);
    c.put(0x4000, 0); c.put(0x4003, 0); c.put(0x4000, 1); c.put(0x4004, 0xFFFF'FFFF);
    c.now = 100;
    CHECK(c.get(0x4004) == 0xFFFF'FFFF);
    c.put(0x4002, 1);
    c.now = 350;
    CHECK(c.get(0x4004) == 0xFFFF'FFFF - 250);
    c.put(0x4002, 0);
    c.now = 1000;
    CHECK(c.get(0x4004) == 0xFFFF'FFFF - 250);
    c.put(0x6800, 0x1F);
    CHECK(c.get(0x6800) == 0x1F);
    c.regs->raise(6);
    c.put(1, ~0u);
    CHECK(c.raised == std::vector<unsigned>{6} && c.get(1) == 0x40);
    std::uint32_t v = 0;
    CHECK(!c.regs->read(0x4010, v));
}

// The places in the pipeline of macroblocks. The last is only ever cleared.
void vip_unit_slots() {
    Control c;
    VipUnits units(c.bus, *c.bank1, {kMemory + 0x10'0000, kMemory}, c.diag, [](unsigned) {});
    std::uint32_t v = 9;
    for (std::uint32_t n = 0x6011; n <= 0x6019; n++)
        CHECK(units.write(n, n & 3) && units.read(n, v) && v == (n & 3));
    CHECK(units.write(0x601D, 0) && units.read(0x601D, v) && v == 0);
    CHECK(!units.write(0x601D, 1));
    CHECK(!units.write(0x601B, 0) && !units.write(0x601C, 0) && !units.write(0x601E, 0));
}

// A line by level is as its source has it, whatever is written to register 1; by edge it is kept.
void vip_interrupt_levels() {
    Control c;
    std::vector<bool> line;
    c.regs->on_interrupt = [&](unsigned n, bool level) { CHECK(n == 1); line.push_back(level); };
    c.put(3, ~2u);
    c.regs->set_line(1, true);
    CHECK(c.get(1) == 2);
    c.put(1, 0);
    CHECK(c.get(1) == 2 && line == std::vector<bool>{true});
    c.regs->set_line(1, false);
    CHECK(c.get(1) == 0 && line == (std::vector<bool>{true, false}));
    c.put(3, ~0u);
    c.regs->set_line(1, true);
    c.regs->set_line(1, false);
    CHECK(c.get(1) == 2 && line.size() == 3 && line.back());
    c.put(1, ~2u);
    CHECK(c.get(1) == 0 && line.size() == 4 && !line.back());
    // One kept by edge is gone as the line goes by level.
    c.regs->set_line(1, true);
    c.regs->set_line(1, false);
    c.put(3, ~2u);
    CHECK(c.get(1) == 0 && line.size() == 6 && !line.back());
}

// The timer's interrupt comes so many ticks after it is asked for, once.
void vip_timer_interrupt() {
    Control c;
    CHECK(!c.regs->write(0x4005, 1));  // the timer stands
    c.put(0x4000, 1); c.put(0x4002, 1);
    c.now = 1000;
    c.put(0x4007, 0x2000);
    CHECK(!c.regs->due());
    c.put(0x4005, 1);
    CHECK(c.regs->due() == 1000 + 0x2000);
    c.regs->tick(1000 + 0x1FFF);
    CHECK(c.raised.empty());
    c.regs->tick(1000 + 0x2000);
    CHECK(c.raised == std::vector<unsigned>{4} && !c.regs->due());
    c.regs->tick(1'000'000);
    CHECK(c.raised.size() == 1);
    c.put(0x4005, 1);
    c.put(0x4005, 0);
    CHECK(!c.regs->due());
}

// A core rests by it: with interrupts off it halts, and goes on as the time has come, though
// both cores sleep. The image is all there at 0 as well, and the video memory at its place.
void vip_rests() {
    Chip c;
    Asm a(0x0080'0000);
    a.ldc(r1, c_id); a.srli(r1, 16);
    a.bnei(r1, 0, "other");
    a.li(r3, 0x3'0000); a.stcb(r3, 4);
    a.movi8(r3, 0x10); a.stcb(r3, 2);
    a.movi8(r3, 1); a.stcb(r3, 0x4000); a.stcb(r3, 0x4002);
    a.li(r2, 5000); a.stcb(r2, 0x4007); a.stcb(r3, 0x4005);
    a.halt();
    a.li(r4, 0x0000'5000); a.lw(r5, r4);
    a.li(r2, 0x4000'0100); a.sw(r5, r2);
    a.movi8(r3, 0); a.stcb(r3, 1);
    a.halt();
    a.label("other");
    a.li(r2, 0x2000'0100); a.movi8(r3, 0x66); a.sw(r3, r2);
    a.halt();
    c.load(a);
    c.memory->bytes()[kImageAt - kMemory + 0x5004] = 0x5A;
    c.vip.hold(false);
    RunResult r = c.vip.run(1000);
    CHECK(!c.diag.stopped());
    CHECK(r.reason == StopReason::Budget && r.cycles == 1000 && !c.vip.stays_asleep());
    // The timer's 5,000 clocks are 2,857 instructions.
    CHECK(c.video->bytes()[0x104] == 0x66);
    r = c.vip.run(1500);
    CHECK(r.cycles == 1500 && c.word(0x4000'0104) == 0);
    r = c.vip.run(10'000);
    CHECK(!c.diag.stopped() && c.word(0x4000'0104) == 0x5A);
    CHECK(r.reason == StopReason::Sleep && r.cycles > 350 && r.cycles < 700 && c.vip.stays_asleep());
}

// The timer counts clocks, of which an instruction takes 28/16.
void vip_timer_clocks() {
    Asm a(0x0080'0000);
    a.ldc(r1, c_id); a.srli(r1, 16); a.bnez(r1, "rest");
    a.li(r1, 0xFFFF'FFFF); a.stcb(r1, 0x4004);
    a.movi8(r1, 1); a.stcb(r1, 0x4000); a.stcb(r1, 0x4002);
    a.li(r10, 0x4000'0100);
    a.ldcb(r2, 0x4004);
    a.li(r6, 1000); a.label("wait"); a.addi(r6, -1); a.nop(); a.nop(); a.bnei(r6, 0, "wait");
    a.ldcb(r3, 0x4004);
    a.sub(r2, r3); a.sw(r2, r10);
    a.label("rest"); a.halt();
    for (const std::uint64_t length : {64, 50'000}) {
        Chip c;
        c.load(a);
        c.vip.clock = [&] { return c.vip.instructions(); };
        c.vip.hold(false);
        while (!c.vip.stays_asleep())
            CHECK(c.vip.run(length).reason != StopReason::Fault);
        const std::uint32_t clocks = c.word(0x4000'0104);
        CHECK(clocks >= 7000 && clocks < 7020);
    }
}

// Whole turns can be of any length, as Venezia's can (venezia_long_turns): each core has a timer
// that it starts again and again beside its work, rings the ARM and hears it.
void vip_long_turns() {
    Asm a(0x0080'0000);
    a.jmp24(0x0080'0100);
    a.org(0x0080'0030 + 4 * 1); a.jmp24(0x0080'0280);
    a.org(0x0080'0030 + 4 * 4); a.jmp24(0x0080'0300);
    a.org(0x0080'0100);
    a.ldc(r7, c_id); a.srli(r7, 16);
    a.li(r10, 0x4000'1000); a.mov(r1, r7); a.slli(r1, 12); a.add3(r10, r10, r1);  // where it writes
    a.mov(r8, r7); a.slli(r8, 2); a.neg(r8, r8);  // its words of the mailbox
    a.li(r1, 0x3'0030); a.stcb(r1, 4);
    a.movi8(r1, ~2); a.stcb(r1, 3);
    a.movi8(r1, 0x12); a.stcb(r1, 2);
    a.movi8(r1, 1); a.stcb(r1, 0x4000); a.stcb(r1, 0x4002);
    a.movi16(r1, 1000); a.mul(r1, r7); a.ldc(r1, c_lo); a.add3i(r1, r1, 301); a.stcb(r1, 0x4007);  // core 1 rests longer
    a.movi8(r1, 1); a.stcb(r1, 0x4005);
    a.movi8(r6, 90); a.bnei(r7, 1, "set"); a.movi8(r6, 20);  // so many times
    a.label("set");
    a.movu16(r1, 0x101); a.stc(r1, c_psw);
    a.bnez(r7, "wait");
    a.movi8(r5, 100);
    a.label("round");
    a.mov(r1, r5); a.slli(r1, 3); a.sub(r1, r5); a.and3(r1, r1, 0xFF);
    a.label("work"); a.addi(r1, -1); a.bgei(r1, 0, "work");
    a.and3(r2, r5, 15); a.bnez(r2, "quiet");
    a.li(r2, 0xE310'6054); a.add3(r2, r2, r8); a.movi8(r1, 1); a.sw(r1, r2);
    a.label("quiet"); a.addi(r5, -1); a.bnez(r5, "round");
    a.label("wait"); a.halt(); a.bra("wait");
    a.org(0x0080'0280);  // the ARM rings
    a.li(r9, 0xE310'6154); a.add3(r9, r9, r8); a.lw(r11, r9); a.sw(r11, r9);
    a.ldcb(r9, 0x4004); a.sw(r9, r10); a.addi(r10, 4);
    a.reti();
    a.org(0x0080'0300);  // the timer
    a.movi8(r9, 0); a.stcb(r9, 1);
    a.ldcb(r9, 0x4004); a.sw(r9, r10); a.addi(r10, 4);
    a.addi(r6, -1); a.beqz(r6, "enough");
    a.movi8(r9, 1); a.stcb(r9, 0x4005);
    a.label("enough"); a.reti();

    struct Seen {
        Bytes memory;
        std::vector<std::uint64_t> rung;
        std::uint64_t instructions = 0, runs = 0;
    };
    const auto with = [&](std::uint64_t length) {
        Chip c;
        Seen seen;
        c.load(a);
        c.vip.clock = [&] { return c.vip.instructions(); };
        c.vip.on_interrupt = [&](unsigned, bool) {
            seen.rung.push_back(c.vip.instructions());
            c.vip.end_turn();
        };
        c.vip.hold(false);
        while (!c.vip.stays_asleep() && seen.runs < 100'000) {
            const RunResult r = c.vip.run(length);
            CHECK(r.cycles && r.cycles <= length && r.reason != StopReason::Fault && (r.reason == StopReason::Sleep || r.cycles % 64 == 0));
            seen.runs++;
            if (c.vip.read(0x50, 4)) {
                c.vip.write(0xD0, 4, 1);
                c.vip.write(0x154, 4, 1);  // on to core 1
            }
        }
        seen.memory.assign(c.memory->bytes().begin(), c.memory->bytes().begin() + 0x4000);
        seen.instructions = c.vip.instructions();
        return seen;
    };
    const Seen usual = with(64);
    CHECK(usual.instructions > 25'000 && usual.rung.size() == 12);
    for (const std::uint64_t length : {128, 7 * 64, 4096, 64'000'000}) {
        const Seen longer = with(length);
        CHECK(longer.memory == usual.memory && longer.rung == usual.rung && longer.instructions == usual.instructions);
        CHECK(longer.runs < usual.runs * 2 / 3);
    }
}

}  // namespace

void register_vip_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["mep_swapped_lanes"] = mep_swapped_lanes;
    tests["mep_own_vectors"] = mep_own_vectors;
    tests["mep_control_registers"] = mep_control_registers;
    tests["vip_cores"] = vip_cores;
    tests["vip_mailbox"] = vip_mailbox;
    tests["vip_dma_plain"] = vip_dma_plain;
    tests["vip_dma_columns"] = vip_dma_columns;
    tests["vip_dma_fill"] = vip_dma_fill;
    tests["vip_turned_view"] = vip_turned_view;
    tests["vip_timer_and_kept"] = vip_timer_and_kept;
    tests["vip_interrupt_levels"] = vip_interrupt_levels;
    tests["vip_timer_interrupt"] = vip_timer_interrupt;
    tests["vip_unit_slots"] = vip_unit_slots;
    tests["vip_long_turns"] = vip_long_turns;
    tests["vip_timer_clocks"] = vip_timer_clocks;
    tests["vip_rests"] = vip_rests;
}
