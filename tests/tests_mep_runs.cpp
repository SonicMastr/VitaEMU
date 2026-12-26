// The MeP interpreter goes through several instructions at a time. Programs made at random have to
// do the same whether they are run an instruction at a time or in long stretches.
#include <algorithm>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "core/bus.h"
#include "core/diagnostics.h"
#include "cpu/mep/mep.h"
#include "mep_asm.h"
#include "test_util.h"

using namespace vitaemu;
using namespace vitaemu::mepasm;

namespace {

constexpr std::uint32_t kVectors = 0x800000, kHandlers = 0x800400, kCode = 0x801000, kNumbers = 0x810000, kPort = 0xE0000000;

enum class Kind { Core, Bundles, SwappedLanes };

// Offset 0: reads give `value`, a write of n lowers interrupt line n. 4: reads give 1234. 8: a write
// sets `value`. 12: a write of n raises line n. 16: a write ends the run after n more instructions.
// 20: a read raises line 5. All as the core has them: one that swaps lanes finds the bus's 4 at 0.
struct Port : Device {
    MepCpu* cpu = nullptr;
    Addr swap = 0;
    std::uint64_t before = 0;  // instructions in the runs before this one
    std::uint32_t value = 0;
    std::uint64_t ends = ~0ull;  // where the run has to end at the latest
    std::vector<std::uint64_t> seen;  // of every access: after how many instructions, where and what
    const char* name() const override { return "port"; }
    void note(Addr offset, std::uint32_t v) { seen.insert(seen.end(), {before + cpu->ran(), offset, v}); }
    std::uint32_t read(Addr offset, unsigned) override {
        offset ^= swap;
        note(offset, 0);
        if (offset == 20) {
            cpu->set_irq(5, true);
            return 5;
        }
        return offset == 0 ? value : offset == 4 ? 0x1234 : throw UnmappedOffset("port", offset);
    }
    void write(Addr offset, unsigned, std::uint32_t v) override {
        offset ^= swap;
        note(offset, v);
        switch (offset) {
        case 0: cpu->set_irq(v & 7, false); break;
        case 8: value = v; break;
        case 12: cpu->set_irq(v & 7, true); break;
        case 16:
            ends = std::min(ends, before + cpu->ran() + 1 + v % 8);
            cpu->end_run_after(cpu->ran() + 1 + v % 8);
            break;
        default: throw UnmappedOffset("port", offset);
        }
    }
};

struct Core {
    Kind kind;
    Bus bus;
    Diagnostics diag;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x20000);
    std::shared_ptr<Port> port = std::make_shared<Port>();
    MepCpu cpu{bus, diag};
    std::uint64_t done = 0;

    explicit Core(Kind of) : kind(of) {
        bus.map_ram(kVectors, ram, 0, 0x20000, "memory");
        bus.map_ram(0, ram, 0, 0x20000, "memory again");
        bus.map_device(kPort, 0x100, port);
        bus.set_observer(&diag);
        port->cpu = &cpu;
        port->swap = kind == Kind::SwappedLanes ? 4 : 0;
        cpu.media_core = kind == Kind::Bundles;
        cpu.swapped_lanes = cpu.own_vectors = kind == Kind::SwappedLanes;
        cpu.stop_on_reserved_instruction = false;
        cpu.reset();
        cpu.ctrl[mepreg::cfg] = kind == Kind::SwappedLanes ? 0 : 0x08;
        for (const auto& [reg, v] : {std::pair{3u, 0u}, {4u, 0x07777777u}, {5u, 0x777Fu}, {6u, 0u}, {7u, 0u}, {0u, 0x600u}, {2u, 0xFFu}})
            if (kind != Kind::SwappedLanes || reg != 3)
                cpu.control_bus_write(reg, v);
        cpu.ctrl[mepreg::psw] = meppsw::iec | meppsw::hie | meppsw::swi_enable | (kind == Kind::Bundles ? meppsw::om : 0);
        cpu.set_pc(kCode);
    }
    Core(const Core&) = delete;

    void load(const Asm& a, std::uint32_t base) {
        const Bytes code = a.bytes();
        for (std::size_t i = 0; i < code.size(); i++)
            ram->bytes()[(base - kVectors + i) ^ (kind == Kind::SwappedLanes ? 6 : 0)] = code[i];
    }
    RunResult run(std::uint64_t count) {
        port->before = done;
        const RunResult r = cpu.run(count);
        done += r.cycles;
        return r;
    }
    RunResult step(std::uint64_t count) {
        RunResult r{0, StopReason::Budget};
        while (r.cycles < count && r.reason == StopReason::Budget) {
            const RunResult one = run(1);
            r.cycles += one.cycles;
            r.reason = one.reason;
        }
        return r;
    }
};

