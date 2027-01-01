#include "cpu/allegrex/allegrex_translator.h"

#include <algorithm>
#include <utility>

#include "cpu/allegrex/allegrex_writer.h"

namespace vitaemu {
using x64::rax, x64::rcx, x64::rdx, x64::rbx, x64::r8, x64::r9, x64::r10;
using x64::Xmm, x64::If, x64::Mem, x64::Alu, x64::Shift, x64::Emitter;
using x64::xmm0;

namespace {
constexpr std::size_t kRoom = 16 << 20;
constexpr unsigned kMostInsns = 32;
constexpr std::uint32_t kPhysical = 0x1FFFFFFF;
constexpr unsigned kLine = 64;                                         // of the instruction cache
constexpr std::uint32_t kCondition = 1u << 23, kCauses = 0x3Fu << 12;  // $fcr31

// The rows of the table, by what they match.
enum : std::uint32_t {
#define X(name, mask, match, does) k_##does = (match),
#include "cpu/allegrex/allegrex_insn.inc"
#undef X
    k_bvf = 0x49000000,
    k_bvt = 0x49010000,
    k_bvfl = 0x49020000,
    k_bvtl = 0x49030000
};
bool is_vector(std::uint32_t op) {
    const std::uint32_t major = op >> 26;
    return major == 0x12 || (major >= 0x18 && major <= 0x1B) || major == 0x32 || (major >= 0x34 && major <= 0x37) ||
           major == 0x3A || (major >= 0x3C && major <= 0x3F);
}
}  // namespace

// ---- the block

bool AllegrexWriter::is_branch(const Step& s) {
    if (!s.insn)
        return false;
    switch (s.insn->match) {
    case k_jr:
    case k_jalr:
    case k_j:
    case k_jal:
    case k_beq:
    case k_bne:
    case k_blez:
    case k_bgtz:
    case k_beql:
    case k_bnel:
    case k_blezl:
    case k_bgtzl:
    case k_bltz:
    case k_bgez:
    case k_bltzl:
    case k_bgezl:
    case k_bltzal:
    case k_bgezal:
    case k_bltzall:
    case k_bgezall:
    case k_bc1f:
    case k_bc1t:
    case k_bc1fl:
    case k_bc1tl:
    case k_bvf:
    case k_bvt:
    case k_bvfl:
    case k_bvtl: return true;
    default: return false;
    }
}

// Whether the delay slot is left out when it does not branch.
bool AllegrexWriter::is_likely(const Step& s) {
    switch (s.insn->match) {
    case k_beql:
    case k_bnel:
    case k_blezl:
    case k_bgtzl:
    case k_bltzl:
    case k_bgezl:
    case k_bltzall:
    case k_bgezall:
    case k_bc1fl:
    case k_bc1tl:
    case k_bvfl:
    case k_bvtl: return true;
    default: return false;
    }
}

bool AllegrexWriter::always_goes(const Step& s) {
    switch (s.insn->match) {
    case k_jr:
    case k_jalr:
    case k_j:
    case k_jal: return true;
    case k_beq:
    case k_beql: return (s.op >> 21 & 31) == (s.op >> 16 & 31);
    default: return false;
    }
}

bool AllegrexWriter::ends(const Step& s) {
    if (!s.insn)
        return true;
    switch (s.insn->match) {
    case k_syscall:
    case k_breakpoint:
    case k_mtc0:
    case k_eret:
    case k_halt:
    case k_mtic: return true;
    case k_cache: return (s.op >> 16 & 31) < 0x10;  // the program may be another one now
    default: return false;
    }
}

// Only what the interpreter has decoded, and as it has: like a cache, it does not see that memory has
// changed until it is told to forget. False: not now, but perhaps later.
bool AllegrexWriter::gather() {
    const auto found = cpu_.pages_.find((first_ & kPhysical) >> 12);
    if (found == cpu_.pages_.end())
        return false;
    const Allegrex::Page& page = *found->second;
    const std::uint32_t from = first_ >> 2 & 1023;
    const auto step = [&](std::uint32_t n) {
        const Allegrex::Slot& slot = page[from + n];
        Step s{slot.op, first_ + 4 * n, allegrex_decode(slot.op), slot.exec};
        if (s.insn && (s.insn->match | 0x30000) == k_bvtl && (s.op >> 18 & 7) > 5)
            s.insn = nullptr;  // no such condition
        return s;
    };
    const auto decoded = [&](std::uint32_t n) { return from + n < 1024 && page[from + n].exec; };
    for (std::uint32_t n = 0; n < kMostInsns; n++) {
        if (!decoded(n))
            return n || from + n >= 1024;
        const Step s = step(n);
        if (!is_branch(s)) {
            steps_.push_back(s);
            finished_ = ends(s);
        } else {
            if (from + n + 1 >= 1024)
                return true;  // its delay slot is in another page
            if (!decoded(n + 1)) {
                // One that skips its delay slot can do without it for as long as it is not taken.
                open_ = !n && is_likely(s) && !always_goes(s);
                if (open_)
                    steps_.push_back(s);
                return n || open_;
            }
            const Step slot = step(n + 1);
            if (is_branch(slot))
                return true;
            steps_.push_back(s);
            steps_.push_back(slot);
            finished_ = always_goes(s);
            n++;
        }
        if (finished_)
            return true;
    }
    return true;
}

AllegrexWriter::Made AllegrexWriter::write() {
    const bool certain = gather();
    if (steps_.empty())
        return certain ? Made::Never : Made::NotYet;
    e_.align(16);
    entry_ = e_.here();
    Label stale;
    Label too_short;
    const std::uint32_t page = (first_ & kPhysical) >> 12;
    e_.alu(Alu::Cmp, Mem{kChanges, static_cast<std::int32_t>(4 * page)}, owner_.changes_[page]);
    e_.jump(If::NotEqual, stale);
    e_.alu(Alu::Cmp, kLeft, static_cast<std::uint32_t>(steps_.size()));
    e_.jump(If::Less, too_short);
    for (std::size_t n = 0; n < steps_.size();) {
        if (is_branch(steps_[n])) {
            branch(n);
            n += 2;
        } else {
            emit(steps_[n], steps_[n].pc + 4, false);
            n++;
        }
    }
    if (!finished_) {
        count(done_);
        go_to(steps_.back().pc + (open_ ? 8 : 4));
    }
    stubs_.write();
    e_.bind(stale);
    e_.store(at(&cpu_.pc_), first_);
    leave(Out::Stale);
    e_.bind(too_short);
    e_.store(at(&cpu_.pc_), first_);
    leave(Out::Short);
    return Made::Yes;
}

void AllegrexWriter::emit(const Step& s, std::uint32_t after, bool delay_slot, bool after_is_known) {
    Label& odd = labels_.emplace_back();
    Label& on = labels_.emplace_back();
    const Emitter before = e_;
    const Known known = known_;
    const std::size_t stubs = stubs_.size();
    op_ = s.op;
    odd_ = &odd;
    has_odd_ = false;
    bool written = false;
    if (s.insn) {
        kind_ = s.insn->match;
        written = is_vector(op_) ? native_vector() : native();
    }
    if (!written) {
        e_ = before;
        known_ = known;
        stubs_.shrink(stubs);
        call_function(s, after, delay_slot, after_is_known);
        const std::uint32_t major = op_ >> 26;
        if (major == 0x11 || major == 0x31 || major == 0x39)
            known_.fpu = true;  // otherwise it would not have come back
        if (is_vector(op_)) {
            known_.vfpu = true;
            const bool memory =
                major == 0x32 || major == 0x35 || major == 0x36 || major == 0x3A || major == 0x3D || major == 0x3E;
            if ((major == 0x12 && op_ & 0x800000) || (op_ & 0xFFFF0000) == 0xD0510000) {
                known_.prefixes = Prefixes::Unknown;  // mtv, vmtvc
            } else if (major == 0x37 && (op_ >> 24 & 3) < 3) {
                known_.prefixes = Prefixes::Some;  // vpfxs, vpfxt, vpfxd
            } else if (!memory && major != 0x12 && (op_ & 0xFFFF0000) != 0xD0500000 && op_ >> 16 != 0xFFFF) {
                known_.prefixes = Prefixes::None;  // they last for one instruction
            }
        }
    }
    e_.bind(on);
    if (written && has_odd_) {
        later([this, &odd, &on, s, after, delay_slot, after_is_known, done = done_] {
            e_.bind(odd);
            done_ = done;
            call_function(s, after, delay_slot, after_is_known);
            e_.jump_to(on.at);
        });
    }
    done_++;
}

void AllegrexWriter::branch(std::size_t n) {
    const Step& s = steps_[n];
    const Step& slot = steps_[open_ ? n : n + 1];
    op_ = s.op;
    const std::uint32_t after = s.pc + 8;
    const std::uint32_t target = s.pc + 4 + (simm() << 2);
    const auto always = [&](std::uint32_t to) {
        done_++;
        emit(slot, to, true);
        count(done_);
        go_to(to);
    };
    const auto by_register = [&] {
        done_++;
        emit(slot, 0, true, false);
        e_.load(rax, at(&cpu_.pc_));
        if (user_)
            e_.alu(Alu::Or, rax, 1u);
        count(done_);
        e_.jump_to(owner_.indirect_);
    };
    If c = If::Equal;
    const bool likely = is_likely(s);
    bool links = false;
    const std::uint32_t kind = s.insn->match;
    switch (kind) {
    case k_jal: put(31, after); [[fallthrough]];
    case k_j: {
        always(((s.pc + 4) & 0xF0000000) | (op_ & 0x03FFFFFF) << 2);
        return;
    }
    case k_jr:
    case k_jalr:
        get(rax, rs());
        e_.alu(Alu::And, rax, ~3u);
        e_.store(at(&cpu_.pc_), rax);
        if (kind == k_jalr)
            put(rd(), after);
        by_register();
        return;
    case k_beq:
    case k_bne:
    case k_beql:
    case k_bnel:
        c = kind == k_beq || kind == k_beql ? If::Equal : If::NotEqual;
        if (rs() == rt()) {
            if (c == If::Equal) {
                always(target);
                return;
            }
            done_++;
            if (!likely)
                emit(slot, after, true);
            return;
        }
        if (!rs() || !rt()) {
            e_.alu(Alu::Cmp, gpr(rs() | rt()), 0u);
        } else {
            get(rax, rs());
            e_.alu(Alu::Cmp, rax, gpr(rt()));
        }
        break;
    case k_bc1f:
    case k_bc1t:
    case k_bc1fl:
    case k_bc1tl:
    case k_bvf:
    case k_bvt:
    case k_bvfl:
    case k_bvtl: {
        const bool vector = is_vector(op_);
        bool& usable = vector ? known_.vfpu : known_.fpu;
        if (!usable) {
            Label& out = labels_.emplace_back();
            e_.test(at(&cpu_.cop0[c0::status]), vector ? c0status::cu2 : c0status::cu1);
            e_.jump(If::Equal, out);
            later([this, &out, done = done_, pc = s.pc] {
                e_.bind(out);
                hand_over(done, pc);
            });
            usable = true;
        }
        if (vector) {
            e_.test(at(&cpu_.vfpu.ctrl[vfpuctrl::cc]), 1u << (op_ >> 18 & 7));
        } else {
            e_.test(at(&cpu_.fcr31), kCondition);
        }
        c = op_ >> 16 & 1 ? If::NotEqual : If::Equal;
        break;
    }
    default:
        e_.alu(Alu::Cmp, gpr(rs()), 0u);
        switch (kind) {
        case k_blez:
        case k_blezl: c = If::NotGreater; break;
        case k_bgtz:
        case k_bgtzl: c = If::Greater; break;
        case k_bltz:
        case k_bltzl:
        case k_bltzal:
        case k_bltzall: c = If::Less; break;
        default: c = If::NotLess; break;
        }
        links = kind == k_bltzal || kind == k_bgezal || kind == k_bltzall || kind == k_bgezall;
        break;
    }
    // The link is written whether or not it goes there, but not before the interpreter has a look at the
    // branch. This leaves the PC's flags alone.
    if (links && !open_)
        put(31, after);
    taken(c, n, target);
    if (links && open_)
        put(31, after);
    done_++;
    if (!likely)
        emit(slot, after, true);
}

// The delay slot is written once for each way.
void AllegrexWriter::taken(If c, std::size_t n, std::uint32_t to) {
    Label& out = labels_.emplace_back();
    e_.jump(c, out);
    if (open_) {  // the interpreter takes it, and then there is more to translate
        later([this, &out] {
            e_.bind(out);
            e_.store(at(&cpu_.pc_), first_);
            leave(Out::Stale);
        });
        return;
    }
    later([this, &out, n, to, known = known_, done = done_ + 1] {
        e_.bind(out);
        known_ = known;
        done_ = done;
        emit(steps_[n + 1], to, true);
        count(done_);
        go_to(to);
    });
}

// ---- odd cases and ways out

void AllegrexWriter::otherwise(If c) {
    has_odd_ = true;
    e_.jump(c, *odd_);
}

void AllegrexWriter::call_function(const Step& s, std::uint32_t after, bool delay_slot, bool known) {
    owner_.calls_.push_back({s.exec, s.op, s.pc, after, delay_slot, known});
    e_.mov64(rcx, rbx);
    e_.lea(rdx, Mem{kLeft, -static_cast<std::int32_t>(done_)});
    e_.address(r8, &owner_.calls_.back());
    e_.call(reinterpret_cast<const void*>(&AllegrexTranslator::call));
    if (ends(s)) {
        e_.jump_to(owner_.look_);
        return;
    }
    e_.test(rax, rax);
    e_.jump_to(If::NotEqual, owner_.look_);
}

void AllegrexWriter::leave(Out why) {
    e_.keep(rax, static_cast<std::uint32_t>(why));
    e_.jump_to(owner_.way_out_);
}

void AllegrexWriter::hand_over(unsigned done, std::uint32_t pc) {
    count(done);
    e_.store(at(&cpu_.pc_), pc);
    leave(Out::One);
}

void AllegrexWriter::go_to(std::uint32_t pc) {
    if (pc == first_) {
        e_.jump_to(entry_);
        return;
    }
    std::uint8_t* const jump = e_.jump_next();
    e_.store(at(&cpu_.pc_), pc);
    e_.address(rcx, jump);
    e_.address(rdx, static_cast<const void*>(&owner_.link_));
    e_.store64(Mem{rdx}, rcx);
    leave(Out::Linked);
}

// ---- memory

void AllegrexWriter::reach(unsigned size) {
    if (size > 1) {
        e_.test(rax, size - 1);
        otherwise(If::NotEqual);
    }
    if (user_) {
        e_.test(rax, rax);
        otherwise(If::Sign);
    }
    e_.mov(rcx, rax);
    e_.shift(Shift::Shr, rcx, 12);
    e_.alu(Alu::And, rcx, AllegrexTranslator::kPages - 1);
    e_.load64(rcx, Mem{kBytes, 0, rcx, 3});
    e_.alu(Alu::And, rax, kPhysical);
    e_.test64(rcx, rcx);
    otherwise(If::Equal);
}

void AllegrexWriter::load_or_store() {
    address(simm());
    switch (kind_) {
    case k_lb:
        reach(1);
        e_.load8s(rdx, kThere);
        break;
    case k_lbu:
        reach(1);
        e_.load8(rdx, kThere);
        break;
    case k_lh:
        reach(2);
        e_.load16s(rdx, kThere);
        break;
    case k_lhu:
        reach(2);
        e_.load16(rdx, kThere);
        break;
    case k_ll:
    case k_lw:
    case k_lwc1:
        reach(4);
        e_.load(rdx, kThere);
        break;
    case k_sb:
        reach(1);
        get(rdx, rt());
        e_.store8(kThere, rdx);
        return;
    case k_sh:
        reach(2);
        get(rdx, rt());
        e_.store16(kThere, rdx);
        return;
    case k_sw:
        reach(4);
        get(rdx, rt());
        e_.store(kThere, rdx);
        return;
    default:
        reach(4);
        e_.load(rdx, fpr(rt()));
        e_.store(kThere, rdx);
        return;  // swc1
    }
    if (kind_ == k_lwc1) {
        e_.store(fpr(rt()), rdx);
    } else {
        put(rt(), rdx);
    }
    if (kind_ == k_ll)
        e_.store8(at(&cpu_.ll_), std::uint8_t{1});
}

// The part of an unaligned word that is in one word: which bytes stay is a mask, shifted like the rest.
void AllegrexWriter::part_of_word() {
    const bool left = kind_ == k_lwl || kind_ == k_swl;
    const bool stores = kind_ == k_swl || kind_ == k_swr;
    address(simm());
    e_.mov(r8, rax);
    e_.shift(Shift::Shl, r8, 3);  // of which a shift takes the lower five bits
    if (left)
        e_.alu(Alu::Xor, r8, 24u);
    e_.alu(Alu::And, rax, ~3u);
    reach(1);
    e_.lea64(r9, Mem{rcx, 0, rax});
    e_.mov(rcx, r8);
    e_.keep(r10, 0xFFFFFFFF);
    const Shift way = left != stores ? Shift::Shl : Shift::Shr;
    e_.shift_cl(way, r10);
    e_.invert(r10);  // what stays
    e_.load(rdx, Mem{r9});
    get(rax, rt());
    if (stores) {
        e_.shift_cl(way, rax);
        e_.alu(Alu::And, rdx, r10);
        e_.alu(Alu::Or, rdx, rax);
        e_.store(Mem{r9}, rdx);
    } else {
        e_.shift_cl(way, rdx);
        e_.alu(Alu::And, rax, r10);
        e_.alu(Alu::Or, rax, rdx);
        put(rt(), rax);
    }
}

// ---- the integer unit

void AllegrexWriter::product(bool with_sign, int add) {
    if (with_sign) {
        e_.load32s(rax, gpr(rs()));
        e_.load32s(rcx, gpr(rt()));
    } else {
        e_.load(rax, gpr(rs()));
        e_.load(rcx, gpr(rt()));
    }
    e_.imul64(rax, rcx);
    if (add) {
        e_.load(rdx, at(&cpu_.hi));
        e_.shift64(Shift::Shl, rdx, 32);
        e_.load(rcx, at(&cpu_.lo));
        e_.alu64(Alu::Or, rdx, rcx);
        if (add < 0)
            e_.neg64(rax);
        e_.alu64(Alu::Add, rax, rdx);
    }
    e_.store(at(&cpu_.lo), rax);
    e_.shift64(Shift::Shr, rax, 32);
    e_.store(at(&cpu_.hi), rax);
}

void AllegrexWriter::divide(bool with_sign) {
    get(rax, rs());
    get(rcx, rt());
    e_.test(rcx, rcx);
    otherwise(If::Equal);
    if (with_sign) {
        e_.alu(Alu::Cmp, rcx, 0xFFFFFFFFu);  // there is one quotient that does not fit
        otherwise(If::Equal);
        e_.sign_into_edx();
        e_.divide_signed(rcx);
    } else {
        e_.mov(rdx, 0u);
        e_.divide(rcx);
    }
    e_.store(at(&cpu_.lo), rax);
    e_.store(at(&cpu_.hi), rdx);
}

void AllegrexWriter::compare_and_set(unsigned to, If c) {
    e_.set(c, rcx);
    e_.zero8(rcx, rcx);
    put(to, rcx);
}

void AllegrexWriter::trap(bool with_number, If c) {
    get(rax, rs());
    if (with_number) {
        e_.alu(Alu::Cmp, rax, simm());
    } else {
        e_.alu(Alu::Cmp, rax, gpr(rt()));
    }
    otherwise(c);
}

bool AllegrexWriter::native() {
    const auto shift = [&](Shift how) {
        if (!rd())
            return;
        get(rax, rt());
        e_.shift(how, rax, sa());
        put(rd(), rax);
    };
    const auto shift_by_register = [&](Shift how) {
        if (!rd())
            return;
        get(rcx, rs());
        get(rax, rt());
        e_.shift_cl(how, rax);
        put(rd(), rax);
    };
    const auto three = [&](Alu how, bool inverted = false) {
        if (!rd())
            return;
        get(rax, rs());
        if (rt() || how == Alu::And)
            e_.alu(how, rax, gpr(rt()));
        if (inverted)
            e_.invert(rax);
        put(rd(), rax);
    };
    const auto with_number = [&](Alu how, std::uint32_t number) {
        if (!rt())
            return;
        get(rax, rs());
        e_.alu(how, rax, number);
        put(rt(), rax);
    };
    switch (kind_) {
    case k_sll: shift(Shift::Shl); return true;
    case k_srl: shift(Shift::Shr); return true;
    case k_sra: shift(Shift::Sar); return true;
    case k_rotr: shift(Shift::Ror); return true;
    case k_sllv: shift_by_register(Shift::Shl); return true;
    case k_srlv: shift_by_register(Shift::Shr); return true;
    case k_srav: shift_by_register(Shift::Sar); return true;
    case k_rotrv: shift_by_register(Shift::Ror); return true;
    case k_movz:
    case k_movn:
        if (!rd())
            return true;
        get(rax, rd());
        get(rcx, rs());
        e_.alu(Alu::Cmp, gpr(rt()), 0u);
        e_.move_if(kind_ == k_movz ? If::Equal : If::NotEqual, rax, rcx);
        put(rd(), rax);
        return true;
    case k_mfhi:
        e_.load(rax, at(&cpu_.hi));
        put(rd(), rax);
        return true;
    case k_mflo:
        e_.load(rax, at(&cpu_.lo));
        put(rd(), rax);
        return true;
    case k_mthi:
        get(rax, rs());
        e_.store(at(&cpu_.hi), rax);
        return true;
    case k_mtlo:
        get(rax, rs());
        e_.store(at(&cpu_.lo), rax);
        return true;
    case k_clz:
    case k_clo:
        get(rax, rs());
        if (kind_ == k_clo)
            e_.invert(rax);
        e_.keep(rdx, 63);
        e_.highest_bit(rcx, rax);
        e_.move_if(If::Equal, rcx, rdx);
        e_.alu(Alu::Xor, rcx, 31u);
        put(rd(), rcx);
        return true;
    case k_max:
    case k_min:
        get(rax, rs());
        get(rcx, rt());
        e_.alu(Alu::Cmp, rax, rcx);
        e_.move_if(kind_ == k_max ? If::Less : If::Greater, rax, rcx);
        put(rd(), rax);
        return true;
    case k_mult: product(true, 0); return true;
    case k_multu: product(false, 0); return true;
    case k_madd: product(true, 1); return true;
    case k_maddu: product(false, 1); return true;
    case k_msub: product(true, -1); return true;
    case k_msubu: product(false, -1); return true;
    case k_div: divide(true); return true;
    case k_divu: divide(false); return true;
    case k_addu: three(Alu::Add); return true;
    case k_subu: three(Alu::Sub); return true;
    case k_and_: three(Alu::And); return true;
    case k_or_: three(Alu::Or); return true;
    case k_xor_: three(Alu::Xor); return true;
    case k_nor: three(Alu::Or, true); return true;
    case k_slt:
    case k_sltu:
        get(rax, rs());
        e_.alu(Alu::Cmp, rax, gpr(rt()));
        compare_and_set(rd(), kind_ == k_slt ? If::Less : If::Below);
        return true;
    case k_add:
    case k_sub:
        get(rax, rs());
        e_.alu(kind_ == k_add ? Alu::Add : Alu::Sub, rax, gpr(rt()));
        otherwise(If::Overflow);
        put(rd(), rax);
        return true;
    case k_addi:
        get(rax, rs());
        e_.alu(Alu::Add, rax, simm());
        otherwise(If::Overflow);
        put(rt(), rax);
        return true;
    case k_addiu:
        if (!rs()) {
            put(rt(), simm());
        } else if (rs() == rt()) {
            e_.alu(Alu::Add, gpr(rt()), simm());
        } else {
            with_number(Alu::Add, simm());
        }
        return true;
    case k_slti:
    case k_sltiu:
        get(rax, rs());
        e_.alu(Alu::Cmp, rax, simm());
        compare_and_set(rt(), kind_ == k_slti ? If::Less : If::Below);
        return true;
    case k_andi: with_number(Alu::And, op_ & 0xFFFF); return true;
    case k_xori: with_number(Alu::Xor, op_ & 0xFFFF); return true;
    case k_ori:
        if (rs()) {
            with_number(Alu::Or, op_ & 0xFFFF);
        } else {
            put(rt(), op_ & 0xFFFF);
        }
        return true;
    case k_lui: put(rt(), op_ << 16); return true;
    case k_ext: {
        const unsigned size = rd() + 1;
        if (sa() + size > 32)
            return false;
        get(rax, rs());
        e_.shift(Shift::Shr, rax, sa());
        if (size < 32)
            e_.alu(Alu::And, rax, (1u << size) - 1);
        put(rt(), rax);
        return true;
    }
    case k_ins: {
        if (rd() < sa())
            return false;
        const std::uint32_t mask = (0xFFFFFFFFu >> (31 - (rd() - sa()))) << sa();
        get(rax, rs());
        e_.shift(Shift::Shl, rax, sa());
        e_.alu(Alu::And, rax, mask);
        get(rcx, rt());
        e_.alu(Alu::And, rcx, ~mask);
        e_.alu(Alu::Or, rax, rcx);
        put(rt(), rax);
        return true;
    }
    case k_wsbh:
    case k_wsbw:
        get(rax, rt());
        e_.mov(rcx, rax);
        e_.shift(Shift::Shr, rax, 8);
        e_.alu(Alu::And, rax, 0x00FF00FFu);
        e_.alu(Alu::And, rcx, 0x00FF00FFu);
        e_.shift(Shift::Shl, rcx, 8);
        e_.alu(Alu::Or, rax, rcx);
        if (kind_ == k_wsbw)
            e_.shift(Shift::Ror, rax, 16);
        put(rd(), rax);
        return true;
    case k_seb:
        e_.load8s(rax, gpr(rt()));
        put(rd(), rax);
        return true;
    case k_seh:
        e_.load16s(rax, gpr(rt()));
        put(rd(), rax);
        return true;
    case k_tge: trap(false, If::NotLess); return true;
    case k_tgeu: trap(false, If::NotBelow); return true;
    case k_tlt: trap(false, If::Less); return true;
    case k_tltu: trap(false, If::Below); return true;
    case k_teq: trap(false, If::Equal); return true;
    case k_tne: trap(false, If::NotEqual); return true;
    case k_tgei: trap(true, If::NotLess); return true;
    case k_tgeiu: trap(true, If::NotBelow); return true;
    case k_tlti: trap(true, If::Less); return true;
    case k_tltiu: trap(true, If::Below); return true;
    case k_teqi: trap(true, If::Equal); return true;
    case k_tnei: trap(true, If::NotEqual); return true;
    case k_nothing: return true;                  // sync
    case k_cache: return rt() >= 0x10;            // the data cache: there is none
    case k_mfic:
        e_.load(rax, at(&cpu_.cop0[c0::status]));
        e_.alu(Alu::And, rax, c0status::ie);
        put(rt(), rax);
        return true;
    case k_lb:
    case k_lbu:
    case k_lh:
    case k_lhu:
    case k_lw:
    case k_ll:
    case k_sb:
    case k_sh:
    case k_sw: load_or_store(); return true;
    case k_lwl:
    case k_lwr:
    case k_swl:
    case k_swr: part_of_word(); return true;
    case k_lwc1:
    case k_swc1:
        need_fpu();
        load_or_store();
        return true;
    default: return op_ >> 26 == 0x11 && fpu();
    }
}

// ---- the FPU

void AllegrexWriter::need_fpu() {
    if (known_.fpu)
        return;
    e_.test(at(&cpu_.cop0[c0::status]), c0status::cu1);
    otherwise(If::Equal);
    known_.fpu = true;
}

// Only what is rounded to nearest and leaves an ordinary number or zero, which is no cause for anything.
bool AllegrexWriter::fpu() {
    const auto ordinary_rounding = [&] {
        e_.load(rcx, at(&cpu_.fcr31));
        e_.test(rcx, 3u);
        otherwise(If::NotEqual);
    };
    const auto no_causes = [&] {
        e_.alu(Alu::And, rcx, ~kCauses);
        e_.store(at(&cpu_.fcr31), rcx);
    };
    const auto finish = [&] {
        e_.mov(rax, xmm0);
        e_.mov(rdx, rax);
        e_.alu(Alu::And, rdx, 0x7F800000u);
        e_.alu(Alu::Sub, rdx, 0x00800000u);
        e_.alu(Alu::Cmp, rdx, 0x7F000000u);
        Label& maybe = labels_.emplace_back();
        Label& on = labels_.emplace_back();
        e_.jump(If::NotBelow, maybe);
        e_.bind(on);
        has_odd_ = true;
        later([this, &maybe, &on, odd = odd_] {
            e_.bind(maybe);
            e_.test(rax, 0x7FFFFFFFu);
            e_.jump_to(If::Equal, on.at);
            e_.jump(*odd);
        });
        no_causes();
        e_.store(fpr(sa()), rax);
    };
    const auto two = [&](std::uint32_t how) {
        ordinary_rounding();
        e_.vector(0xF3, 0x0F10, xmm0, fpr(rd()));
        e_.vector(0xF3, how, xmm0, fpr(rt()));
        finish();
    };
    const auto to_word = [&](std::uint32_t how) {
        e_.vector(0xF3, how, static_cast<Xmm>(rax), fpr(rd()));
        e_.alu(Alu::Cmp, rax, 0x80000000u);  // it may not fit
        otherwise(If::Equal);
        no_causes();
        e_.store(fpr(sa()), rax);
    };
    switch (kind_) {
    case k_mfc1:
    case k_mtc1:
    case k_abs_s:
    case k_neg_s:
    case k_mov_s:
    case k_add_s:
    case k_sub_s:
    case k_mul_s:
    case k_div_s:
    case k_sqrt_s:
    case k_cvt_s_w:
    case k_trunc_w:
    case k_round_w:
    case k_cvt_w:
    case k_compare_s: need_fpu(); break;
    case k_cfc1:
        if (rd() != 31)
            return false;
        need_fpu();
        break;
    default: return false;
    }
    switch (kind_) {
    case k_mfc1:
        e_.load(rax, fpr(rd()));
        put(rt(), rax);
        break;
    case k_cfc1:
        e_.load(rax, at(&cpu_.fcr31));
        put(rt(), rax);
        break;
    case k_mtc1:
        get(rax, rt());
        e_.store(fpr(rd()), rax);
        break;
    case k_abs_s:
    case k_neg_s:
    case k_mov_s:
        e_.load(rax, fpr(rd()));
        if (kind_ == k_abs_s) {
            e_.alu(Alu::And, rax, 0x7FFFFFFFu);
        } else if (kind_ == k_neg_s) {
            e_.alu(Alu::Xor, rax, 0x80000000u);
        }
        e_.store(fpr(sa()), rax);
        break;
    case k_add_s: two(0x0F58); break;
    case k_sub_s: two(0x0F5C); break;
    case k_mul_s: two(0x0F59); break;
    case k_div_s: two(0x0F5E); break;
    case k_sqrt_s:
        ordinary_rounding();
        e_.vector(0xF3, 0x0F51, xmm0, fpr(rd()));
        finish();
        break;
    case k_cvt_s_w:
        ordinary_rounding();
        e_.vector(0, 0x0F57, xmm0, xmm0);
        e_.vector(0xF3, 0x0F2A, xmm0, fpr(rd()));
        finish();
        break;
    case k_trunc_w:
        e_.load(rcx, at(&cpu_.fcr31));
        to_word(0x0F2C);
        break;
    case k_round_w:
        e_.load(rcx, at(&cpu_.fcr31));
        to_word(0x0F2D);
        break;
    case k_cvt_w:
        ordinary_rounding();
        to_word(0x0F2D);
        break;
    case k_compare_s: {
        e_.vector(0xF3, 0x0F10, xmm0, fpr(rd()));
        e_.vector(0, 0x0F2E, xmm0, fpr(rt()));  // ucomiss
        otherwise(If::Parity);
        const unsigned what = op_ >> 1 & 3;  // equal, less
        if (what) {
            static constexpr If kHolds[] = {If::Equal, If::Below, If::NotAbove};  // equal, less, either
            e_.set(kHolds[what - 1], rdx);
        }
        e_.load(rcx, at(&cpu_.fcr31));
        e_.alu(Alu::And, rcx, ~(kCauses | kCondition));
        if (what) {
            e_.zero8(rdx, rdx);
            e_.shift(Shift::Shl, rdx, 23);
            e_.alu(Alu::Or, rcx, rdx);
        }
        e_.store(at(&cpu_.fcr31), rcx);
        break;
    }
    default: break;
    }
    return true;
}

// ---- the translator

bool AllegrexTranslator::possible() { return CodeMemory::possible(); }

AllegrexTranslator::AllegrexTranslator(Allegrex& cpu) : cpu_(cpu), memory_(kRoom) { write_common(); }

void AllegrexTranslator::write_common() {
    const auto at = [&](const void* member) {
        return Mem{rbx,
                   static_cast<std::int32_t>(static_cast<const char*>(member) - reinterpret_cast<const char*>(&cpu_))};
    };
    Emitter e(memory_.begin(), memory_.end());
    way_in_ = e.here();
    e.address(AllegrexWriter::kBytes, bytes_.data());
    e.address(AllegrexWriter::kChanges, changes_.data());
    e.address(AllegrexWriter::kNumbers, &AllegrexWriter::kValues);
    e.address(rax, static_cast<const void*>(&go_));
    e.jump(Mem{rax});
    e.align(16);
    way_out_ = memory_.leave();
    look_ = e.here();  // a call says that somebody wants to look
    e.address(rcx, &left_);
    e.load(AllegrexWriter::kLeft, Mem{rcx});
    e.mov(rax, static_cast<std::uint32_t>(Out::Look));
    e.jump_to(way_out_);
    e.align(16);
    indirect_ = e.here();  // eax: the name of where to go on
    places_.write_jump(e);
    e.alu(Alu::And, rax, ~3u);
    e.store(at(&cpu_.pc_), rax);
    e.mov(rax, static_cast<std::uint32_t>(Out::Next));
    e.jump_to(way_out_);
    e.align(64);
    start_ = at_ = e.here();
}

// What the interpreter does around an instruction (Allegrex::step). Not 0: leave.
std::uint32_t AllegrexTranslator::call(Allegrex* cpu, std::uint32_t left, const Call* what) {
    Allegrex& c = *cpu;
    AllegrexTranslator& t = *c.translator_;
    c.time_ = t.end_ - left;
    c.instructions_ = c.time_ - t.apart_;
    c.cur_ = what->pc;
    c.delay_ = what->delay_slot;
    if (what->known)
        c.pc_ = what->after;
    c.next_pc_ = c.pc_ + 4;
    c.branch_ = false;
    what->exec(c, what->op);
    c.gpr[0] = 0;
    c.instructions_++;
    c.time_++;
    t.called_++;
    t.left_ = left - 1;
    return c.attention_ || t.changed_ || t.memory_version_ != c.bus_.version();
}

void AllegrexTranslator::look_at_memory() {
    memory_version_ = cpu_.bus_.version();
    std::ranges::fill(bytes_, 0);
    for (const Bus::Window& w : cpu_.bus_.windows()) {  // of whole pages
        for (std::uint64_t page = (std::uint64_t{w.base} + 0xFFF) >> 12;
             page < kPages && w.has(static_cast<Addr>(page << 12), 0x1000); page++)
            bytes_[page] = reinterpret_cast<std::uint64_t>(w.bytes) - w.base;
    }
}

void AllegrexTranslator::forget_all() {
    changed_ = true;
    if (at_ == start_)
        return;
    places_.forget();
    stale_.clear();
    calls_.clear();
    std::ranges::fill(made_from_, 0);
    at_ = start_;
    flushes_++;
}

void AllegrexTranslator::code_changed(Addr phys, std::uint64_t size) {
    if (!size || at_ == start_)
        return;
    const std::uint64_t first = phys / kLine;
    const std::uint64_t last = (std::uint64_t{phys} + size - 1) / kLine;
    for (std::uint64_t page = first / 64; page <= last / 64 && page < kPages; page++) {
        if (!made_from_[page])
            continue;
        std::uint64_t lines = ~0ull;
        if (page == first / 64)
            lines &= ~0ull << first % 64;
        if (page == last / 64)
            lines &= ~0ull >> (63 - last % 64);
        if (made_from_[page] & lines) {
            changes_[page]++;  // and so everything in the page is stale
            made_from_[page] = 0;
            changed_ = true;
        }
    }
}

AllegrexTranslator::Made AllegrexTranslator::translate(std::uint32_t name, const std::uint8_t*& code) {
    for (int attempt = 0; attempt < 2; attempt++) {
        try {
            AllegrexWriter writer(*this, name);
            const Made made = writer.write();
            if (made != Made::Yes)
                return made;
            at_ = writer.end();
            blocks_++;
            code = writer.entry();
            const std::uint32_t phys = name & kPhysical & ~3u;
            for (std::uint32_t line = phys / kLine; line <= (phys + writer.size() - 1) / kLine; line++)
                made_from_[line / 64] |= 1ull << line % 64;
            places_.set(name, code);
            if (const auto old = stale_.find(name); old != stale_.end()) {
                Emitter(old->second, old->second + 16).jump_to(code);
                stale_.erase(old);
            }
            return Made::Yes;
        } catch (const Emitter::OutOfRoom&) {
            forget_all();
        }
    }
    return Made::Never;
}

bool AllegrexTranslator::run() {
    std::uint8_t* link = nullptr;
    while (!cpu_.attention_ && cpu_.time_ < cpu_.limit_) {
        if (memory_version_ != cpu_.bus_.version())
            look_at_memory();
        const std::uint32_t pc = cpu_.pc_;
        if (pc & 3 || (cpu_.user_ && pc >> 31))
            return false;
        const std::uint32_t here = name(pc);
        auto& place = places_.find(here);
        const std::uint8_t* code = place.code;
        if (!code) {
            if (place.seen == vitaemu::Places<2>::kNever)
                return false;
            if (place.seen++ < patience)
                return false;
            const std::uint64_t flushes = flushes_;
            const Made made = translate(here, code);
            if (flushes_ != flushes)
                link = nullptr;  // that jump is no more
            if (made != Made::Yes) {
                if (made == Made::Never) {
                    places_.set(here, nullptr);
                } else {
                    places_.find(here).seen = 0;
                }
                return false;
            }
        }
        if (link)
            Emitter::set_jump(link, code);
        link = nullptr;
        go_ = code;
        changed_ = false;
        const std::uint64_t from = cpu_.time_;
        const std::uint64_t instructions = cpu_.instructions_;
        const auto given = static_cast<std::uint32_t>(std::min<std::uint64_t>(cpu_.limit_ - from, 1u << 30));
        end_ = from + given;
        apart_ = from - instructions;
        const CodeMemory::Out out = memory_.enter(&cpu_, given, way_in_);
        const std::uint32_t used = given - out.left;
        cpu_.time_ = from + used;
        cpu_.instructions_ = instructions + used;
        ran_ += used;
        const auto why = static_cast<Out>(out.why);
        if (why == Out::Look)
            continue;  // everything is as the call left it
        cpu_.next_pc_ = cpu_.pc_ + 4;
        cpu_.branch_ = false;
        switch (why) {
        case Out::Linked: link = link_; break;
        case Out::Short:
            if (!used) {
                cpu_.by_hand_until_ = cpu_.limit_;
                return false;
            }
            break;
        case Out::One: return false;
        case Out::Stale: {
            const std::uint32_t gone = name(cpu_.pc_);
            if (const std::uint8_t* const old = places_.find(gone).code)
                stale_[gone] = memory_.writable(old);
            places_.drop(gone);
            if (!used)
                return false;  // so that it goes on in any case
            break;
        }
        default: break;
        }
    }
    return true;
}

}  // namespace vitaemu
