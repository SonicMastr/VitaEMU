#include "cpu/mep/mep.h"

#include <bit>
#include <cstdio>
#include <cstring>
#include <string>

namespace vitaemu {
namespace {

std::string hex(std::uint32_t value, int digits) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%0*x", digits, value);
    return buf;
}

}  // namespace

MepCpu::MepCpu(Bus& bus, Diagnostics& diagnostics) : bus_(bus), diag_(diagnostics) { reset(); }

void MepCpu::reset() {
    std::memset(gpr, 0, sizeof gpr);
    std::memset(ctrl, 0, sizeof ctrl);
    // Stand-in: the state the first loader's ROM starts in is not known. Bit 4 set
    // selects the vectors at the uncached address; every program clears it early.
    ctrl[mepreg::cfg] = 0x10;
    pc_ = next_pc_ = 0;
    branched_ = faulted_ = sleeping_ = repeat_tail_ = false;
    vector.reset();
    cbus_.reset();
}

void MepCpu::set_irq(unsigned line, bool level) { cbus_.set_line(line, level); }

std::uint32_t MepCpu::read_ctrl(unsigned number) const {
    number &= 31;
    if (number == mepreg::pc)
        return pc_ + 2;  // the address after the (two-byte) ldc
    return ctrl[number];
}

void MepCpu::write_ctrl(unsigned number, std::uint32_t value) {
    number &= 31;
    std::uint32_t mask = 0xFFFFFFFF;
    switch (number) {
    case mepreg::pc:
    case mepreg::id:
    case mepreg::opt:
    case mepreg::rcfg:
    case mepreg::ccfg:
        mask = 0;
        break;
    case mepreg::lp:
    case mepreg::epc:
    case mepreg::npc:
        mask = media_core ? 0xFFFFFFFF : 0xFFFFFFFE;  // bit 0: the mode to return to
        break;
    case mepreg::rpb:
        mask = 0xFFFFFFFE;
        break;
    case mepreg::sar:
        mask = 0x3F;
        break;
    case mepreg::mb0:
    case mepreg::me0:
    case mepreg::mb1:
    case mepreg::me1:
        mask = 0xFFFF;
        break;
    case mepreg::psw:
        mask = 0x3FF;
        break;
    case mepreg::exc:
        mask = 0x30F0;
        break;
    case mepreg::cfg:
        mask = 0x00C00018;  // the cache bits (0, 1) exist only with a cache, which $ccfg denies
        break;
    case mepreg::dbg:
        mask = (value & 0x400) ? 0x180 : 0x580;
        break;
    default:
        break;
    }
    ctrl[number] = (ctrl[number] & ~mask) | (value & mask);
}

void MepCpu::fault(BusFault f) {
    if (faulted_)
        return;
    faulted_ = true;
    f.addr = lane(f.addr, f.size);  // as the core named it
    const char* what = f.access == Access::Read ? "read" : f.access == Access::Write ? "write" : "fetch";
    diag_.stop("unmapped access", pc_,
               std::string(what) + " of " + std::to_string(f.size) + " bytes at " + hex(f.addr, 8) + " (" +
                   bus_.region_name(f.addr) + ")");
}

void MepCpu::look_at(Bus::Window& window, Addr at) {
    if (mappings_ != bus_.mappings())
        code_ = data_[0] = data_[1] = {};
    mappings_ = bus_.mappings();
    window = bus_.window(at);
}

std::uint32_t MepCpu::load_slowly(Addr at, unsigned size) {
    std::uint32_t value = 0;
    BusFault f;
    if (!bus_.read(at, size, value, &f)) {
        fault(f);
        value = 0;
    }
    data_[1] = data_[0];
    look_at(data_[0], at);
    elsewhere_ = elsewhere_ || !data_[0].bytes;
    return value;
}

void MepCpu::store_slowly(Addr at, unsigned size, std::uint32_t value) {
    BusFault f;
    if (!bus_.write(at, size, value, &f))
        fault(f);
    data_[1] = data_[0];
    look_at(data_[0], at);
    elsewhere_ = true;
}

