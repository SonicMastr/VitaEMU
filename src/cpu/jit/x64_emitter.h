// Writes x86-64 machine code: only the instructions that the translators in here use.
// Forms are named as in the processor's manuals, destination first; a 32-bit result clears the
// upper half of its register. Jumps are 32-bit ones, which can be set later (Label, set_jump).
// Where the PC is an ARM64 one the same class is another: arm64_emitter.h.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <vector>

namespace vitaemu::x64 {

enum Reg : std::uint8_t {
    rax = 0,
    rcx = 1,
    rdx = 2,
    rbx = 3,
    rsp = 4,
    rbp = 5,
    rsi = 6,
    rdi = 7,
    r8 = 8,
    r9 = 9,
    r10 = 10,
    r11 = 11,
    r12 = 12,
    r13 = 13,
    r14 = 14,
    r15 = 15,
    none = 0xFF
};
enum Xmm : std::uint8_t {
    xmm0,
    xmm1,
    xmm2,
    xmm3,
    xmm4,
    xmm5,
    xmm6,
    xmm7,
    xmm8,
    xmm9,
    xmm10,
    xmm11,
    xmm12,
    xmm13,
    xmm14,
    xmm15
};
// Conditions, as they are in the instructions.
enum class If : std::uint8_t {
    Overflow,
    NoOverflow,
    Below,
    NotBelow,
    Equal,
    NotEqual,
    NotAbove,
    Above,
    Sign,
    NoSign,
    Parity,
    NoParity,
    Less,
    NotLess,
    NotGreater,
    Greater
};
constexpr If opposite(If c) { return static_cast<If>(static_cast<std::uint8_t>(c) ^ 1); }

struct Mem {
    Reg base;
    std::int32_t disp = 0;
    Reg index = none;        // not rsp
    std::uint8_t scale = 0;  // 0 to 3: times 1, 2, 4, 8
};

// Numbered as the first operand of their short forms.
enum class Alu : std::uint8_t { Add, Or, Adc, Sbb, And, Sub, Xor, Cmp };
enum class Shift : std::uint8_t { Rol = 0, Ror = 1, Shl = 4, Shr = 5, Sar = 7 };
}  // namespace vitaemu::x64

#if defined(__aarch64__) || defined(_M_ARM64)
#include "cpu/jit/arm64_emitter.h"
#else

namespace vitaemu::x64 {
class Emitter {
public:
    // Too little room throws OutOfRoom: whoever writes begins anew with more.
    struct OutOfRoom : std::runtime_error {
        OutOfRoom() : std::runtime_error("no room for translated code") {}
    };
    Emitter(std::uint8_t* at, std::uint8_t* end) : at_(at), end_(end) {}

    std::uint8_t* here() const { return at_; }

