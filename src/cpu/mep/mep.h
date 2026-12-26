// Toshiba MeP core, as used for the Vita's security processor (Cmep): an interpreter.
// What is implemented, and where each rule comes from: docs/hardware/mep.md.
#pragma once

#include <bit>
#include <cstring>
#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

#include "core/bus.h"
#include "core/cpu.h"
#include "core/diagnostics.h"
#include "cpu/mep/bin_writer.h"
#include "cpu/mep/bit_reader.h"
#include "cpu/mep/ivc2.h"
#include "cpu/mep/mep_control_bus.h"

namespace vitaemu {

class MepCpu;

// What an instruction can change beside general registers: see mep_insn.inc.
enum class MepTouches : std::uint8_t { Registers, Memory, Anything };

// One row of the instruction table (mep_insn.inc). The first halfword of an
// instruction is the low 16 bits of mask and match, the second the high 16.
struct MepInsn {
    std::uint32_t mask;
    std::uint32_t match;
    std::uint8_t length;  // bytes: 2 or 4
    MepTouches touches;
    const char* name;
    void (*exec)(MepCpu& cpu, std::uint32_t op, std::uint32_t ext);
};
std::span<const MepInsn> mep_table();
// True for a first halfword whose instruction is only known once the second is read.
bool mep_needs_second_word(std::uint16_t first);
// nullptr: a reserved instruction.
const MepInsn* mep_decode(std::uint16_t first, std::uint16_t second);
// The row of mep_table() for a first halfword, -1 for a reserved instruction, -2 when
// the second halfword is needed.
int mep_first_word_index(std::uint16_t first);
const std::int16_t* mep_first_word_rows();  // the same for all 65536 of them

// Control register numbers.
namespace mepreg {
inline constexpr unsigned pc = 0, lp = 1, sar = 2, rpb = 4, rpe = 5, rpc = 6, hi = 7, lo = 8, mb0 = 12, me0 = 13,
                          mb1 = 14, me1 = 15, psw = 16, id = 17, tmp = 18, epc = 19, exc = 20, cfg = 21, npc = 23,
                          dbg = 24, depc = 25, opt = 26, rcfg = 27, ccfg = 28;
}
// $psw bits.
namespace meppsw {
inline constexpr std::uint32_t iec = 1u << 0, iep = 1u << 1, umc = 1u << 2, ump = 1u << 3, swi_enable = 0xF0,
                               hie = 1u << 8, nmi = 1u << 9, halt = 1u << 11,
                               om = 1u << 12;  // the core runs bundles of 64 bits
}

class MepCpu : public Cpu {
public:
    MepCpu(Bus& bus, Diagnostics& diagnostics);

    std::uint32_t gpr[16] = {};   // 13 tp, 14 gp, 15 sp
    std::uint32_t ctrl[32] = {};  // raw values, numbered as in mepreg; [0] is not used (see pc())

    RunResult run(std::uint64_t max_cycles) override;
    // From a device, inside `run`: it returns after this instruction, as if its budget were spent.
    void end_run() { budget_ = 0; }
    // The same, after `count` instructions of the run, of which this one is number ran() + 1.
    void end_run_after(std::uint64_t count) { budget_ = std::min(budget_, count); }
    std::uint64_t ran() const { return instructions_ - began_; }
    void set_irq(unsigned line, bool level) override;
    void reset() override;
    std::uint32_t pc() const override { return pc_; }
    void set_pc(std::uint32_t pc) { pc_ = pc & ~1u; }
    std::uint64_t instructions() const { return instructions_; }

    // As ldc and stc see the registers: read-only registers and bits stay as they are.
    std::uint32_t read_ctrl(unsigned number) const;
    void write_ctrl(unsigned number, std::uint32_t value);

    std::uint32_t control_bus_read(std::uint32_t reg);                 // ldcb
    void control_bus_write(std::uint32_t reg, std::uint32_t value);   // stcb

