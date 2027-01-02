#include "cpu/mcs51/mcs51.h"

#include <bit>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "common/numbers.h"

namespace vitaemu {

namespace {
// The processor's own special function registers, and the port that @R0 and @R1 take their upper half from
enum Special : std::uint8_t {
    kSp = 0x81,
    kDpl = 0x82,
    kDph = 0x83,
    kPcon = 0x87,
    kPort2 = 0xA0,
    kPsw = 0xD0,
    kAcc = 0xE0,
    kB = 0xF0,
};

constexpr std::uint8_t kFirstSpecial = 0x80;

// Machine cycles, in the order of the manual's table: the row is the upper half of the instruction
constexpr std::array<std::string_view, 16> kCycles = {
    "1221111111111111", "2221111111111111", "2221111111111111", "2221111111111111",
    "2212111111111111", "2212111111111111", "2212111111111111", "2222121111111111",
    "2222422222222222", "2222111111111111", "2212412222222222", "2211222222222222",
    "2211111111111111", "2211121122222222", "2222111111111111", "2222111111111111",
};

constexpr unsigned cycles_of(std::uint8_t op) { return static_cast<unsigned>(kCycles.at(op >> 4)[op & 0xF] - '0'); }

constexpr unsigned kCallCycles = 2;  // what entering an interrupt takes

constexpr std::uint8_t low(std::uint16_t value) { return static_cast<std::uint8_t>(value); }
constexpr std::uint8_t high(std::uint16_t value) { return static_cast<std::uint8_t>(value >> 8); }
constexpr std::uint16_t both(std::uint8_t high, std::uint8_t low) {
    return static_cast<std::uint16_t>(high << 8 | low);
}
}  // namespace

Mcs51::Mcs51(ByteSpan program, Device& around, Diagnostics& diagnostics)
    : program_(program), around_(around), diag_(diagnostics) {
    if (program.size() != kProgramSize)
        throw std::logic_error("an 8051 has 64 KiB of program memory");
}

void Mcs51::set_irq(unsigned /*line*/, bool /*level*/) {
    throw std::logic_error("an 8051's interrupts come from its controller");
}

void Mcs51::reset() {
    pc_ = dptr_ = 0;
    a_ = b_ = psw_ = power_ = 0;
    sp_ = 7;
    serving_ = 0;
    hold_ = false;
    now_ = 0;
}

std::uint8_t Mcs51::psw() const { return static_cast<std::uint8_t>((psw_ & ~kParity) | (std::popcount(a_) & 1)); }

RunResult Mcs51::run(std::uint64_t max_cycles) {
    const std::uint64_t begin = now_;
    do {
        if (!std::exchange(hold_, false) && take_interrupt())
            continue;
        if (sleeping())
            return {now_ - begin, StopReason::Sleep};
        step();
    } while (now_ - begin < max_cycles && !diag_.stopped());
    return {now_ - begin, diag_.stopped() ? StopReason::Fault : StopReason::Budget};
}

bool Mcs51::take_interrupt() {
    const auto request = interrupts_ ? interrupts_->highest() : std::nullopt;
    if (!request || serving_ >> request->level)
        return false;
    interrupts_->accept(request->vector);
    power_ &= static_cast<std::uint8_t>(~kIdle);
    serving_ |= static_cast<std::uint8_t>(1u << request->level);
    call(request->vector);
    now_ += kCallCycles;
    return true;
}

void Mcs51::step() {
    at_ = pc_;
    const std::uint8_t op = fetch();
    now_ += cycles_of(op);
    execute(op);
}

void Mcs51::fail(const char* kind, const std::string& detail) {
    diag_.set_pc(at_);
    diag_.stop(kind, detail);
}

// ---------------------------------------------------------------- operands

std::uint16_t Mcs51::fetch16() {
    const std::uint8_t upper = fetch();
    return both(upper, fetch());
}

Mcs51::Place Mcs51::operand(std::uint8_t op) {
    const unsigned column = op & 0xF;
    if (column == 5)
        return direct();
    return {column < 8 ? r(column & 1) : static_cast<std::uint8_t>((psw_ & 0x18) + (column & 7))};
}

std::uint8_t Mcs51::source(std::uint8_t op) { return (op & 0xF) == 4 ? fetch() : get(operand(op)); }

std::uint8_t Mcs51::get(Place place) {
    return place.direct && place.at >= kFirstSpecial ? special(place.at) : ram_[place.at];
}

void Mcs51::put(Place place, std::uint8_t value) {
    if (place.direct && place.at >= kFirstSpecial) {
        set_special(place.at, value);
    } else {
        ram_[place.at] = value;
    }
}

std::uint8_t Mcs51::special(std::uint8_t at) {
    switch (at) {
    case kSp: return sp_;
    case kDpl: return low(dptr_);
    case kDph: return high(dptr_);
    case kPcon: return power_;
    case kPsw: return psw();
    case kAcc: return a_;
    case kB: return b_;
    default: return outside(kSpecial + at);
    }
}

void Mcs51::set_special(std::uint8_t at, std::uint8_t value) {
    switch (at) {
    case kSp: sp_ = value; return;
    case kDpl: dptr_ = both(high(dptr_), value); return;
    case kDph: dptr_ = both(value, low(dptr_)); return;
    case kPcon:
        power_ = value;
        if (value & kPowerDown)
            fail("unsupported instruction", "8051: its clock stopped");
        return;
    case kPsw: psw_ = value; return;
    case kAcc: a_ = value; return;
    case kB: b_ = value; return;
    default: set_outside(kSpecial + at, value); return;
    }
}

std::uint8_t Mcs51::outside(Addr address) {
    diag_.set_pc(at_);
    try {
        return static_cast<std::uint8_t>(around_.read(address, 1));
    } catch (const UnmappedOffset&) {
        fail("unmapped access", "8051: read of " + hex_digits(address));
        return 0;
    }
}

void Mcs51::set_outside(Addr address, std::uint8_t value) {
    diag_.set_pc(at_);
    try {
        around_.write(address, 1, value);
    } catch (const UnmappedOffset&) {
        fail("unmapped access", "8051: write to " + hex_digits(address));
    }
}

std::uint16_t Mcs51::page_address(unsigned n) { return both(special(kPort2), r(n)); }

// Bits 0 to 7F are those of the bytes 20 to 2F; above, those of the special function registers that 8 divides.
Mcs51::Bit Mcs51::bit() {
    const std::uint8_t n = fetch();
    const auto byte = static_cast<std::uint8_t>(n < kFirstSpecial ? 0x20 + n / 8 : n & 0xF8);
    return {{byte, true}, static_cast<std::uint8_t>(1u << (n & 7))};
}

void Mcs51::change(Bit bit, bool value) {
    const std::uint8_t byte = get(bit.byte);
    put(bit.byte, static_cast<std::uint8_t>(value ? byte | bit.mask : byte & ~bit.mask));
}

// ---------------------------------------------------------------- arithmetic

void Mcs51::add(std::uint8_t value, bool carry) {
    const unsigned sum = a_ + value + carry;
    set_flag(kHalf, (a_ & 0xF) + (value & 0xF) + carry > 0xF);
    set_flag(kOverflow, ~(a_ ^ value) & (a_ ^ sum) & 0x80);
    set_flag(kCarry, sum > 0xFF);
    a_ = static_cast<std::uint8_t>(sum);
}

void Mcs51::subtract(std::uint8_t value) {
    const bool borrow = flag(kCarry);
    const unsigned difference = a_ - value - borrow;
    set_flag(kHalf, (a_ & 0xFu) < (value & 0xFu) + borrow);
    set_flag(kOverflow, (a_ ^ value) & (a_ ^ difference) & 0x80);
    set_flag(kCarry, difference > 0xFF);
    a_ = static_cast<std::uint8_t>(difference);
}

// After an addition of two numbers with a decimal digit in each half. It can set the carry and never clears it.
void Mcs51::adjust() {
    unsigned value = a_;
    if ((value & 0xF) > 9 || flag(kHalf))
        value += 6;
    if (value > 0x9F || flag(kCarry))
        value += 0x60;
    if (value > 0xFF)
        set_flag(kCarry, true);
    a_ = static_cast<std::uint8_t>(value);
}

void Mcs51::multiply() {
    const unsigned product = a_ * b_;
    set_flag(kCarry, false);
    set_flag(kOverflow, product > 0xFF);
    a_ = static_cast<std::uint8_t>(product);
    b_ = static_cast<std::uint8_t>(product >> 8);
}

void Mcs51::divide() {
    if (!b_) {
        fail("unsupported instruction", "8051: a division by 0, whose result the manual does not give");
        return;
    }
    set_flag(kCarry, false);
    set_flag(kOverflow, false);
    const std::uint8_t divisor = b_;
    b_ = a_ % divisor;
    a_ /= divisor;
}

// ---------------------------------------------------------------- instructions

void Mcs51::call(std::uint16_t target) {
    push(low(pc_));
    push(high(pc_));
    pc_ = target;
}

void Mcs51::come_back() {
    const std::uint8_t upper = pop();
    pc_ = both(upper, pop());
}

void Mcs51::branch(bool when) {
    const auto distance = static_cast<std::int8_t>(fetch());
    if (when)
        pc_ = static_cast<std::uint16_t>(pc_ + distance);
}

void Mcs51::execute(std::uint8_t op) {
    switch (op & 0xF) {
    case 0x0: elsewhere(op); return;
    case 0x1: {  // AJMP and ACALL: within 2 KiB
        const std::uint8_t lower = fetch();
        const auto target = static_cast<std::uint16_t>((pc_ & 0xF800) | (op & 0xE0) << 3 | lower);
        if (op & 0x10) {
            call(target);
        } else {
            pc_ = target;
        }
        return;
    }
    case 0x2:
    case 0x3:
        if (op >= 0x40 && op < 0x70) {
            on_direct(op);
        } else if ((op & 0xF) == 2 && op >= 0x70 && op < 0xE0) {
            on_bit(op);
        } else {
            elsewhere(op);
        }
        return;
    default: with_operand(op); return;
    }
}

// ORL, ANL and XRL with their result in a direct address
void Mcs51::on_direct(std::uint8_t op) {
    const Place place = direct();
    const std::uint8_t value = op & 1 ? fetch() : a_;
    const std::uint8_t before = get(place);
    switch (op >> 4) {
    case 0x4: put(place, before | value); return;
    case 0x5: put(place, before & value); return;
    default: put(place, before ^ value); return;
    }
}

void Mcs51::on_bit(std::uint8_t op) {
    const Bit n = bit();
    switch (op) {
    case 0x72: set_flag(kCarry, test(n) || flag(kCarry)); return;  // ORL C, bit
    case 0x82: set_flag(kCarry, test(n) && flag(kCarry)); return;  // ANL C, bit
    case 0x92: change(n, flag(kCarry)); return;                    // MOV bit, C
    case 0xA2: set_flag(kCarry, test(n)); return;                  // MOV C, bit
    case 0xB2: change(n, !test(n)); return;                        // CPL
    case 0xC2: change(n, false); return;                           // CLR
    default: change(n, true); return;                              // SETB
    }
}

void Mcs51::elsewhere(std::uint8_t op) {
    switch (op) {
    case 0x00: return;                   // NOP
    case 0x02: pc_ = fetch16(); return;  // LJMP
    case 0x12: {                         // LCALL
        const std::uint16_t target = fetch16();
        call(target);
        return;
    }
    case 0x22: come_back(); return;  // RET
    case 0x32:                       // RETI
        come_back();
        serving_ &= static_cast<std::uint8_t>(~std::bit_floor(serving_));
        hold_ = true;
        return;
    case 0x73: pc_ = static_cast<std::uint16_t>(a_ + dptr_); return;  // JMP @A+DPTR

    case 0x10: {  // JBC
        const Bit n = bit();
        const bool set = test(n);
        if (set)
            change(n, false);
        branch(set);
        return;
    }
    case 0x20: {  // JB
        const Bit n = bit();
        branch(test(n));
        return;
    }
    case 0x30: {  // JNB
        const Bit n = bit();
        branch(!test(n));
        return;
    }
    case 0x40: branch(flag(kCarry)); return;
    case 0x50: branch(!flag(kCarry)); return;
    case 0x60: branch(!a_); return;
    case 0x70: branch(a_); return;
    case 0x80: branch(true); return;

    case 0x03: a_ = std::rotr(a_, 1); return;
    case 0x23: a_ = std::rotl(a_, 1); return;
    case 0x13: {  // RRC
        const bool out = a_ & 1;
        a_ = static_cast<std::uint8_t>(a_ >> 1 | (flag(kCarry) ? 0x80 : 0));
        set_flag(kCarry, out);
        return;
    }
    case 0x33: {  // RLC
        const bool out = a_ & 0x80;
        a_ = static_cast<std::uint8_t>(a_ << 1 | (flag(kCarry) ? 1 : 0));
        set_flag(kCarry, out);
        return;
    }
    case 0xB3: set_flag(kCarry, !flag(kCarry)); return;
    case 0xC3: set_flag(kCarry, false); return;
    case 0xD3: set_flag(kCarry, true); return;
    case 0xA0: set_flag(kCarry, !test(bit()) || flag(kCarry)); return;  // ORL C, /bit
    case 0xB0: set_flag(kCarry, !test(bit()) && flag(kCarry)); return;  // ANL C, /bit

    case 0x90: dptr_ = fetch16(); return;
    case 0xA3: dptr_++; return;
    case 0x83: a_ = program_[static_cast<std::uint16_t>(a_ + pc_)]; return;    // MOVC A, @A+PC
    case 0x93: a_ = program_[static_cast<std::uint16_t>(a_ + dptr_)]; return;  // MOVC A, @A+DPTR
    case 0xC0: {                                                               // PUSH
        const std::uint8_t value = get(direct());
        push(value);
        return;
    }
    case 0xD0: {  // POP
        const Place place = direct();
        put(place, pop());
        return;
    }
    case 0xE0: a_ = outside(dptr_); return;  // MOVX
    case 0xE2:
    case 0xE3: a_ = outside(page_address(op & 1)); return;
    case 0xF0: set_outside(dptr_, a_); return;
    default: set_outside(page_address(op & 1), a_); return;  // F2 and F3
    }
}

void Mcs51::with_operand(std::uint8_t op) {
    const unsigned column = op & 0xF;
    switch (op >> 4) {
    case 0x0:    // INC
    case 0x1: {  // DEC
        const std::uint8_t by = op & 0x10 ? 0xFF : 1;
        if (column == 4) {
            a_ += by;
            return;
        }
        const Place place = operand(op);
        put(place, static_cast<std::uint8_t>(get(place) + by));
        return;
    }
    case 0x2: add(source(op), false); return;
    case 0x3: {
        const std::uint8_t value = source(op);
        add(value, flag(kCarry));
        return;
    }
    case 0x4: a_ |= source(op); return;
    case 0x5: a_ &= source(op); return;
    case 0x6: a_ ^= source(op); return;
    case 0x7: {  // MOV, of what follows
        if (column == 4) {
            a_ = fetch();
            return;
        }
        const Place place = operand(op);
        put(place, fetch());
        return;
    }
    case 0x8: {  // MOV to a direct address
        if (column == 4) {
            divide();
            return;
        }
        const std::uint8_t value = get(operand(op));
        put(direct(), value);
        return;
    }
    case 0x9: subtract(source(op)); return;
    case 0xA: {  // MOV from a direct address
        if (column == 4) {
            multiply();
            return;
        }
        if (column == 5) {
            fail("unsupported instruction", "8051: A5, which the manual leaves out");
            return;
        }
        const Place place = operand(op);
        put(place, get(direct()));
        return;
    }
    case 0xB: {  // CJNE: A with what follows or what a direct address has; the others with what follows
        const bool with_a = column < 6;
        const std::uint8_t left = with_a ? a_ : get(operand(op));
        const std::uint8_t right = with_a ? source(op) : fetch();
        set_flag(kCarry, left < right);
        branch(left != right);
        return;
    }
    case 0xC: {  // SWAP and XCH
        if (column == 4) {
            a_ = std::rotl(a_, 4);
            return;
        }
        const Place place = operand(op);
        const std::uint8_t value = get(place);
        put(place, a_);
        a_ = value;
        return;
    }
    case 0xD: {  // DA, XCHD and DJNZ
        if (column == 4) {
            adjust();
            return;
        }
        const Place place = operand(op);
        const std::uint8_t value = get(place);
        if (column == 6 || column == 7) {
            put(place, static_cast<std::uint8_t>((value & 0xF0) | (a_ & 0x0F)));
            a_ = static_cast<std::uint8_t>((a_ & 0xF0) | (value & 0x0F));
            return;
        }
        put(place, static_cast<std::uint8_t>(value - 1));
        branch(value != 1);
        return;
    }
    case 0xE: a_ = column == 4 ? 0 : get(operand(op)); return;
    default:  // CPL and MOV from A
        if (column == 4) {
            a_ = static_cast<std::uint8_t>(~a_);
        } else {
            put(operand(op), a_);
        }
        return;
    }
}

}  // namespace vitaemu