    // ---- moves
    void mov(Reg to, Reg from) {
        if (to != from)
            rr(false, 0x8B, to, from);
    }
    void mov64(Reg to, Reg from) {
        if (to != from)
            rr(true, 0x8B, to, from);
    }
    void mov(Reg to, std::uint32_t v) {
        if (v == 0) {
            alu(Alu::Xor, to, to);
            return;
        }
        keep(to, v);
    }
    void keep(Reg to, std::uint32_t v) {  // the same without a change of the flags
        rex(false, 0, 0, to);
        byte(0xB8 | (to & 7));
        word(v);
    }
    void mov64(Reg to, std::uint64_t v) {
        if (v <= 0xFFFFFFFF) {
            keep(to, static_cast<std::uint32_t>(v));
            return;
        }
        rex(true, 0, 0, to);
        byte(0xB8 | (to & 7));
        put(v);
    }
    void address(Reg to, const void* p) { mov64(to, reinterpret_cast<std::uint64_t>(p)); }
    void load(Reg to, Mem m) { rm(0, false, {0x8B}, to, m); }
    void load64(Reg to, Mem m) { rm(0, true, {0x8B}, to, m); }
    void load8(Reg to, Mem m) { rm(0, false, {0x0F, 0xB6}, to, m); }
    void load16(Reg to, Mem m) { rm(0, false, {0x0F, 0xB7}, to, m); }
    void load8s(Reg to, Mem m) { rm(0, false, {0x0F, 0xBE}, to, m); }
    void load16s(Reg to, Mem m) { rm(0, false, {0x0F, 0xBF}, to, m); }
    void load32s(Reg to, Mem m) { rm(0, true, {0x63}, to, m); }  // to 64 bits
    void store(Mem m, Reg from) { rm(0, false, {0x89}, from, m); }
    void store64(Mem m, Reg from) { rm(0, true, {0x89}, from, m); }
    void store16(Mem m, Reg from) { rm(0x66, false, {0x89}, from, m); }
    void store8(Mem m, Reg from) { rm(0, false, {0x88}, from, m, from >= rsp); }
    void store(Mem m, std::uint32_t v) {
        rm(0, false, {0xC7}, rax, m, false, 4);
        word(v);
    }
    void store8(Mem m, std::uint8_t v) {
        rm(0, false, {0xC6}, rax, m, false, 1);
        byte(v);
    }
    void lea(Reg to, Mem m) { rm(0, false, {0x8D}, to, m); }
    void lea64(Reg to, Mem m) { rm(0, true, {0x8D}, to, m); }
    void zero8(Reg to, Reg from) { rr(false, 0x0FB6, to, from, from >= rsp); }
    void zero16(Reg to, Reg from) { rr(false, 0x0FB7, to, from); }
    void sign8(Reg to, Reg from) { rr(false, 0x0FBE, to, from, from >= rsp); }
    void sign16(Reg to, Reg from) { rr(false, 0x0FBF, to, from); }
    void sign32(Reg to, Reg from) { rr(true, 0x63, to, from); }  // to 64 bits
    void swap(Reg a, Reg b) { rr(false, 0x87, a, b); }  // NOLINT(bugprone-exception-escape): XCHG, which needs room