    void set_clock_hz(std::uint64_t hz) { clock_hz_ = hz; }  // one cycle is one instruction
    std::uint64_t clock_hz() const { return clock_hz_; }
    bool sleeping() const { return sleeping_; }
    bool stays_asleep() const { return sleeping_ && cbus_.request() < 0; }  // nothing asks for the sleep to end
    // Could a device end a sleep as things stand: some channel is enabled in the
    // interrupt controller. (A request ends a sleep whether or not $psw lets the
    // interrupt be taken.)
    bool can_wake() const;

    // No program in the Cmep's boot is expected to execute a reserved instruction on
    // purpose, so by default one stops the run after the exception has been entered.
    bool stop_on_reserved_instruction = true;

    // One of Venezia's cores: it has caches, which hide nothing here, and register 1 of the
    // interrupt controller, where what an edge left behind is cleared. It also has the
    // vector unit, with its instructions, and the mode in which it runs bundles.
    bool media_core = false;
    Ivc2 vector;
    BitReader bits;
    BinWriter bins;

    // One of the VIP's cores, which count bytes from the other end on a bus of 64 bits: what
    // they have at a, of 1, 2 or 4 bytes, the bus has at a ^ (8 - size).
    bool swapped_lanes = false;
    // Their vectors are at 0, and at 00200000 with bit 4 of $cfg; every interrupt has its own.
    bool own_vectors = false;
    // Registers of the control bus that a chip has beside the interrupt controller's and
    // timer 0: it is asked for 1 and 3, and for all from 800. false: there is none.
    struct ControlRegisters {
        virtual ~ControlRegisters() = default;
        virtual bool read(std::uint32_t reg, std::uint32_t& value) = 0;
        virtual bool write(std::uint32_t reg, std::uint32_t value) = 0;
    };
    ControlRegisters* control_registers = nullptr;

private:
    friend struct MepOps;

    std::uint32_t load(std::uint32_t addr, unsigned size);
    void store(std::uint32_t addr, unsigned size, std::uint32_t value);
    std::uint32_t load_slowly(Addr at, unsigned size);
    void store_slowly(Addr at, unsigned size, std::uint32_t value);
    bool at_hand(const Bus::Window& window, Addr at, unsigned size) const { return window.has(at, size) && mappings_ == bus_.mappings(); }
    void look_at(Bus::Window& window, Addr at);
    std::uint8_t* memory(Addr at, unsigned size);  // at hand, or nullptr
    void fault(BusFault f);
    Addr lane(std::uint32_t addr, unsigned size) const { return swapped_lanes ? addr ^ (8 - size) : addr; }
    bool of_the_chip(std::uint32_t reg) const { return control_registers && (reg == 1 || reg == 3 || reg >= 0x800); }
    bool bundles() const { return ctrl[mepreg::psw] & meppsw::om; }
    void branch(std::uint32_t target) { next_pc_ = target & (bundles() ? ~7u : ~1u); branched_ = true; }
    // A jump whose target carries in bit 0 whether the mode changes.
    void branch_or_change_mode(std::uint32_t target);
    void call_in_other_mode(std::uint32_t target);
    bool fetch(std::uint32_t addr, unsigned size, std::uint32_t& value);
    bool run_instruction();
    struct Run;
    const Run* run_here();
    bool run_some(std::uint64_t most, std::uint32_t& at, std::uint64_t& before);
    bool interrupted() const;  // take_pending_interrupt has something to take
    // At every access to memory or the control bus: where the core is, for whoever sees it.
    void show_pc() { bus_.set_pc(pc_); diag_.set_pc(pc_); }
    void vector_instruction(std::uint32_t op, std::uint32_t ext);

    std::uint32_t vector_base() const;
    void enter_exception(std::uint32_t return_pc, std::uint32_t cause, std::uint32_t vector_offset);
    void reserved_instruction(std::uint32_t first, int second = -1);
    void zero_divide();
    void return_from_exception();
    bool take_pending_interrupt();