std::uint32_t MepCpu::control_bus_read(std::uint32_t reg) {
    std::uint32_t value = 0;
    show_pc();
    if (of_the_chip(reg) ? !control_registers->read(reg, value) : !cbus_.read(reg, value) && !(media_core && reg == 1)) {
        if (!faulted_) {
            faulted_ = true;
            diag_.stop("unmapped access", pc_, "read of control bus register " + hex(reg, 4) + ", which is not modelled");
        }
        return 0;
    }
    // The timer's registers, while it counts, report on something that will happen.
    const bool pending = reg >= 0x400 && reg <= 0x405 && cbus_.timer_enabled();
    diag_.on_control_bus(pc_, reg, false, value, pending);
    return value;
}

void MepCpu::control_bus_write(std::uint32_t reg, std::uint32_t value) {
    show_pc();
    if (of_the_chip(reg) ? !control_registers->write(reg, value) : !cbus_.write(reg, value) && !(media_core && reg == 1)) {
        if (!faulted_) {
            faulted_ = true;
            diag_.stop("unmapped access", pc_,
                       "write to control bus register " + hex(reg, 4) + ", which is not modelled, or of a value it does not model");
        }
        return;
    }
    diag_.on_control_bus(pc_, reg, true, value);
}

bool MepCpu::can_wake() const { return cbus_.enabled() != 0; }