// Handlers that let the program go on: past an instruction that failed, and with the line lowered.
void load_handlers(Core& core) {
    Asm v(kVectors), h(kHandlers);
    std::map<std::uint32_t, std::uint32_t> at;
    for (std::uint32_t offset : {0x08u, 0x0Cu, 0x10u}) {
        at[offset] = h.here();
        h.ldc(r9, c_epc); h.addi(r9, core.kind == Kind::Bundles ? 8 : 2); h.stc(r9, c_epc); h.reti();
    }
    at[0x14] = h.here();
    h.movi8(r9, 0); h.stc(r9, c_exc); h.reti();
    for (std::uint32_t line = 0; line < 8; line++) {
        at[0x30 + 4 * line] = h.here();
        h.movi8(r9, static_cast<int>(line)); h.sw(r9, r11); h.reti();
    }
    for (std::uint32_t offset = 0; offset < 0xB0; offset += 4) {
        if (const auto it = at.find(offset); it != at.end()) {
            v.jmp24(it->second);
        } else {
            v.reti();
            v.nop();
        }
    }
    core.load(v, kVectors);
    core.load(h, kHandlers);
}

class Maker {
public:
    Maker(Kind kind, unsigned seed) : kind_(kind), random_(seed) {}

    Asm program(unsigned length) {
        Asm a(kCode);
        a_ = &a;
        const auto constant = [&](int n, std::uint32_t v) {
            put([&] { a.movh(n, v >> 16); });
            put([&] { a.or3(n, n, v & 0xFFFF); });
        };
        constant(r8, kNumbers);
        constant(r10, kCode);
        constant(r11, kPort);
        constant(r12, kNumbers + 0x400);
        constant(tp, kNumbers + 0x800);
        constant(sp, kNumbers + 0xC00);
        for (int n = r0; n <= r7; n++)
            constant(n, any(0xFFFFFFFF));
        for (place_ = 0; place_ < length; place_++) {
            a.label("i" + std::to_string(place_));
            one(length);
        }
        for (unsigned n = 0; n < 24; n++) {  // where branches past the end go
            a.label("i" + std::to_string(length + n));
            put([&] { a.nop(); });
        }
        put([&] { a.bra("i0"); });
        return a;
    }

private:
    std::uint32_t any(std::uint32_t most) { return static_cast<std::uint32_t>(random_()) % most; }
    int reg() { return static_cast<int>(any(8)); }

    // One instruction, which in a bundle has the vector unit's two slots beside it.
    void put(const std::function<void()>& instruction) {
        const std::uint32_t at = a_->here();
        instruction();
        if (kind_ != Kind::Bundles)
            return;
        const std::uint32_t second = any(2) ? 0 : slot(Ivc2::Slot::P1, 28);
        if (a_->here() - at == 2) {
            const std::uint32_t first = any(2) ? 0 : slot(Ivc2::Slot::P0Short, 20);
            a_->w(first >> 4);
            a_->w((first & 15) << 12 | second >> 16);
        } else {
            a_->w(second >> 16);
        }
        a_->w(second & 0xFFFF);
    }
    std::uint32_t slot(Ivc2::Slot which, unsigned bits) {
        const Ivc2 unit;
        const std::uint32_t registers[16] = {};
        std::uint32_t insn = 0;
        for (unsigned n = 0; n < 200; n++) {
            insn = static_cast<std::uint32_t>(random_()) & ((1u << bits) - 1);
            Ivc2::Writes writes;
            // What writes one of the core's registers may write one that the program relies on.
            if (unit.work_out(which, insn, registers, writes) && writes.gpr < 0)
                return insn;
        }
        return any(20) ? 0 : insn;
    }
    std::string near(unsigned length, int from, int to) {
        const int n = static_cast<int>(place_) + from + static_cast<int>(any(static_cast<std::uint32_t>(to - from + 1)));
        return "i" + std::to_string(std::clamp(n, 0, static_cast<int>(length) + 23));
    }