    Bus& bus_;
    Diagnostics& diag_;
    // One instruction as it was decoded, or the core's part of a bundle.
    struct Step {
        void (*exec)(MepCpu& cpu, std::uint32_t op, std::uint32_t ext) = nullptr;
        std::uint16_t op = 0, ext = 0;
        std::uint8_t offset = 0, length = 0;  // from where the run begins
        MepTouches touches = MepTouches::Registers;
        bool vector = false;                  // the vector unit has a part too
    };
    struct VectorPart {
        Ivc2::Slot slot = Ivc2::Slot::P0Short;  // of `first`
        std::uint32_t first = 0, second = 0;    // 0: it has nothing to do
    };
    static bool decode(std::uint64_t bundle, Step& step, VectorPart& part);
    void run_bundle(const Step& step, const VectorPart& part);
    // Those that follow each other in memory: found by the first one's address, and good while the
    // memory still has the same bytes. All but the last touch no more than memory (MepTouches), so
    // what run() looks at between instructions stays as it is, unless one of them says otherwise
    // (elsewhere_, branched_).
    struct Run {
        static constexpr unsigned kMost = 16, kGroups = 8;
        static constexpr std::uint32_t kNone = 3;
        std::uint32_t at = kNone;         // bit 0: of bundles, which lie at multiples of 8
        std::uint8_t count = 0, groups = 0, length = 0;
        std::uint64_t code[kGroups];      // from at & ~7 on
        Step steps[kMost];
        VectorPart parts[kGroups];        // of bundles
    };
    static constexpr unsigned kRunBits = 11;
    std::vector<Run> runs_;               // none before the first
    const std::uint8_t* run_code_ = nullptr;  // of the run that is going on, in the host's memory
    std::size_t run_bytes_ = 0;
    bool elsewhere_ = false;  // something else than plain memory was reached, or the code of this run changed
    Bus::Window code_, data_[2];  // where the last instruction came from, and what was last loaded or stored
    std::size_t mappings_ = 0;    // the bus's when that was asked
    MepControlBus cbus_;
    std::uint32_t pc_ = 0;       // the instruction being executed
    std::uint32_t next_pc_ = 0;  // where execution goes after it
    bool branched_ = false;
    bool faulted_ = false;
    bool sleeping_ = false;
    // Set by the instruction at $rpe when the loop continues: the next instruction is
    // the last of the block, then execution returns to $rpb. No interrupt is taken in
    // between. Nothing else about a repeat loop is kept outside the three registers.
    bool repeat_tail_ = false;
    std::uint64_t instructions_ = 0;
    std::uint64_t began_ = 0;   // instructions_ as the run began
    std::uint64_t budget_ = 0;  // of the run that is going on
    std::uint64_t clock_hz_ = 56'000'000;
};

inline std::uint8_t* MepCpu::memory(Addr at, unsigned size) {
    if (mappings_ == bus_.mappings())
        for (const Bus::Window& window : data_)
            if (window.has(at, size))
                return window.bytes + (at - window.base);
    return nullptr;
}

// The lowest bits of an address that is not a multiple of the size do not count.
inline std::uint32_t MepCpu::load(std::uint32_t addr, unsigned size) {
    const Addr at = lane(addr & ~(size - 1), size);
    show_pc();
    const std::uint8_t* const from = memory(at, size);
    if (!from) [[unlikely]]
        return load_slowly(at, size);
    std::uint32_t value = 0;
    size == 4 ? std::memcpy(&value, from, 4) : size == 2 ? std::memcpy(&value, from, 2) : std::memcpy(&value, from, 1);
    return value;
}

inline void MepCpu::store(std::uint32_t addr, unsigned size, std::uint32_t value) {
    if (faulted_) [[unlikely]]
        return;  // the load half of a read-modify-write already failed
    const Addr at = lane(addr & ~(size - 1), size);
    show_pc();
    std::uint8_t* const to = memory(at, size);
    if (!to) [[unlikely]]
        return store_slowly(at, size, value);
    size == 4 ? std::memcpy(to, &value, 4) : size == 2 ? std::memcpy(to, &value, 2) : std::memcpy(to, &value, 1);
    if (reinterpret_cast<std::uintptr_t>(to) - reinterpret_cast<std::uintptr_t>(run_code_) < run_bytes_) [[unlikely]]
        elsewhere_ = true;
}

}  // namespace vitaemu