    // ---- arithmetic
    void alu(Alu op, Reg to, Reg from) { rr(false, 0x03 | static_cast<unsigned>(op) << 3, to, from); }
    void alu64(Alu op, Reg to, Reg from) { rr(true, 0x03 | static_cast<unsigned>(op) << 3, to, from); }
    void alu(Alu op, Reg to, Mem m) {
        rm(0, false, {static_cast<std::uint8_t>(0x03 | static_cast<unsigned>(op) << 3)}, to, m);
    }
    void alu64(Alu op, Reg to, Mem m) {
        rm(0, true, {static_cast<std::uint8_t>(0x03 | static_cast<unsigned>(op) << 3)}, to, m);
    }
    void alu(Alu op, Mem m, Reg from) {
        rm(0, false, {static_cast<std::uint8_t>(0x01 | static_cast<unsigned>(op) << 3)}, from, m);
    }
    void alu(Alu op, Reg to, std::uint32_t v) { alu_number(false, op, to, v); }
    void alu64(Alu op, Reg to, std::int32_t v) { alu_number(true, op, to, static_cast<std::uint32_t>(v)); }
    void alu(Alu op, Mem m, std::uint32_t v) {
        const bool small = static_cast<std::int32_t>(v) == static_cast<std::int8_t>(v);
        rm(0, false, {static_cast<std::uint8_t>(small ? 0x83 : 0x81)}, static_cast<Reg>(op), m, false, small ? 1 : 4);
        if (small) {
            byte(static_cast<std::uint8_t>(v));
        } else {
            word(v);
        }
    }
    // On the lowest 8 or 16 bits, for their flags; the rest of `to` is nobody's business.
    void alu8(Alu op, Reg to, Reg from) {
        rr(false, 0x02 | static_cast<unsigned>(op) << 3, to, from, to >= rsp || from >= rsp);
    }
    void alu8(Alu op, Reg to, std::uint32_t v) {
        rr(false, 0x80, static_cast<Reg>(op), to, to >= rsp);
        byte(v & 0xFF);
    }
    void alu16(Alu op, Reg to, Reg from) {
        byte(0x66);
        alu(op, to, from);
    }
    void bit_test(Reg r, unsigned bit) {
        rr(false, 0x0FBA, rsp, r);
        byte(bit);
    }  // into the carry flag
    // After alu8 or alu16, as LAHF has them: sign, zero, 0, half carry, 0, parity, 1, carry. Those not wanted may be
    // anything.
    void flags_into_eax(std::uint32_t /*wanted*/ = 0xFF) {
        byte(0x9F);
        rr(false, 0x0FB6, rax, rsp);
    }
    void carry_on() { byte(0xF9); }
    void test(Reg a, Reg b) { rr(false, 0x85, b, a); }
    void test64(Reg a, Reg b) { rr(true, 0x85, b, a); }
    void test(Reg a, std::uint32_t v) {
        rr(false, 0xF7, rax, a);
        word(v);
    }
    void test(Mem m, std::uint32_t v) {
        rm(0, false, {0xF7}, rax, m, false, 4);
        word(v);
    }
    void neg(Reg r) { rr(false, 0xF7, rbx, r); }
    void neg64(Reg r) { rr(true, 0xF7, rbx, r); }
    void invert(Reg r) { rr(false, 0xF7, rdx, r); }
    void imul(Reg to, Reg from) { rr(false, 0x0FAF, to, from); }
    void imul64(Reg to, Reg from) { rr(true, 0x0FAF, to, from); }
    void mul64(Reg by) { rr(true, 0xF7, rsp, by); }    // rdx:rax = rax * by
    void divide(Reg by) { rr(false, 0xF7, rsi, by); }  // eax, edx = edx:eax / by, and what is left
    void divide_signed(Reg by) { rr(false, 0xF7, rdi, by); }
    void sign_into_edx() { byte(0x99); }
    void shift(Shift op, Reg r, unsigned by) { shift_by(false, op, r, by); }
    void shift64(Shift op, Reg r, unsigned by) { shift_by(true, op, r, by); }
    void shift_cl(Shift op, Reg r) { rr(false, 0xD3, static_cast<Reg>(op), r); }
    void shift64_cl(Shift op, Reg r) { rr(true, 0xD3, static_cast<Reg>(op), r); }
    void shift_in_cl(Reg r, Reg from) { rr(true, 0x0FA5, from, r); }     // 64 bits to the left, those of `from` follow
    void highest_bit(Reg to, Reg from) { rr(false, 0x0FBD, to, from); }  // bsr: from 0 only the zero flag
    void set(If c, Reg r) { rr(false, 0x0F90 | static_cast<unsigned>(c), rax, r, r >= rsp); }
    void move_if(If c, Reg to, Reg from) { rr(false, 0x0F40 | static_cast<unsigned>(c), to, from); }

    // ---- control
    void push(Reg r) {
        rex(false, 0, 0, r);
        byte(0x50 | (r & 7));
    }
    void pop(Reg r) {
        rex(false, 0, 0, r);
        byte(0x58 | (r & 7));
    }
    void ret() { byte(0xC3); }
    void call(Reg r) { rr(false, 0xFF, rdx, r); }
    void jump(Reg r) { rr(false, 0xFF, rsp, r); }
    void jump(Mem m) { rm(0, false, {0xFF}, rsp, m); }
    void trap() { byte(0xCC); }