    void one(unsigned length) {
        Asm& a = *a_;
        const int n = reg(), m = reg(), l = reg(), disp = static_cast<int>(any(64)) * 4;
        const std::uint32_t kind = any(100);
        if (kind < 55) {
            put([&] {
                switch (any(28)) {
                case 0: a.mov(n, m); break;
                case 1: a.movi8(n, static_cast<int>(any(256))); break;
                case 2: a.movi16(n, static_cast<int>(any(65536))); break;
                case 3: a.addi(n, static_cast<int>(any(64))); break;
                case 4: a.add3(l, n, m); break;
                case 5: a.add3i(n, m, static_cast<int>(any(65536))); break;
                case 6: a.sub(n, m); break;
                case 7: a.neg(n, m); break;
                case 8: a.xor_(n, m); break;
                case 9: a.nor(n, m); break;
                case 10: a.and3(n, m, any(65536)); break;
                case 11: a.slt3(n, m); break;
                case 12: a.sltu3i5(n, static_cast<int>(any(32))); break;
                case 13: a.sra(n, m); break;
                case 14: a.slli(n, static_cast<int>(any(32))); break;
                case 15: a.sll3(n, static_cast<int>(any(32))); break;
                case 16: a.exth(n); break;
                case 17: a.sl2ad3(n, m); break;
                case 18: a.advck3(n, m); break;
                case 19: a.ssarb(static_cast<int>(any(4)), m); break;
                case 20: a.fsft(n, m); break;
                case 21: a.mul(n, m); break;
                case 22: a.mulru(n, m); break;
                case 23: a.madd(n, m); break;
                case 24: a.maddru(n, m); break;
                case 25: a.ldz(n, m); break;
                case 26: a.sadd(n, m); break;
                default: a.clip(n, static_cast<int>(any(32))); break;
                }
            });
        } else if (kind < 72) {
            put([&] {
                switch (any(14)) {
                case 0: a.sw16(n, disp, r8); break;
                case 1: a.sh16(n, disp + 2, r8); break;
                case 2: a.sb16(n, disp + static_cast<int>(any(4)), r8); break;
                case 3: a.lw16(n, disp, r8); break;
                case 4: a.lh16(n, disp + 2, r8); break;
                case 5: a.lbu16(n, disp + static_cast<int>(any(4)), r8); break;
                case 6: a.sw(n, r12); break;
                case 7: a.lw(n, r12); break;
                case 8: a.sw_tp(n, disp); break;
                case 9: a.lw_sp(n, disp); break;
                case 10: a.bsetm(r12, static_cast<int>(any(8))); break;
                case 11: a.tas(n, r12); break;
                case 12: a.casw3(l, n, r12); break;
                default: a.lw_abs(n, kNumbers + static_cast<std::uint32_t>(disp)); break;
                }
            });
        } else if (kind < 82) {
            const std::string to = any(5) ? near(length, 1, 6) : near(length, -8, 0);
            put([&] {
                switch (kind_ == Kind::Bundles ? 2 + any(5) : any(7)) {  // the first two reach no further than 16 bundles
                case 0: a.beqz(n, to); break;
                case 1: a.bnez(n, to); break;
                case 2: a.bra(to); break;
                case 3: a.bnei(n, static_cast<int>(any(16)), to); break;
                case 4: a.blti(n, static_cast<int>(any(16)), to); break;
                case 5: a.beq(n, m, to); break;
                default: a.bne(n, m, to); break;
                }
            });
        } else if (kind < 85) {
            const std::string end = near(length, 1, 6);
            put([&] { a.movi8(n, static_cast<int>(1 + any(9))); });
            put([&] { any(8) ? a.repeat(n, end) : a.erepeat(end); });
        } else if (kind < 88) {
            // Puts another instruction somewhere near: what is there is the first half of one or the second.
            const std::uint32_t where = a.here() - kCode + 2 * any(40);
            put([&] { a.movu16(r7, 0x6000 | any(8) << 8 | any(64) << 2); });
            put([&] { a.sh16(r7, static_cast<int>(where), r10); });
        } else if (kind < 93) {
            const std::uint32_t what = any(7);
            if (what > 3)
                put([&] { a.movi8(n, static_cast<int>(any(8))); });
            put([&] {
                switch (what) {
                case 0: a.lw(n, r11); break;
                case 1: a.lw16(n, 4, r11); break;
                case 2: a.sw16(n, 8, r11); break;
                case 3: a.lw16(n, 20, r11); break;
                case 4: a.sw16(n, 16, r11); break;
                default: a.sw16(n, 12, r11); break;
                }
            });
        } else if (kind < 99) {
            put([&] {
                static constexpr int kRead[] = {c_pc, c_lp, c_sar, c_rpb, c_rpe, c_rpc, c_hi, c_lo, c_psw, c_epc, c_exc};
                switch (any(9)) {
                case 0: a.ldc(n, kRead[any(static_cast<std::uint32_t>(std::size(kRead)))]); break;
                case 1: a.stc(n, any(2) ? c_sar : c_hi); break;
                case 2: any(3) ? a.ei() : a.di(); break;
                case 3: a.div(n, m); break;
                case 4: a.divu(n, m); break;
                case 5: a.swi(static_cast<int>(any(4))); break;
                case 6: a.ldcb(n, any(2) ? 0x400 : 0x404); break;
                case 7: any(4) ? a.nop() : a.brk(); break;
                default: a.w(0x7063); break;  // reserved
                }
            });
        } else {
            const std::uint32_t end = 5 + any(60);
            for (const auto& [to, v] : {std::pair{0x403u, 0u}, {0x405u, 0u}, {0x401u, end}, {0x400u, 1u}, {0x404u, 0u}, {0x402u, 1u}}) {
                put([&, v = v] { a.movi8(n, static_cast<int>(v)); });
                put([&, to = to] { a.stcb(n, static_cast<int>(to)); });
            }
        }
    }