std::uint32_t MepCpu::vector_base() const {
    if (own_vectors)
        return ctrl[mepreg::cfg] & 0x10 ? 0x0020'0000u : 0;
    return (ctrl[mepreg::cfg] & 0x0040'0010) == 0x10 ? 0x00040000u : 0x00800000u;
}

void MepCpu::branch_or_change_mode(std::uint32_t target) {
    if (media_core && (target & 1))
        ctrl[mepreg::psw] ^= meppsw::om;
    branch(target);
}

void MepCpu::call_in_other_mode(std::uint32_t target) {
    ctrl[mepreg::lp] = next_pc_ | 1;
    ctrl[mepreg::psw] ^= meppsw::om;
    branch(target);
}

void MepCpu::enter_exception(std::uint32_t return_pc, std::uint32_t cause, std::uint32_t vector_offset) {
    ctrl[mepreg::epc] = (return_pc & ~1u) | (bundles() ? 1u : 0u);
    ctrl[mepreg::exc] = (ctrl[mepreg::exc] & ~0xFu) | cause;
    std::uint32_t psw = ctrl[mepreg::psw];
    // The current interrupt-enable and user-mode bits move to their "previous" places
    // and are cleared.
    psw &= ~(meppsw::iep | meppsw::ump);
    psw |= (psw & meppsw::iec) << 1 | (psw & meppsw::umc) << 1;
    psw &= ~(meppsw::iec | meppsw::umc | meppsw::om);
    ctrl[mepreg::psw] = psw;
    branch(vector_base() + vector_offset);
}

void MepCpu::reserved_instruction(std::uint32_t first, int second) {
    const std::uint32_t at = pc_;
    enter_exception(at, 2, 0x08);
    std::string words = hex(first & 0xFFFF, 4);
    if (second >= 0)
        words += " " + hex(static_cast<std::uint32_t>(second) & 0xFFFF, 4);
    if (diag_.masked(at, second >= 0 ? 4 : 2))
        words = "<masked>";  // fetched from a range whose contents are never shown
    diag_.event(Channel::Event, "reserved instruction " + words + " at " + hex(at, 8));
    if (stop_on_reserved_instruction)
        diag_.stop("unknown instruction", at, words + " is not an instruction this core has");
}

void MepCpu::zero_divide() {
    diag_.event(Channel::Event, "division by zero at " + hex(pc_, 8));
    enter_exception(pc_, 3, 0x0C);
}

void MepCpu::return_from_exception() {
    std::uint32_t& psw = ctrl[mepreg::psw];
    if (psw & meppsw::nmi) {
        branch_or_change_mode(ctrl[mepreg::npc]);
        psw &= ~meppsw::nmi;
        return;
    }
    branch_or_change_mode(ctrl[mepreg::epc]);
    psw &= ~(meppsw::iec | meppsw::umc);
    psw |= (psw & meppsw::iep) >> 1 | (psw & meppsw::ump) >> 1;
}

inline bool MepCpu::interrupted() const {
    const std::uint32_t psw = ctrl[mepreg::psw];
    return (psw & meppsw::iec) && (cbus_.request() >= 0 || (psw & ctrl[mepreg::exc] & meppsw::swi_enable));
}

// Called between instructions, with pc_ at the next one to execute.
bool MepCpu::take_pending_interrupt() {
    const std::uint32_t psw = ctrl[mepreg::psw];
    if ((psw & meppsw::nmi) || !(psw & meppsw::iec))
        return false;
    if (psw & ctrl[mepreg::exc] & meppsw::swi_enable) {
        enter_exception(pc_, 5, 0x14);
        pc_ = next_pc_;
        return true;
    }
    const int channel = cbus_.request();
    if (channel >= 0 && (psw & meppsw::hie)) {
        cbus_.accept(static_cast<unsigned>(channel));
        const std::uint32_t per_channel = (own_vectors || (ctrl[mepreg::cfg] & 0x08)) ? 4u * static_cast<unsigned>(channel) : 0;
        enter_exception(pc_, 0, 0x30 + per_channel);
        pc_ = next_pc_;
        return true;
    }
    return false;
}

bool MepCpu::fetch(std::uint32_t addr, unsigned size, std::uint32_t& value) {
    const Addr at = lane(addr, size);
    BusFault f;
    show_pc();
    if (bus_.read(at, size, value, &f)) {
        look_at(code_, at);
        return true;
    }
    f.access = Access::Execute;
    fault(f);
    return false;
}

// One that belongs to no run: it is not in memory, or it is reserved.
bool MepCpu::run_instruction() {
    std::uint32_t op = 0, ext = 0;
    if (bundles()) {
        std::uint32_t upper = 0;
        if (!fetch(pc_, 4, op) || !fetch(pc_ + 4, 4, upper))
            return false;
        next_pc_ = pc_ + 8;
        Step step;
        VectorPart part;
        if (decode(std::uint64_t{upper} << 32 | op, step, part))
            run_bundle(step, part);
        else
            reserved_instruction(op & 0xFFFF, static_cast<int>(op >> 16));
        return true;
    }
    if (!fetch(pc_, 2, op))
        return false;
    const bool second = mep_needs_second_word(static_cast<std::uint16_t>(op));
    const MepInsn* insn = second ? nullptr : mep_decode(static_cast<std::uint16_t>(op), 0);
    const bool two_words = second || (insn && insn->length == 4);
    if (two_words && !fetch(pc_ + 2, 2, ext))
        return false;
    if (second)
        insn = mep_decode(static_cast<std::uint16_t>(op), static_cast<std::uint16_t>(ext));
    next_pc_ = pc_ + (two_words ? 4 : 2);
    if (insn)
        insn->exec(*this, op, ext);
    else
        reserved_instruction(op, two_words ? static_cast<int>(ext) : -1);
    return true;
}

// Four halfwords. The second slot of the vector unit is the last 28 bits. Before it is
// the first slot, which takes three shapes: beside an instruction of 16 bits it has 20
// bits left; an instruction of 32 bits leaves it none; and a first halfword of the vector
// unit's own form, 1111 .... .... 0111, gives it the eight bits in the middle as well.
// False: reserved, as far as the core's part goes.
bool MepCpu::decode(std::uint64_t code, Step& step, VectorPart& part) {
    const std::uint32_t op = code & 0xFFFF, ext = code >> 16 & 0xFFFF, third = code >> 32 & 0xFFFF, fourth = static_cast<std::uint32_t>(code >> 48);
    const std::uint32_t short_slot = ext << 4 | third >> 12;
    step = {};
    part = {};
    step.exec = [](MepCpu&, std::uint32_t, std::uint32_t) {};  // the core may have none
    step.op = static_cast<std::uint16_t>(op);
    step.ext = static_cast<std::uint16_t>(ext);
    step.length = 8;
    part.second = (third & 0xFFF) << 16 | fourth;
    if ((op & 0xF00F) == 0xF007) {
        part.slot = Ivc2::Slot::P0;
        part.first = (op >> 4 & 0xFF) << 20 | short_slot;
    } else {
        const bool two_words = op >> 14 == 3;
        const MepInsn* const insn = mep_decode(step.op, two_words ? step.ext : std::uint16_t{0});
        if (!insn || insn->length != (two_words ? 4 : 2) || (two_words && third >> 12))
            return false;
        part.first = two_words ? 0 : short_slot;
        step.exec = insn->exec;
        step.touches = insn->touches;
    }
    step.vector = part.first || part.second;
    if (step.vector && step.touches == MepTouches::Registers)
        step.touches = MepTouches::Memory;  // it may be reserved
    return true;
}

inline void MepCpu::run_bundle(const Step& step, const VectorPart& part) {
    Ivc2::Writes first, second;
    if (part.first && !vector.work_out(part.slot, part.first, gpr, first))
        return reserved_instruction(step.op, step.ext);
    if (part.second && !vector.work_out(Ivc2::Slot::P1, part.second, gpr, second))
        return reserved_instruction((part.first & 0xF) << 12 | part.second >> 16, static_cast<int>(part.second & 0xFFFF));
    // Every part has read the registers by now, but for the core's instruction, which is
    // why it comes before the results of the others.
    step.exec(*this, step.op, step.ext);
    if (part.first)
        vector.commit(first, gpr);
    if (part.second)
        vector.commit(second, gpr);
}

// The run that begins where the core is, or none: its bytes are not at hand, or the first is no instruction.
const MepCpu::Run* MepCpu::run_here() {
    const Addr first = pc_ & ~7u;
    if (!at_hand(code_, first, 8))
        return nullptr;
    if (runs_.empty())
        runs_.resize(std::size_t{1} << kRunBits);
    const bool in_bundles = bundles();
    const std::uint32_t name = pc_ | (in_bundles ? 1 : 0);
    Run& run = runs_[(pc_ >> 1 ^ pc_ >> (1 + kRunBits)) & ((1u << kRunBits) - 1)];
    const std::uint8_t* const bytes = code_.bytes + (first - code_.base);
    const std::uint64_t there = code_.size - (first - code_.base);
    const auto group = [&](unsigned n) {
        std::uint64_t v;
        std::memcpy(&v, bytes + 8 * n, 8);
        return v;
    };
    if (run.at == name && 8u * run.groups <= there) {
        std::uint64_t unlike = 0;
        for (unsigned n = 0; n < run.groups; n++)
            unlike |= group(n) ^ run.code[n];
        if (!unlike) {
            run_code_ = bytes;
            run_bytes_ = 8u * run.groups;
            return &run;
        }
    }
    run.count = 0;
    const unsigned most = static_cast<unsigned>(std::min<std::uint64_t>(8 * Run::kGroups, there & ~7ull)), start = pc_ - first;
    const auto halfword = [&](unsigned offset) {
        std::uint16_t v;
        std::memcpy(&v, bytes + lane(offset, 2), 2);
        return v;
    };
    unsigned offset = start;
    while (run.count < Run::kMost && offset + (in_bundles ? 8 : 4) <= most) {
        Step& step = run.steps[run.count];
        if (in_bundles) {
            if (!decode(swapped_lanes ? std::rotl(group(offset / 8), 32) : group(offset / 8), step, run.parts[run.count]))
                break;
        } else {
            const std::uint16_t op = halfword(offset), ext = halfword(offset + 2);
            const MepInsn* const insn = mep_decode(op, ext);
            if (!insn)
                break;
            step = {insn->exec, op, insn->length == 4 ? ext : std::uint16_t{0}, 0, insn->length, insn->touches};
        }
        step.offset = static_cast<std::uint8_t>(offset - start);
        offset += step.length;
        run.count++;
        if (step.touches == MepTouches::Anything)
            break;
    }
    run.at = run.count ? name : Run::kNone;
    run.length = static_cast<std::uint8_t>(offset - start);
    run.groups = static_cast<std::uint8_t>((offset + 7) / 8);
    for (unsigned n = 0; n < run.groups; n++)
        run.code[n] = group(n);
    run_code_ = bytes;
    run_bytes_ = 8u * run.groups;
    return run.count ? &run : nullptr;
}

// One instruction or more, at most `most`. Those before the last are over and done with, as many
// as `before` says; of the last, which was at `at`, run() has yet to do what comes after it.
bool MepCpu::run_some(std::uint64_t most, std::uint32_t& at, std::uint64_t& before) {
    const Run* const run = run_here();
    if (!run)
        return run_instruction();
    unsigned count = static_cast<unsigned>(std::min<std::uint64_t>(most, run->count));
    // The instruction at the end of a repeat block is a last one too.
    const std::uint32_t start = pc_;
    if (const std::uint32_t end = (ctrl[mepreg::rpe] & ~1u) - start; end < run->length)
        for (unsigned n = 0; n + 1 < count; n++)
            if (run->steps[n].offset == end)
                count = n + 1;
    const std::uint64_t began = instructions_;
    elsewhere_ = false;
    for (unsigned n = 0;; n++) {
        const Step& step = run->steps[n];
        const bool last = n + 1 == count;
        if (step.touches == MepTouches::Registers && !last) {
            step.exec(*this, step.op, step.ext);
            continue;
        }
        pc_ = start + step.offset;
        next_pc_ = pc_ + step.length;
        instructions_ = began + n;
        if (step.vector)
            run_bundle(step, run->parts[n]);
        else
            step.exec(*this, step.op, step.ext);
        if (last || branched_ || elsewhere_ || faulted_) {
            at = pc_;
            before = n;
            return true;
        }
    }
}

void MepCpu::vector_instruction(std::uint32_t op, std::uint32_t ext) {
    Ivc2::Slot slot = Ivc2::Slot::P1;
    Ivc2::Writes writes;
    std::uint32_t insn = 0;
    if (!media_core || !Ivc2::from_core_form(op, ext, slot, insn) || !vector.work_out(slot, insn, gpr, writes)) {
        reserved_instruction(op, static_cast<int>(ext));
        return;
    }
    vector.commit(writes, gpr);
}

RunResult MepCpu::run(std::uint64_t max_cycles) {
    std::uint64_t done = 0;
    StopReason reason = StopReason::Budget;
    budget_ = max_cycles;
    began_ = instructions_;
    for (;;) {
        if (faulted_ || sleeping_ || diag_.stopped()) [[unlikely]] {
            if (faulted_ || diag_.stopped()) {
                reason = StopReason::Fault;
                break;
            }
            // A request from the interrupt controller ends the sleep, whether or not
            // $psw then lets the interrupt be taken.
            if (cbus_.request() < 0) {
                reason = StopReason::Sleep;
                break;
            }
            sleeping_ = false;
            ctrl[mepreg::psw] &= ~meppsw::halt;
        }
        if (done >= budget_)
            break;
        if (!repeat_tail_ && interrupted())
            take_pending_interrupt();

        std::uint32_t at = pc_;  // of the last one
        std::uint64_t before = 0;
        const std::uint64_t most = repeat_tail_ || cbus_.timer_enabled() ? 1 : std::min(budget_ - done, 64 - done % 64);
        branched_ = false;
        const bool fetched = run_some(most, at, before);
        done += before;
        if (!fetched || faulted_) {
            // the program counter stays on the instruction that failed
            reason = StopReason::Fault;
            break;
        }

        // Repeat blocks. The instruction at $rpe decides whether the loop continues;
        // the one after it is the last of the block. A taken branch in either place
        // leaves the loop.
        if (repeat_tail_) {
            repeat_tail_ = false;
            if (!branched_)
                next_pc_ = ctrl[mepreg::rpb];
        }
        const std::uint32_t rpe = ctrl[mepreg::rpe];
        if (at == (rpe & ~1u) && !branched_) {
            if (rpe & 1) {
                repeat_tail_ = true;
            } else if (ctrl[mepreg::rpc] > 0) {
                ctrl[mepreg::rpc]--;
                repeat_tail_ = true;
            }
        }

        pc_ = next_pc_;
        if (cbus_.timer_enabled())
            cbus_.tick();
        ++instructions_;
        if (++done % 64 == 0)
            diag_.note_instructions(64);
    }
    if (done % 64)
        diag_.note_instructions(done % 64);
    return RunResult{done, reason};
}

}  // namespace vitaemu