    // A place that jumps go to, known now or later.
    struct Label {
        std::uint8_t* at = nullptr;
        std::vector<std::uint8_t*> waiting;  // the numbers of jumps
    };
    void bind(Label& l) {
        l.at = at_;
        for (std::uint8_t* n : l.waiting)
            set_jump(n, at_);
        l.waiting.clear();
    }
    // The result is where the jump keeps its distance: for set_jump.
    std::uint8_t* jump(Label& l) {
        byte(0xE9);
        return distance(l);
    }
    std::uint8_t* jump(If c, Label& l) {
        byte(0x0F);
        byte(0x80 | static_cast<unsigned>(c));
        return distance(l);
    }
    std::uint8_t* call(Label& l) {
        byte(0xE8);
        return distance(l);
    }
    std::uint8_t* jump_to(const std::uint8_t* to) {
        byte(0xE9);
        return distance(to);
    }
    std::uint8_t* jump_to(If c, const std::uint8_t* to) {
        byte(0x0F);
        byte(0x80 | static_cast<unsigned>(c));
        return distance(to);
    }
    std::uint8_t* call_to(const std::uint8_t* to) {
        byte(0xE8);
        return distance(to);
    }
    std::uint8_t* jump_next() { return jump_to(at_ + 5); }  // to what follows, until it is set
    static void set_jump(std::uint8_t* number, const std::uint8_t* to) {
        const auto d = static_cast<std::int32_t>(to - (number + 4));
        std::memcpy(number, &d, 4);
    }
    // cmp with a number that set_number() says later.
    std::uint8_t* compare_later(Reg r) {
        alu(Alu::Cmp, r, 0x7FFFFFFFu);
        return at_ - 4;
    }
    static void set_number(std::uint8_t* n, std::uint32_t v) { std::memcpy(n, &v, 4); }
    // Any function of the program; it may change what the calling convention lets it.
    void call(const void* function) {
        address(rax, function);
        call(rax);
    }