    Kind kind_;
    std::mt19937 random_;
    Asm* a_ = nullptr;
    unsigned place_ = 0;
};

void same(const Core& a, const Core& b) {
    CHECK(a.done == b.done && a.cpu.instructions() == b.cpu.instructions() && a.cpu.pc() == b.cpu.pc());
    CHECK(std::equal(std::begin(a.cpu.gpr), std::end(a.cpu.gpr), std::begin(b.cpu.gpr)));
    CHECK(std::equal(std::begin(a.cpu.ctrl), std::end(a.cpu.ctrl), std::begin(b.cpu.ctrl)));
    CHECK(std::equal(std::begin(a.cpu.vector.reg), std::end(a.cpu.vector.reg), std::begin(b.cpu.vector.reg)));
    CHECK(std::equal(std::begin(a.cpu.vector.control), std::end(a.cpu.vector.control), std::begin(b.cpu.vector.control)));
    CHECK(a.port->seen == b.port->seen);
    CHECK(std::ranges::equal(a.ram->bytes(), b.ram->bytes()));
    CHECK(a.diag.stopped() == b.diag.stopped());
    if (a.diag.stopped()) {
        const StopReport &x = a.diag.report(), &y = b.diag.report();
        CHECK(x.kind == y.kind && x.pc == y.pc && x.detail == y.detail);
        CHECK(std::ranges::equal(x.recent, y.recent, [](const MmioRecord& p, const MmioRecord& q) { return p.pc == q.pc && p.addr == q.addr && p.value == q.value; }));
    }
}

void alike(Kind kind) {
    std::uint64_t instructions = 0;
    for (unsigned seed = 0; seed < 150; seed++) {
        Core together(kind), apart(kind);
        const Asm program = Maker(kind, seed).program(120);
        for (Core* core : {&together, &apart}) {
            load_handlers(*core);
            core->load(program, kCode);
        }
        std::mt19937 random(seed);
        while (together.done < 4000) {
            const std::uint64_t count = 1 + random() % 200;
            together.port->ends = ~0ull;
            const RunResult a = together.run(count);
            CHECK(together.done <= together.port->ends);
            // One that a device ended is not at the end of its count; one that stopped did so by itself.
            const RunResult b = apart.step(a.reason == StopReason::Budget ? a.cycles : count);
            CHECK(a.cycles == b.cycles && a.reason == b.reason);
            same(together, apart);
            if (a.reason != StopReason::Budget)
                break;
        }
        instructions += together.done;
    }
    CHECK(instructions > 500'000);  // of 600,000: few of them stop early
}

void mep_runs_core() { alike(Kind::Core); }
void mep_runs_bundles() { alike(Kind::Bundles); }
void mep_runs_swapped_lanes() { alike(Kind::SwappedLanes); }

// A program at the very beginning of memory, entered at every instruction of it.
void mep_runs_from_zero() {
    for (Kind kind : {Kind::Core, Kind::SwappedLanes}) {
        Core core(kind);
        Asm a(kVectors);
        a.addi(r1, 1); a.addi(r2, 1); a.addi(r3, 1); a.label("on"); a.addi(r4, 1); a.bra("on");
        core.load(a, kVectors);
        for (unsigned round = 1; round <= 3; round++)
            for (std::uint32_t at = 0; at < 8; at += 2) {
                core.cpu.set_pc(at);
                CHECK(core.run(1).cycles == 1 && core.cpu.pc() == at + 2);
                CHECK(core.cpu.gpr[1 + at / 2] == round);
            }
    }
}

}  // namespace

void register_mep_run_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["mep_runs_core"] = mep_runs_core;
    tests["mep_runs_bundles"] = mep_runs_bundles;
    tests["mep_runs_swapped_lanes"] = mep_runs_swapped_lanes;
    tests["mep_runs_from_zero"] = mep_runs_from_zero;
}
