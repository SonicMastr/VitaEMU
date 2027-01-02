#include "cpu/armv5/arm_v5.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

#include "common/numbers.h"
#include "cpu/armv5/arm_v5_thumb.h"

namespace vitaemu {
namespace {

// Clocks on top of an instruction's one: docs/STANDINS.md, 425.
constexpr unsigned kBranchTaken = 3, kLoads = 1, kMultiplies = 1;

constexpr unsigned kSp = 13, kLr = 14, kPc = 15;
constexpr std::uint32_t kHighVectors = 1u << 13;  // in the control register
constexpr std::uint32_t kNegative = 1u << 31, kZero = 1u << 30, kCarry = 1u << 29, kOverflow = 1u << 28,
                        kSaturated = 1u << 27, kIrqOff = 1u << 7, kFiqOff = 1u << 6, kThumb = 1u << 5, kModeBits = 0x1F;

constexpr bool bit(std::uint32_t value, unsigned n) { return value >> n & 1; }
constexpr unsigned field(std::uint32_t value, unsigned from) { return value >> from & 15; }

constexpr std::uint32_t upper(std::uint64_t value) { return static_cast<std::uint32_t>(value >> 32); }
constexpr std::int32_t with_sign(std::uint32_t value) { return static_cast<std::int32_t>(value); }
constexpr std::int32_t half(std::uint32_t value, bool top) {
    return static_cast<std::int16_t>(top ? value >> 16 : value);
}

}  // namespace

ArmV5::ArmV5(std::vector<Memory> memories, Bus& peripherals, Diagnostics& diagnostics, Vectors vectors)
    : memories_(std::move(memories)), bus_(peripherals), diag_(diagnostics), at_reset_(vectors) {
    if (memories_.empty())
        throw std::logic_error("ArmV5: no memory");
    for (const Memory& m : memories_) {
        if (!m.code.empty() && m.code.size() != m.bytes.size())
            throw std::logic_error("ArmV5: a memory's code has another size than the memory");
    }
    reset();
}

// ---------------------------------------------------------------- state

void ArmV5::reset() {
    r_.fill(0);
    for (auto& pair : banked_)
        pair.fill(0);
    other_high_.fill(0);
    spsr_.fill(0);
    n_ = z_ = c_ = v_ = q_ = thumb_ = asleep_ = ends_ = false;
    irq_off_ = fiq_off_ = true;
    mode_ = kSupervisor;
    control_ = at_reset_ == Vectors::High ? kHighVectors : 0;
    trap_ = 0;
    pc_ = next_ = vectors();
}

std::uint32_t ArmV5::vectors() const { return control_ & kHighVectors ? 0xFFFF'0000 : 0; }

ArmV5::Bank ArmV5::bank_of(unsigned mode) {
    switch (mode) {
    case kFastInterrupt: return kFiqBank;
    case kInterrupt: return kIrqBank;
    case kSupervisor: return kSupervisorBank;
    case kAbort: return kAbortBank;
    case kUndefined: return kUndefinedBank;
    default: return kUserBank;
    }
}

void ArmV5::switch_to(unsigned mode) {
    const Bank from = bank();
    const Bank to = bank_of(mode);
    mode_ = static_cast<std::uint8_t>(mode);
    if (from == to)
        return;
    banked_[from] = {r_[kSp], r_[kLr]};
    r_[kSp] = banked_[to][0];
    r_[kLr] = banked_[to][1];
    if (from == kFiqBank || to == kFiqBank)
        std::swap_ranges(other_high_.begin(), other_high_.end(), r_.begin() + 8);
}

std::uint32_t& ArmV5::user_reg(unsigned n) {
    if (bank() == kFiqBank && n >= 8 && n < kSp)
        return other_high_[n - 8];
    return bank() != kUserBank && (n == kSp || n == kLr) ? banked_[kUserBank][n - kSp] : r_[n];
}

std::uint32_t ArmV5::cpsr() const {
    return (n_ ? kNegative : 0) | (z_ ? kZero : 0) | (c_ ? kCarry : 0) | (v_ ? kOverflow : 0) | (q_ ? kSaturated : 0) |
           (irq_off_ ? kIrqOff : 0) | (fiq_off_ ? kFiqOff : 0) | (thumb_ ? kThumb : 0) | mode_;
}

void ArmV5::set_cpsr(std::uint32_t value) {
    n_ = value & kNegative;
    z_ = value & kZero;
    c_ = value & kCarry;
    v_ = value & kOverflow;
    q_ = value & kSaturated;
    irq_off_ = value & kIrqOff;
    fiq_off_ = value & kFiqOff;
    thumb_ = value & kThumb;
    switch_to(value & kModeBits);
}

void ArmV5::set_reg(unsigned n, std::uint32_t value) {
    if (n == kPc) {
        thumb_ = value & 1;
        pc_ = value & (thumb_ ? ~1u : ~3u);
    } else {
        r_.at(n) = value;
    }
}

void ArmV5::set_irq(unsigned line, bool level) { lines_ = (lines_ & ~(1u << line)) | (level ? 1u << line : 0); }

// An exception: `link` is what its handler finds in r14.
void ArmV5::enter(Mode mode, Vector vector, std::uint32_t link) {
    const std::uint32_t before = cpsr();
    switch_to(mode);
    spsr_[bank()] = before;
    r_[kLr] = link;
    irq_off_ = true;
    fiq_off_ |= mode == kFastInterrupt;
    thumb_ = false;
    next_ = vectors() + vector;
    cycles_ += kBranchTaken;
}

void ArmV5::undefined() { enter(kUndefined, kToUndefined, next_); }

// ---------------------------------------------------------------- memory

const ArmV5::Memory* ArmV5::memory(std::uint32_t address, unsigned size) {
    const auto inside = [&](const Memory& m) {
        const std::uint64_t at = std::uint64_t{address} - m.base;
        return address >= m.base && at + size <= m.bytes.size();
    };
    if (inside(memories_[last_]))
        return &memories_[last_];
    const auto found = std::ranges::find_if(memories_, inside);
    if (found == memories_.end())
        return nullptr;
    last_ = static_cast<std::size_t>(found - memories_.begin());
    return &*found;
}

std::uint32_t ArmV5::read(std::uint32_t address, unsigned size) {
    std::uint32_t value = 0;
    if (const Memory* const m = memory(address, size)) {
        std::memcpy(&value, m->bytes.data() + (address - m->base), size);
        return value;
    }
    diag_.set_pc(pc_);
    bus_.set_pc(pc_);
    tell();
    if (!bus_.read(address, size, value))
        stop("unmapped access", "read of " + hex_digits(address) + ", size " + std::to_string(size));
    return value;
}

std::uint32_t ArmV5::read_word(std::uint32_t address) {
    return std::rotr(read(address & ~3u, 4), static_cast<int>(8 * (address & 3)));
}

void ArmV5::write(std::uint32_t address, unsigned size, std::uint32_t value) {
    if (const Memory* const m = memory(address, size)) {
        if (m->writable) {
            std::memcpy(m->bytes.data() + (address - m->base), &value, size);
        } else {
            stop("guest failure", "write to the ROM at " + hex_digits(address));
        }
        return;
    }
    diag_.set_pc(pc_);
    bus_.set_pc(pc_);
    tell();
    if (!bus_.write(address, size, value))
        stop("unmapped access", "write to " + hex_digits(address) + ", size " + std::to_string(size));
}

void ArmV5::stop(const char* kind, const std::string& detail) {
    diag_.set_pc(pc_);
    diag_.stop(kind, detail);
}

// Before every access to a device, and at the end of a run: so it does not matter how long the pieces are.
void ArmV5::tell() {
    if (instructions_ != reported_)
        diag_.note_instructions(instructions_ - std::exchange(reported_, instructions_));
}

// ---------------------------------------------------------------- execution

RunResult ArmV5::run(std::uint64_t max_cycles) {
    cycles_ = 0;
    ends_ = false;
    StopReason why = StopReason::Budget;
    while (cycles_ < max_cycles && !ends_ && !diag_.stopped()) {
        if (asleep_ && !lines_) {
            why = StopReason::Sleep;
            break;
        }
        asleep_ = false;
        // Both go back with SUBS PC, LR, #4, whatever code was running.
        if (bit(lines_, kFiq) && !fiq_off_) {
            enter(kFastInterrupt, kToFiq, pc_ + 4);
            pc_ = next_;
        } else if (bit(lines_, kIrq) && !irq_off_) {
            enter(kInterrupt, kToIrq, pc_ + 4);
            pc_ = next_;
        }
        step();
    }
    tell();
    if (diag_.stopped())
        why = StopReason::Fault;
    return {cycles_, why};
}

void ArmV5::step() {
    const unsigned size = thumb_ ? 2 : 4;
    const Memory* const from = memory(pc_, size);
    if (!from) {
        stop("unmapped access", "execution of " + hex_digits(pc_));
        return;
    }
    const ByteSpan code = from->code.empty() ? ByteSpan(from->bytes) : from->code;
    std::uint32_t instruction = 0;
    std::memcpy(&instruction, code.data() + (pc_ - from->base), size);
    next_ = pc_ + size;
    r_[kPc] = pc_ + 2 * size;
    instructions_++;
    cycles_++;
    if (thumb_) {
        thumb(static_cast<std::uint16_t>(instruction));
    } else if (instruction >> 28 == 15) {
        unconditional(instruction);
    } else if (holds(instruction >> 28)) {
        arm(instruction);
    }
    if (!diag_.stopped())
        pc_ = next_;
}

bool ArmV5::holds(unsigned condition) const {
    bool result = true;
    switch (condition >> 1) {
    case 0: result = z_; break;
    case 1: result = c_; break;
    case 2: result = n_; break;
    case 3: result = v_; break;
    case 4: result = c_ && !z_; break;
    case 5: result = n_ == v_; break;
    case 6: result = n_ == v_ && !z_; break;
    default: return true;
    }
    return bit(condition, 0) != result;
}

void ArmV5::branch(std::uint32_t target) {
    next_ = target & (thumb_ ? ~1u : ~3u);
    cycles_ += kBranchTaken;
}

void ArmV5::jump(std::uint32_t target) {
    thumb_ = target & 1;
    branch(target);
}

void ArmV5::thumb(std::uint16_t i) {
    const auto signed_field = [i](unsigned bits) {  // the lowest ones, twice
        return static_cast<std::uint32_t>(with_sign(std::uint32_t{i} << (32 - bits)) >> (31 - bits));
    };
    switch (i >> 11) {
    case 0x1A:
    case 0x1B:  // B with a condition; 14 is no instruction, and 15 is SWI
        if ((i >> 8 & 15) >= 14)
            break;
        if (holds(i >> 8 & 15))
            branch(r_[kPc] + signed_field(8));
        return;
    case 0x1C: branch(r_[kPc] + signed_field(11)); return;
    case 0x1E: r_[kLr] = r_[kPc] + (signed_field(11) << 11); return;  // the first half of BL and BLX
    case 0x1D:                                                        // the second of BLX
        if (i & 1)
            break;
        [[fallthrough]];
    case 0x1F: {  // and of BL
        const std::uint32_t target = r_[kLr] + (i & 0x7FFu) * 2;
        r_[kLr] = next_ | 1;
        if (i >> 11 == 0x1D) {
            jump(target & ~3u);
        } else {
            branch(target);
        }
        return;
    }
    default: break;
    }
    if ((i & 0xFF07) == 0x4700) {  // BX and BLX with a register
        const std::uint32_t target = r_[i >> 3 & 15];
        if (bit(i, 7))
            r_[kLr] = next_ | 1;
        jump(target);
        return;
    }
    arm(armv5::arm_for(i));
}

void ArmV5::unconditional(std::uint32_t i) {
    if ((i & 0x0E00'0000) == 0x0A00'0000) {  // BLX to an address: always to Thumb code
        r_[kLr] = next_;
        const auto offset = static_cast<std::uint32_t>(with_sign(i << 8) >> 6);
        jump((r_[kPc] + offset + (bit(i, 24) ? 2 : 0)) | 1);
    } else if ((i & 0x0D70'F000) != 0x0550'F000) {  // PLD does nothing here
        undefined();
    }
}

void ArmV5::arm(std::uint32_t i) {
    switch (i >> 25 & 7) {
    case 0: {
        if ((i & 0x90) == 0x90) {
            if ((i & 0x60) != 0) {
                load_store_small(i);
            } else if (bit(i, 24)) {
                swap(i);
            } else {
                multiply(i);
            }
            return;
        }
        if ((i & 0x0190'0000) == 0x0100'0000) {
            miscellaneous(i);
            return;
        }
        bool carry = c_;
        const std::uint32_t operand = shifted(i, carry);
        data_processing(i, operand, carry);
        return;
    }
    case 1: {
        const int turned = static_cast<int>(field(i, 8)) * 2;
        const std::uint32_t operand = std::rotr(i & 0xFF, turned);
        if ((i & 0x0190'0000) != 0x0100'0000) {
            data_processing(i, operand, turned ? bit(operand, 31) : c_);
        } else if (bit(i, 21)) {
            move_to_status(i, operand);
        } else {
            undefined();
        }
        return;
    }
    case 3:
        if (bit(i, 4)) {
            undefined();
            return;
        }
        [[fallthrough]];
    case 2: load_store(i); return;
    case 4: load_store_many(i); return;
    case 5: {
        if (bit(i, 24))
            r_[kLr] = next_;
        branch(r_[kPc] + static_cast<std::uint32_t>(with_sign(i << 8) >> 6));
        return;
    }
    case 7:
        if (bit(i, 24)) {
            trap_ = pc_;
            enter(kSupervisor, kToSupervisor, next_);
            return;
        }
        [[fallthrough]];
    default: coprocessor(i); return;
    }
}

// ---------------------------------------------------------------- data

std::uint32_t ArmV5::shifted(std::uint32_t i, bool& carry) const {
    std::uint32_t value = r_[i & 15];
    unsigned amount = i >> 7 & 31;
    const unsigned kind = i >> 5 & 3;
    if (bit(i, 4)) {  // by a register: the PC is another word on
        if ((i & 15) == kPc)
            value += 4;
        amount = r_[field(i, 8)] & 0xFF;
        if (!amount)
            return value;
    } else if (!amount) {
        if (kind == 0)
            return value;
        if (kind == 3) {  // RRX
            const bool in = std::exchange(carry, bit(value, 0));
            return value >> 1 | (in ? kNegative : 0);
        }
        amount = 32;
    }
    switch (kind) {
    case 0: carry = amount <= 32 && bit(value, 32 - amount); return amount < 32 ? value << amount : 0;
    case 1: carry = amount <= 32 && bit(value, amount - 1); return amount < 32 ? value >> amount : 0;
    case 2:
        amount = std::min(amount, 32u);
        carry = bit(value, amount - 1);
        return static_cast<std::uint32_t>(with_sign(value) >> std::min(amount, 31u));
    default: {
        const std::uint32_t result = std::rotr(value, static_cast<int>(amount & 31));
        carry = bit(result, 31);
        return result;
    }
    }
}

void ArmV5::set_nz(std::uint32_t value) {
    n_ = bit(value, 31);
    z_ = !value;
}

std::uint32_t ArmV5::add(std::uint32_t a, std::uint32_t b, bool carry, bool flags) {
    const std::uint64_t sum = std::uint64_t{a} + b + (carry ? 1 : 0);
    const auto result = static_cast<std::uint32_t>(sum);
    if (flags) {
        set_nz(result);
        c_ = upper(sum);
        v_ = bit(~(a ^ b) & (a ^ result), 31);
    }
    return result;
}

void ArmV5::data_processing(std::uint32_t i, std::uint32_t operand, bool carry) {
    const bool flags = bit(i, 20);
    const unsigned rd = field(i, 12);
    std::uint32_t a = r_[field(i, 16)];
    if (field(i, 16) == kPc) {
        if (bit(i, 25)) {
            a &= ~3u;  // what Thumb code adds to is a word's address; in ARM code it is one
        } else if (bit(i, 4)) {
            a += 4;
        }
    }
    const bool to_pc_with_status = flags && rd == kPc && (i >> 23 & 3) != 2;
    const bool set = flags && !to_pc_with_status;
    std::uint32_t result = 0;
    bool logical = true;
    switch (i >> 21 & 15) {
    case 0:
    case 8: result = a & operand; break;
    case 1:
    case 9: result = a ^ operand; break;
    case 12: result = a | operand; break;
    case 13: result = operand; break;
    case 14: result = a & ~operand; break;
    case 15: result = ~operand; break;
    default: logical = false; break;
    }
    if (logical && set) {
        set_nz(result);
        c_ = carry;
    }
    switch (i >> 21 & 15) {
    case 2:
    case 10: result = add(a, ~operand, true, set); break;
    case 3: result = add(operand, ~a, true, set); break;
    case 4:
    case 11: result = add(a, operand, false, set); break;
    case 5: result = add(a, operand, c_, set); break;
    case 6: result = add(a, ~operand, c_, set); break;
    case 7: result = add(operand, ~a, c_, set); break;
    default: break;
    }
    if ((i >> 23 & 3) == 2)
        return;  // TST, TEQ, CMP and CMN keep nothing else
    if (rd != kPc) {
        r_[rd] = result;
        return;
    }
    if (to_pc_with_status)
        set_cpsr(spsr());
    branch(result);
}

void ArmV5::multiply(std::uint32_t i) {
    const std::uint32_t a = r_[i & 15];
    const std::uint32_t b = r_[field(i, 8)];
    const unsigned high = field(i, 16);
    const unsigned low = field(i, 12);
    cycles_ += kMultiplies;
    if (!bit(i, 23)) {
        if (bit(i, 22)) {
            undefined();
            return;
        }
        const std::uint32_t result = a * b + (bit(i, 21) ? r_[low] : 0);
        r_[high] = result;
        if (bit(i, 20))
            set_nz(result);
        return;
    }
    std::uint64_t result =
        bit(i, 22) ? static_cast<std::uint64_t>(std::int64_t{with_sign(a)} * with_sign(b)) : std::uint64_t{a} * b;
    if (bit(i, 21))
        result += std::uint64_t{r_[high]} << 32 | r_[low];
    r_[low] = static_cast<std::uint32_t>(result);
    r_[high] = upper(result);
    cycles_ += kMultiplies;
    if (bit(i, 20)) {
        n_ = result >> 63;
        z_ = !result;
    }
}

// SMLA, SMLAW, SMULW, SMLAL and SMUL of halves.
void ArmV5::multiply_halves(std::uint32_t i) {
    const std::uint32_t a = r_[i & 15];
    const std::int32_t b = half(r_[field(i, 8)], bit(i, 6));
    const unsigned rd = field(i, 16);
    const std::uint32_t more = r_[field(i, 12)];
    const auto accumulate = [&](std::int64_t product) {  // the sum wraps, and Q remembers that
        const std::int64_t sum = product + with_sign(more);
        q_ |= sum != static_cast<std::int32_t>(sum);
        r_[rd] = static_cast<std::uint32_t>(sum);
    };
    cycles_ += kMultiplies;
    switch (i >> 21 & 3) {
    case 0: accumulate(std::int64_t{half(a, bit(i, 5))} * b); break;
    case 1: {
        const std::int64_t product = std::int64_t{with_sign(a)} * b >> 16;
        if (bit(i, 5)) {
            r_[rd] = static_cast<std::uint32_t>(product);
        } else {
            accumulate(product);
        }
        break;
    }
    case 2: {
        const std::uint64_t sum =
            (std::uint64_t{r_[rd]} << 32 | more) + static_cast<std::uint64_t>(std::int64_t{half(a, bit(i, 5))} * b);
        r_[field(i, 12)] = static_cast<std::uint32_t>(sum);
        r_[rd] = upper(sum);
        break;
    }
    default: r_[rd] = static_cast<std::uint32_t>(half(a, bit(i, 5)) * b); break;
    }
}

std::uint32_t ArmV5::saturated(std::int64_t value) {
    using Limits = std::numeric_limits<std::int32_t>;
    const std::int64_t kept = std::clamp<std::int64_t>(value, Limits::min(), Limits::max());
    q_ |= kept != value;
    return static_cast<std::uint32_t>(kept);
}

// QADD, QSUB, QDADD and QDSUB.
void ArmV5::saturating(std::uint32_t i) {
    std::int64_t b = with_sign(r_[field(i, 16)]);
    if (bit(i, 22))
        b = with_sign(saturated(b * 2));
    const std::int64_t a = with_sign(r_[i & 15]);
    r_[field(i, 12)] = saturated(bit(i, 21) ? a - b : a + b);
}

// What the compares without S stand for.
void ArmV5::miscellaneous(std::uint32_t i) {
    const unsigned op = i >> 21 & 3;
    const unsigned rm = i & 15;
    if (bit(i, 7)) {
        multiply_halves(i);
        return;
    }
    switch (i >> 4 & 7) {
    case 0:
        if (bit(i, 21)) {
            move_to_status(i, r_[rm]);
        } else {
            r_[field(i, 12)] = bit(i, 22) ? spsr() : cpsr();
        }
        return;
    case 1:
        if (op == 1) {
            jump(r_[rm]);
            return;
        }
        if (op == 3) {
            r_[field(i, 12)] = static_cast<std::uint32_t>(std::countl_zero(r_[rm]));
            return;
        }
        break;
    case 3:
        if (op == 1) {
            const std::uint32_t target = r_[rm];
            r_[kLr] = next_;
            jump(target);
            return;
        }
        break;
    case 5: saturating(i); return;
    case 7:
        if (op == 1) {
            stop("guest failure", "a breakpoint instruction");
            return;
        }
        break;
    default: break;
    }
    undefined();
}

void ArmV5::move_to_status(std::uint32_t i, std::uint32_t value) {
    std::uint32_t mask = 0;
    for (unsigned n = 0; n < 4; n++)
        mask |= bit(i, 16 + n) ? 0xFFu << 8 * n : 0;
    if (bit(i, 22)) {
        std::uint32_t& kept = spsr_[bank()];
        kept = (kept & ~mask) | (value & mask);
        return;
    }
    if (mode_ == kUser)
        mask &= 0xFF00'0000;
    mask &= ~kThumb;  // only BX and the like choose that
    set_cpsr((cpsr() & ~mask) | (value & mask));
}

// ---------------------------------------------------------------- loads and stores

void ArmV5::swap(std::uint32_t i) {
    if ((i & 0x00B0'0F00) != 0) {
        undefined();
        return;
    }
    const std::uint32_t address = r_[field(i, 16)];
    const std::uint32_t value = r_[i & 15];
    const bool byte = bit(i, 22);
    const std::uint32_t before = byte ? read(address, 1) : read_word(address);
    if (diag_.stopped())
        return;
    if (byte) {
        write(address, 1, value & 0xFF);
    } else {
        write(address & ~3u, 4, value);
    }
    r_[field(i, 12)] = before;
    cycles_ += 2 * kLoads;
}

void ArmV5::load_store(std::uint32_t i) {
    const unsigned rn = field(i, 16);
    const unsigned rd = field(i, 12);
    bool ignored = false;
    const std::uint32_t offset = bit(i, 25) ? shifted(i, ignored) : i & 0xFFF;
    const std::uint32_t base = rn == kPc ? r_[kPc] & ~3u : r_[rn];
    const std::uint32_t moved = bit(i, 23) ? base + offset : base - offset;
    const std::uint32_t address = bit(i, 24) ? moved : base;
    const bool writes_back = !bit(i, 24) || bit(i, 21);
    const bool byte = bit(i, 22);
    if (bit(i, 20)) {
        const std::uint32_t value = byte ? read(address, 1) : read_word(address);
        if (diag_.stopped())
            return;
        if (writes_back)
            r_[rn] = moved;
        cycles_ += kLoads;
        if (rd == kPc) {
            jump(value);
        } else {
            r_[rd] = value;
        }
        return;
    }
    const std::uint32_t value = rd == kPc ? r_[kPc] + 4 : r_[rd];
    if (byte) {
        write(address, 1, value & 0xFF);
    } else {
        write(address & ~3u, 4, value);
    }
    if (writes_back && !diag_.stopped())
        r_[rn] = moved;
}

void ArmV5::load_store_small(std::uint32_t i) {
    const unsigned rn = field(i, 16);
    const unsigned rd = field(i, 12);
    const std::uint32_t offset = bit(i, 22) ? field(i, 8) << 4 | (i & 15) : r_[i & 15];
    const std::uint32_t base = r_[rn];
    const std::uint32_t moved = bit(i, 23) ? base + offset : base - offset;
    const std::uint32_t address = bit(i, 24) ? moved : base;
    const unsigned kind = i >> 5 & 3;  // 1 a halfword; 2 and 3: a signed byte and halfword, or a pair
    const bool load = bit(i, 20);
    const bool pair = !load && kind != 1;
    if (pair && bit(rd, 0)) {
        undefined();
        return;
    }
    std::uint32_t value = 0;
    std::uint32_t second = 0;
    if (load) {
        value = read(kind == 2 ? address : address & ~1u, kind == 2 ? 1 : 2);
        if (kind != 1)
            value = static_cast<std::uint32_t>(kind == 2 ? static_cast<std::int8_t>(value) : half(value, false));
    } else if (!pair) {
        write(address & ~1u, 2, r_[rd] & 0xFFFF);
    } else if (kind == 2) {
        value = read(address & ~3u, 4);
        second = read((address & ~3u) + 4, 4);
    } else {
        write(address & ~3u, 4, r_[rd]);
        write((address & ~3u) + 4, 4, r_[rd + 1]);
    }
    if (diag_.stopped())
        return;
    if (!bit(i, 24) || bit(i, 21))
        r_[rn] = moved;
    if (load || (pair && kind == 2)) {
        r_[rd] = value;
        cycles_ += kLoads;
    }
    if (pair) {
        cycles_++;
        if (kind == 2)
            r_[rd + 1] = second;
    }
}

void ArmV5::load_store_many(std::uint32_t i) {
    const std::uint32_t list = i & 0xFFFF;
    const auto count = static_cast<unsigned>(std::popcount(list));
    const unsigned rn = field(i, 16);
    const bool load = bit(i, 20);
    const bool upwards = bit(i, 23);
    const std::uint32_t base = r_[rn];
    const std::uint32_t moved = upwards ? base + 4 * count : base - 4 * count;
    if (!count) {
        undefined();
        return;
    }
    // From the lowest register at the lowest address up, whichever way it goes.
    std::uint32_t at = (upwards ? base : moved) & ~3u;
    if (bit(i, 24) == upwards)
        at += 4;
    const bool with_pc = bit(list, kPc);
    const bool status = bit(i, 22) && load && with_pc;
    const bool of_user = bit(i, 22) && !status;
    std::uint32_t target = 0;
    if (load && bit(i, 21))
        r_[rn] = moved;  // a base that is loaded too stays as loaded
    for (unsigned n = 0; n < 16; n++) {
        if (!bit(list, n))
            continue;
        std::uint32_t& reg = of_user ? user_reg(n) : r_[n];
        if (!load) {
            write(at, 4, n == kPc ? r_[kPc] + 4 : reg);
        } else if (n == kPc) {
            target = read(at, 4);
        } else {
            reg = read(at, 4);
        }
        if (diag_.stopped())
            return;
        at += 4;
    }
    cycles_ += count - 1 + (load ? kLoads : 0);
    if (!load && bit(i, 21))
        r_[rn] = moved;
    if (!with_pc || !load)
        return;
    if (status) {
        set_cpsr(spsr());
        branch(target);
    } else {
        jump(target);
    }
}

// ---------------------------------------------------------------- the system control coprocessor

void ArmV5::coprocessor(std::uint32_t i) {
    if ((i & 0x0F00'0F10) != 0x0E00'0F10 || mode_ == kUser) {
        undefined();
        return;
    }
    const unsigned first = i >> 21 & 7;
    const unsigned second = i >> 5 & 7;
    const unsigned rd = field(i, 12);
    const unsigned crn = field(i, 16);
    const unsigned crm = i & 15;
    const bool reads = bit(i, 20);
    if (crn == 1 && !first && !crm &&
        !second) {  // the control register: of what it switches, only the vectors are here
        if (reads) {
            r_[rd] = control_;
        } else {
            control_ = r_[rd];
        }
    } else if (crn == 7 && !first && !reads) {
        asleep_ = crm == 0 && second == 4;  // wait for an interrupt; the others clean and empty caches
    } else {
        stop("unmodelled system register", "p15, " + std::to_string(first) + ", c" + std::to_string(crn) + ", c" +
                                               std::to_string(crm) + ", " + std::to_string(second) +
                                               (reads ? " read" : " written"));
    }
}

}  // namespace vitaemu