    // ---- vectors: any instruction 66/F2/F3 0F [38|3A] op with a register and a register or memory
    void vector(std::uint8_t prefix, std::uint32_t op, Xmm to, Xmm from) {
        lead(prefix, false, op, to, 0, from);
        byte(0xC0 | (to & 7) << 3 | (from & 7));
    }
    void vector(std::uint8_t prefix, std::uint32_t op, Xmm to, Xmm from, std::uint8_t number) {
        vector(prefix, op, to, from);
        byte(number);
    }
    void vector(std::uint8_t prefix, std::uint32_t op, Xmm to, Mem m) {
        lead(prefix, false, op, to, m.index == none ? 0 : m.index, m.base);
        operand(to, m);
    }
    // Shifts by a number: 66 0F 71 to 73, whose first operand says which.
    void vector_shift(std::uint8_t op, unsigned which, Xmm r, std::uint8_t by) {
        lead(0x66, false, 0x0F00u | op, 0, 0, r);
        byte(0xC0 | which << 3 | (r & 7));
        byte(by);
    }
    // ---- the same for registers of 256 bits, with an operand more, which is xmm0 where there is none (VEX)
    struct Wide {
        std::uint8_t prefix;
        std::uint32_t op;
        bool w = false;
    };
    void wide(Wide i, unsigned to, unsigned first, Xmm second, bool half = false) {
        vex(i, to, first, 0, second, half);
        byte(0xC0 | (to & 7) << 3 | (second & 7));
    }
    void wide(Wide i, unsigned to, unsigned first, Mem second, bool half = false) {
        vex(i, to, first, second.index == none ? 0 : second.index, second.base, half);
        operand(to, second);
    }
    // Eight words from base + 4 * index, for which mask has to be all ones; it is 0 then. Three different registers.
    void gather(Xmm to, Reg base, Xmm index, Xmm mask) {
        vex({0x66, 0x0F'3890}, to, mask, index, base, false);
        byte((to & 7) << 3 | 4);
        byte(2 << 6 | (index & 7) << 3 | (base & 7));
    }
    // ---- the same for registers of 512 bits, of which there are 32 (EVEX). Of the eight for masks 0 stands for none.
    // clears: what a mask leaves out becomes 0, and does not stay what it was.
    void widest(Wide i, unsigned to, unsigned first, unsigned second, unsigned mask = 0, bool clears = false) {
        evex(i, to, first, second >> 1, second, mask, clears);
        byte(0xC0 | (to & 7) << 3 | (second & 7));
    }
    void widest(Wide i, unsigned to, unsigned first, Mem second, unsigned mask = 0, bool clears = false) {
        evex(i, to, first, second.index == none ? 0 : second.index, second.base, mask, clears);
        operand(to, second, 64);  // which is all of 64 bytes
    }
    // Sixteen words from base + 4 * index, of those that mask has ones for; it is 0 then. Two different registers.
    void gather_widest(unsigned to, Reg base, unsigned index, unsigned mask) {
        evex({0x66, 0x0F'3890}, to, index & 16, index, base, mask, false);
        byte((to & 7) << 3 | 4);
        byte(2 << 6 | (index & 7) << 3 | (base & 7));
    }
    void end_wide() {
        byte(0xC5);
        byte(0xF8);
        byte(0x77);
    }  // vzeroupper: before other code goes on

    void load64(Xmm to, Mem m) { vector(0xF3, 0x0F7E, to, m); }  // the upper half becomes 0
    void store64(Mem m, Xmm from) { vector(0x66, 0x0FD6, from, m); }
    void load128(Xmm to, Mem m) { vector(0xF3, 0x0F6F, to, m); }
    void store128(Mem m, Xmm from) { vector(0xF3, 0x0F7F, from, m); }
    void copy(Xmm to, Xmm from) {
        if (to != from)
            vector(0x66, 0x0F6F, to, from);
    }
    void mov64(Xmm to, Reg from) {
        lead(0x66, true, 0x0F6E, to, 0, from);
        byte(0xC0 | (to & 7) << 3 | (from & 7));
    }
    void mov64(Reg to, Xmm from) {
        lead(0x66, true, 0x0F7E, from, 0, to);
        byte(0xC0 | (from & 7) << 3 | (to & 7));
    }
    void mov(Xmm to, Reg from) {
        lead(0x66, false, 0x0F6E, to, 0, from);
        byte(0xC0 | (to & 7) << 3 | (from & 7));
    }
    void mov(Reg to, Xmm from) {
        lead(0x66, false, 0x0F7E, from, 0, to);
        byte(0xC0 | (from & 7) << 3 | (to & 7));
    }
    void signs32(Reg to, Xmm from) {
        lead(0, false, 0x0F50, to, 0, from);
        byte(0xC0 | (to & 7) << 3 | (from & 7));
    }  // movmskps
    void signs(Reg to, Xmm from) {
        lead(0x66, false, 0x0FD7, to, 0, from);
        byte(0xC0 | (to & 7) << 3 | (from & 7));
    }  // pmovmskb

    void byte(std::uint32_t b) {
        if (at_ >= end_)
            throw OutOfRoom();
        *at_++ = static_cast<std::uint8_t>(b);
    }
    void word(std::uint32_t v) { put(v); }
    template <class T>
    void put(T v) {
        if (end_ - at_ < static_cast<std::ptrdiff_t>(sizeof v))
            throw OutOfRoom();
        std::memcpy(at_, &v, sizeof v);
        at_ += sizeof v;
    }
    void align(unsigned to) {
        while (reinterpret_cast<std::uintptr_t>(at_) % to)
            byte(0xCC);
    }

private:
    void rex(bool wide, unsigned reg, unsigned index, unsigned base, bool always = false) {
        const unsigned v = (wide ? 8u : 0u) | (reg >> 3 & 1) << 2 | (index >> 3 & 1) << 1 | (base >> 3 & 1);
        if (v || always)
            byte(0x40 | v);
    }
    void opcode(std::uint32_t op) {
        if (op > 0xFFFF)
            byte(op >> 16);
        if (op > 0xFF)
            byte(op >> 8 & 0xFF);
        byte(op & 0xFF);
    }
    void lead(std::uint8_t prefix, bool wide, std::uint32_t op, unsigned reg, unsigned index, unsigned base) {
        if (prefix)
            byte(prefix);
        rex(wide, reg, index, base);
        opcode(op);
    }
    // The numbers by which VEX names the first bytes of an opcode, and its prefix.
    static unsigned vex_map(std::uint32_t op) {
        if (op <= 0xFFFF)
            return 1;
        return (op >> 8 & 0xFF) == 0x38 ? 2 : 3;
    }
    static unsigned vex_prefix(std::uint8_t prefix) {
        switch (prefix) {
        case 0x66: return 1;
        case 0xF3: return 2;
        case 0xF2: return 3;
        default: return 0;
        }
    }
    void vex(Wide i, unsigned reg, unsigned first, unsigned index, unsigned base, bool half) {
        const unsigned map = vex_map(i.op);
        const unsigned prefix = vex_prefix(i.prefix);
        const unsigned rest = (~first & 15) << 3 | (half ? 0 : 4) | prefix;
        if (map == 1 && !i.w && index < 8 && base < 8) {
            byte(0xC5);
            byte((reg < 8 ? 0x80 : 0) | rest);
        } else {
            byte(0xC4);
            byte((reg < 8 ? 0x80 : 0) | (index < 8 ? 0x40 : 0) | (base < 8 ? 0x20 : 0) | map);
            byte((i.w ? 0x80 : 0) | rest);
        }
        byte(i.op & 0xFF);
    }
    // Bit 3 of index counts, and bit 4 of reg and first as well.
    void evex(Wide i, unsigned reg, unsigned first, unsigned index, unsigned base, unsigned mask, bool clears) {
        byte(0x62);
        byte((reg & 8 ? 0 : 0x80) | (index & 8 ? 0 : 0x40) | (base & 8 ? 0 : 0x20) | (reg & 16 ? 0 : 0x10) |
             vex_map(i.op));
        byte((i.w ? 0x80 : 0) | (~first & 15) << 3 | 4 | vex_prefix(i.prefix));
        byte((clears ? 0x80 : 0) | 2 << 5 | (first & 16 ? 0 : 8) | mask);
        byte(i.op & 0xFF);
    }
    void rr(bool wide, std::uint32_t op, Reg reg, Reg rm, bool byte_register = false) {
        rex(wide, reg, 0, rm, byte_register);
        opcode(op);
        byte(0xC0 | (reg & 7) << 3 | (rm & 7));
    }
    void rm(std::uint8_t prefix, bool wide, std::initializer_list<std::uint8_t> op, Reg reg, Mem m,
            bool byte_register = false, unsigned /*unused*/ = 0) {
        if (prefix)
            byte(prefix);
        rex(wide, reg, m.index == none ? 0 : m.index, m.base, byte_register);
        for (std::uint8_t b : op)
            byte(b);
        operand(reg, m);
    }
    // How a displacement is written: not at all, as a byte, which counts in units, or as a word.
    static unsigned displacement_mode(Mem m, std::int32_t unit) {
        if (m.disp == 0 && (m.base & 7) != rbp)
            return 0;
        return m.disp == unit * static_cast<std::int8_t>(m.disp / unit) ? 1 : 2;
    }
    void operand(unsigned reg, Mem m, std::int32_t unit = 1) {
        const bool indexed = m.index != none || (m.base & 7) == rsp;
        const unsigned mod = displacement_mode(m, unit);
        byte(mod << 6 | (reg & 7) << 3 | (indexed ? 4 : m.base & 7));
        if (indexed)
            byte(static_cast<unsigned>(m.scale) << 6 | (m.index == none ? 4 : m.index & 7) << 3 | (m.base & 7));
        if (mod == 1) {
            byte(static_cast<std::uint8_t>(m.disp / unit));
        } else if (mod == 2) {
            word(static_cast<std::uint32_t>(m.disp));
        }
    }
    void alu_number(bool wide, Alu op, Reg to, std::uint32_t v) {
        const bool small = static_cast<std::int32_t>(v) == static_cast<std::int8_t>(v);
        rr(wide, small ? 0x83 : 0x81, static_cast<Reg>(op), to);
        if (small) {
            byte(static_cast<std::uint8_t>(v));
        } else {
            word(v);
        }
    }
    void shift_by(bool wide, Shift op, Reg r, unsigned by) {
        if (by == 0)
            return;
        rr(wide, 0xC1, static_cast<Reg>(op), r);
        byte(by);
    }
    std::uint8_t* distance(Label& l) {
        std::uint8_t* const n = at_;
        word(0);
        if (l.at) {
            set_jump(n, l.at);
        } else {
            l.waiting.push_back(n);
        }
        return n;
    }
    std::uint8_t* distance(const std::uint8_t* to) {
        std::uint8_t* const n = at_;
        word(0);
        set_jump(n, to);
        return n;
    }

    std::uint8_t *at_, *end_;
};

}  // namespace vitaemu::x64
#endif
