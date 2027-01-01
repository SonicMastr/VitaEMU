// The instruction table and what the instructions of the integer unit, the FPU and the
// system do. What an instruction with no result leaves behind (division by zero, a
// conversion out of range, the default NaN) is from general knowledge of the PSP.
#include <algorithm>
#include <bit>
#include <cfenv>
#include <cmath>
#include <vector>

#include "cpu/allegrex/allegrex.h"

#pragma fenv_access(on)

namespace vitaemu {
namespace {

constexpr std::uint32_t kDefaultNan = 0x7FC00000;
constexpr std::uint32_t kFir = 0x3351;  // the FPU's implementation register
// $fcr31
constexpr std::uint32_t kRounding = 3, kCondition = 1u << 23, kFlushToZero = 1u << 24, kCauses = 0x3Fu << 12,
                        kUnimplemented = 1u << 17, kUntrapped = 3u << 7,  // inexact and underflow enables
    kFcrBits = 0x0183FFFF;
constexpr std::uint32_t kInvalid = 1u << 16, kDivideByZero = 1u << 15, kOverflow = 1u << 14;  // causes

unsigned rs(std::uint32_t op) { return op >> 21 & 31; }
unsigned rt(std::uint32_t op) { return op >> 16 & 31; }
unsigned rd(std::uint32_t op) { return op >> 11 & 31; }
unsigned sa(std::uint32_t op) { return op >> 6 & 31; }
std::uint32_t uimm(std::uint32_t op) { return op & 0xFFFF; }
std::uint32_t simm(std::uint32_t op) { return static_cast<std::uint32_t>(static_cast<std::int16_t>(op)); }
std::int32_t s32(std::uint32_t v) { return static_cast<std::int32_t>(v); }
std::uint32_t field_mask(unsigned size) { return size >= 32 ? 0xFFFFFFFF : (1u << size) - 1; }

}  // namespace

struct AllegrexOps {
    // The registers that the instruction names.
    static std::uint32_t& gpr_s(Allegrex& c, std::uint32_t op) { return c.gpr[rs(op)]; }
    static std::uint32_t& gpr_t(Allegrex& c, std::uint32_t op) { return c.gpr[rt(op)]; }
    static std::uint32_t& gpr_d(Allegrex& c, std::uint32_t op) { return c.gpr[rd(op)]; }

    static void unknown(Allegrex& c, std::uint32_t op) { c.reserved(op); }
    static void nothing(Allegrex& /*c*/, std::uint32_t /*op*/) {}

    // ------------------------------------------------------------ integer
    static void sll(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = gpr_t(c, op) << sa(op); }
    static void srl(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = gpr_t(c, op) >> sa(op); }
    static void sra(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = static_cast<std::uint32_t>(s32(gpr_t(c, op)) >> sa(op));
    }
    static void rotr(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = std::rotr(gpr_t(c, op), static_cast<int>(sa(op)));
    }
    static void sllv(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = gpr_t(c, op) << (gpr_s(c, op) & 31); }
    static void srlv(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = gpr_t(c, op) >> (gpr_s(c, op) & 31); }
    static void srav(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = static_cast<std::uint32_t>(s32(gpr_t(c, op)) >> (gpr_s(c, op) & 31));
    }
    static void rotrv(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = std::rotr(gpr_t(c, op), static_cast<int>(gpr_s(c, op) & 31));
    }

    static void movz(Allegrex& c, std::uint32_t op) {
        if (gpr_t(c, op) == 0)
            gpr_d(c, op) = gpr_s(c, op);
    }
    static void movn(Allegrex& c, std::uint32_t op) {
        if (gpr_t(c, op) != 0)
            gpr_d(c, op) = gpr_s(c, op);
    }
    static void mfhi(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = c.hi; }
    static void mthi(Allegrex& c, std::uint32_t op) { c.hi = gpr_s(c, op); }
    static void mflo(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = c.lo; }
    static void mtlo(Allegrex& c, std::uint32_t op) { c.lo = gpr_s(c, op); }
    static void clz(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = static_cast<std::uint32_t>(std::countl_zero(gpr_s(c, op)));
    }
    static void clo(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = static_cast<std::uint32_t>(std::countl_one(gpr_s(c, op)));
    }
    static void max(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = static_cast<std::uint32_t>(std::max(s32(gpr_s(c, op)), s32(gpr_t(c, op))));
    }
    static void min(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = static_cast<std::uint32_t>(std::min(s32(gpr_s(c, op)), s32(gpr_t(c, op))));
    }

    static std::uint64_t accumulator(const Allegrex& c) { return std::uint64_t{c.hi} << 32 | c.lo; }
    static void set_accumulator(Allegrex& c, std::uint64_t v) {
        c.lo = static_cast<std::uint32_t>(v);
        c.hi = static_cast<std::uint32_t>(v >> 32);
    }
    static std::uint64_t signed_product(std::uint32_t a, std::uint32_t b) {
        return static_cast<std::uint64_t>(std::int64_t{s32(a)} * s32(b));
    }
    static void mult(Allegrex& c, std::uint32_t op) { set_accumulator(c, signed_product(gpr_s(c, op), gpr_t(c, op))); }
    static void multu(Allegrex& c, std::uint32_t op) { set_accumulator(c, std::uint64_t{gpr_s(c, op)} * gpr_t(c, op)); }
    static void madd(Allegrex& c, std::uint32_t op) {
        set_accumulator(c, accumulator(c) + signed_product(gpr_s(c, op), gpr_t(c, op)));
    }
    static void maddu(Allegrex& c, std::uint32_t op) {
        set_accumulator(c, accumulator(c) + std::uint64_t{gpr_s(c, op)} * gpr_t(c, op));
    }
    static void msub(Allegrex& c, std::uint32_t op) {
        set_accumulator(c, accumulator(c) - signed_product(gpr_s(c, op), gpr_t(c, op)));
    }
    static void msubu(Allegrex& c, std::uint32_t op) {
        set_accumulator(c, accumulator(c) - std::uint64_t{gpr_s(c, op)} * gpr_t(c, op));
    }
    static void div(Allegrex& c, std::uint32_t op) {
        const std::int32_t a = s32(gpr_s(c, op));
        const std::int32_t b = s32(gpr_t(c, op));
        if (b == 0) {
            c.lo = a < 0 ? 1 : 0xFFFFFFFF;
            c.hi = gpr_s(c, op);
        } else if (gpr_s(c, op) == 0x80000000 && b == -1) {
            c.lo = 0x80000000;
            c.hi = 0xFFFFFFFF;
        } else {
            c.lo = static_cast<std::uint32_t>(a / b);
            c.hi = static_cast<std::uint32_t>(a % b);
        }
    }
    static void divu(Allegrex& c, std::uint32_t op) {
        const std::uint32_t a = gpr_s(c, op);
        const std::uint32_t b = gpr_t(c, op);
        if (b == 0) {
            c.lo = a <= 0xFFFF ? 0xFFFF : 0xFFFFFFFF;
            c.hi = a;
        } else {
            c.lo = a / b;
            c.hi = a % b;
        }
    }

    static void addu(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = gpr_s(c, op) + gpr_t(c, op); }
    static void subu(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = gpr_s(c, op) - gpr_t(c, op); }
    static void and_(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = gpr_s(c, op) & gpr_t(c, op); }
    static void or_(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = gpr_s(c, op) | gpr_t(c, op); }
    static void xor_(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = gpr_s(c, op) ^ gpr_t(c, op); }
    static void nor(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = ~(gpr_s(c, op) | gpr_t(c, op)); }
    static void slt(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = s32(gpr_s(c, op)) < s32(gpr_t(c, op)); }
    static void sltu(Allegrex& c, std::uint32_t op) { gpr_d(c, op) = gpr_s(c, op) < gpr_t(c, op); }
    static void add_checked(Allegrex& c, std::uint32_t& to, std::uint32_t a, std::uint32_t b) {
        const std::uint32_t sum = a + b;
        if ((~(a ^ b) & (a ^ sum)) >> 31) {
            c.raise(excode::overflow);
        } else {
            to = sum;
        }
    }
    static void add(Allegrex& c, std::uint32_t op) { add_checked(c, gpr_d(c, op), gpr_s(c, op), gpr_t(c, op)); }
    static void sub(Allegrex& c, std::uint32_t op) {
        const std::uint32_t a = gpr_s(c, op);
        const std::uint32_t b = gpr_t(c, op);
        const std::uint32_t difference = a - b;
        if (((a ^ b) & (a ^ difference)) >> 31) {
            c.raise(excode::overflow);
        } else {
            gpr_d(c, op) = difference;
        }
    }
    static void addi(Allegrex& c, std::uint32_t op) { add_checked(c, gpr_t(c, op), gpr_s(c, op), simm(op)); }
    static void addiu(Allegrex& c, std::uint32_t op) { gpr_t(c, op) = gpr_s(c, op) + simm(op); }
    static void slti(Allegrex& c, std::uint32_t op) { gpr_t(c, op) = s32(gpr_s(c, op)) < s32(simm(op)); }
    static void sltiu(Allegrex& c, std::uint32_t op) { gpr_t(c, op) = gpr_s(c, op) < simm(op); }
    static void andi(Allegrex& c, std::uint32_t op) { gpr_t(c, op) = gpr_s(c, op) & uimm(op); }
    static void ori(Allegrex& c, std::uint32_t op) { gpr_t(c, op) = gpr_s(c, op) | uimm(op); }
    static void xori(Allegrex& c, std::uint32_t op) { gpr_t(c, op) = gpr_s(c, op) ^ uimm(op); }
    static void lui(Allegrex& c, std::uint32_t op) { gpr_t(c, op) = op << 16; }

    static void ext(Allegrex& c, std::uint32_t op) {
        const unsigned pos = sa(op);
        const unsigned size = rd(op) + 1;
        if (pos + size > 32) {
            c.reserved(op);
        } else {
            gpr_t(c, op) = (gpr_s(c, op) >> pos) & field_mask(size);
        }
    }
    static void ins(Allegrex& c, std::uint32_t op) {
        const unsigned pos = sa(op);
        const unsigned top = rd(op);
        if (top < pos) {
            c.reserved(op);
            return;
        }
        const std::uint32_t mask = field_mask(top - pos + 1) << pos;
        gpr_t(c, op) = (gpr_t(c, op) & ~mask) | ((gpr_s(c, op) << pos) & mask);
    }
    static void wsbh(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = (gpr_t(c, op) & 0x00FF00FF) << 8 | (gpr_t(c, op) >> 8 & 0x00FF00FF);
    }
    static void wsbw(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = std::rotr((gpr_t(c, op) & 0x00FF00FF) << 8 | (gpr_t(c, op) >> 8 & 0x00FF00FF), 16);
    }
    static void seb(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = static_cast<std::uint32_t>(std::int32_t{static_cast<std::int8_t>(gpr_t(c, op))});
    }
    static void seh(Allegrex& c, std::uint32_t op) {
        gpr_d(c, op) = static_cast<std::uint32_t>(static_cast<std::int16_t>(gpr_t(c, op)));
    }
    static void bitrev(Allegrex& c, std::uint32_t op) {
        std::uint32_t v = gpr_t(c, op);
        std::uint32_t r = 0;
        for (int i = 0; i < 32; i++)
            r |= (v >> i & 1) << (31 - i);
        gpr_d(c, op) = r;
    }

    // ------------------------------------------------------------ flow
    // pc_ is the delay slot here, so a branch's target counts from it.
    static std::uint32_t target(const Allegrex& c, std::uint32_t op) { return c.pc_ + (simm(op) << 2); }
    static void conditional(Allegrex& c, std::uint32_t op, bool taken) {
        if (taken) {
            c.branch(target(c, op));
        } else {
            c.branch_ = true;
        }
    }
    static void likely(Allegrex& c, std::uint32_t op, bool taken) {
        if (taken) {
            c.branch(target(c, op));
        } else {
            c.skip_delay_slot();
        }
    }
    static void beq(Allegrex& c, std::uint32_t op) { conditional(c, op, gpr_s(c, op) == gpr_t(c, op)); }
    static void bne(Allegrex& c, std::uint32_t op) { conditional(c, op, gpr_s(c, op) != gpr_t(c, op)); }
    static void blez(Allegrex& c, std::uint32_t op) { conditional(c, op, s32(gpr_s(c, op)) <= 0); }
    static void bgtz(Allegrex& c, std::uint32_t op) { conditional(c, op, s32(gpr_s(c, op)) > 0); }
    static void bltz(Allegrex& c, std::uint32_t op) { conditional(c, op, s32(gpr_s(c, op)) < 0); }
    static void bgez(Allegrex& c, std::uint32_t op) { conditional(c, op, s32(gpr_s(c, op)) >= 0); }
    static void beql(Allegrex& c, std::uint32_t op) { likely(c, op, gpr_s(c, op) == gpr_t(c, op)); }
    static void bnel(Allegrex& c, std::uint32_t op) { likely(c, op, gpr_s(c, op) != gpr_t(c, op)); }
    static void blezl(Allegrex& c, std::uint32_t op) { likely(c, op, s32(gpr_s(c, op)) <= 0); }
    static void bgtzl(Allegrex& c, std::uint32_t op) { likely(c, op, s32(gpr_s(c, op)) > 0); }
    static void bltzl(Allegrex& c, std::uint32_t op) { likely(c, op, s32(gpr_s(c, op)) < 0); }
    static void bgezl(Allegrex& c, std::uint32_t op) { likely(c, op, s32(gpr_s(c, op)) >= 0); }
    // The link is written whether or not the branch is taken, after rs is looked at.
    static std::uint32_t linked(Allegrex& c, std::uint32_t op) {
        const std::uint32_t v = c.gpr[rs(op)];
        c.gpr[31] = c.pc_ + 4;
        return v;
    }
    static void bltzal(Allegrex& c, std::uint32_t op) { conditional(c, op, s32(linked(c, op)) < 0); }
    static void bgezal(Allegrex& c, std::uint32_t op) { conditional(c, op, s32(linked(c, op)) >= 0); }
    static void bltzall(Allegrex& c, std::uint32_t op) { likely(c, op, s32(linked(c, op)) < 0); }
    static void bgezall(Allegrex& c, std::uint32_t op) { likely(c, op, s32(linked(c, op)) >= 0); }
    static void j(Allegrex& c, std::uint32_t op) { c.branch((c.pc_ & 0xF0000000) | (op & 0x03FFFFFF) << 2); }
    static void jal(Allegrex& c, std::uint32_t op) {
        c.gpr[31] = c.pc_ + 4;
        j(c, op);
    }
    // The two lowest bits of the address count for nothing: the interrupt manager keeps flags
    // there and jumps with them.
    static void jr(Allegrex& c, std::uint32_t op) { c.branch(gpr_s(c, op) & ~3u); }
    static void jalr(Allegrex& c, std::uint32_t op) {
        const std::uint32_t to = gpr_s(c, op) & ~3u;
        gpr_d(c, op) = c.pc_ + 4;
        c.branch(to);
    }

    // ------------------------------------------------------------ traps and system
    static void trap_if(Allegrex& c, bool condition) {
        if (condition)
            c.raise(excode::trap);
    }
    static void tge(Allegrex& c, std::uint32_t op) { trap_if(c, s32(gpr_s(c, op)) >= s32(gpr_t(c, op))); }
    static void tgeu(Allegrex& c, std::uint32_t op) { trap_if(c, gpr_s(c, op) >= gpr_t(c, op)); }
    static void tlt(Allegrex& c, std::uint32_t op) { trap_if(c, s32(gpr_s(c, op)) < s32(gpr_t(c, op))); }
    static void tltu(Allegrex& c, std::uint32_t op) { trap_if(c, gpr_s(c, op) < gpr_t(c, op)); }
    static void teq(Allegrex& c, std::uint32_t op) { trap_if(c, gpr_s(c, op) == gpr_t(c, op)); }
    static void tne(Allegrex& c, std::uint32_t op) { trap_if(c, gpr_s(c, op) != gpr_t(c, op)); }
    static void tgei(Allegrex& c, std::uint32_t op) { trap_if(c, s32(gpr_s(c, op)) >= s32(simm(op))); }
    static void tgeiu(Allegrex& c, std::uint32_t op) { trap_if(c, gpr_s(c, op) >= simm(op)); }
    static void tlti(Allegrex& c, std::uint32_t op) { trap_if(c, s32(gpr_s(c, op)) < s32(simm(op))); }
    static void tltiu(Allegrex& c, std::uint32_t op) { trap_if(c, gpr_s(c, op) < simm(op)); }
    static void teqi(Allegrex& c, std::uint32_t op) { trap_if(c, gpr_s(c, op) == simm(op)); }
    static void tnei(Allegrex& c, std::uint32_t op) { trap_if(c, gpr_s(c, op) != simm(op)); }
    static void syscall(Allegrex& c, std::uint32_t op) {
        c.cop0[c0::syscall] = (op >> 6 & 0xFFFFF) << 2;
        c.raise(excode::syscall);
    }
    static void breakpoint(Allegrex& c, std::uint32_t /*op*/) { c.raise(excode::breakpoint); }

    // Coprocessor 0 and the like are the kernel's, unless CU0 lends them.
    static bool system(Allegrex& c) {
        if (c.kernel() || (c.cop0[c0::status] & c0status::cu0))
            return true;
        c.raise(excode::unusable, 0);
        return false;
    }
    static void mfc0(Allegrex& c, std::uint32_t op) {
        if (system(c))
            gpr_t(c, op) = c.read_cop0(rd(op));
    }
    static void mtc0(Allegrex& c, std::uint32_t op) {
        if (system(c))
            c.write_cop0(rd(op), gpr_t(c, op));
    }
    static void cfc0(Allegrex& c, std::uint32_t op) {
        if (system(c))
            gpr_t(c, op) = c.ctrl0[rd(op)];
    }
    static void ctc0(Allegrex& c, std::uint32_t op) {
        if (system(c))
            c.ctrl0[rd(op)] = gpr_t(c, op);
    }
    static void eret(Allegrex& c, std::uint32_t /*op*/) {
        if (!system(c))
            return;
        std::uint32_t& status = c.cop0[c0::status];
        const bool error = status & c0status::erl;
        c.set_pc(c.cop0[error ? c0::errorepc : c0::epc]);
        status &= ~(error ? c0status::erl : c0status::exl);
        c.ll_ = false;
        c.update_mode();
        c.attention_ = true;
    }
    static void halt(Allegrex& c, std::uint32_t /*op*/) {
        if (system(c))
            c.sleeping_ = c.attention_ = true;
    }
    // Status's lowest bit by itself: the kernel turns interrupts off with mtic and leaves it
    // to the Status it puts back, at the end of an interrupt or for another thread, to turn
    // them on. A program may do it too: usersystemlib.prx, the firmware's library in user
    // memory, has sceKernelCpuSuspendIntr and sceKernelCpuResumeIntr as these two instructions.
    static void mfic(Allegrex& c, std::uint32_t op) { gpr_t(c, op) = c.cop0[c0::status] & c0status::ie; }
    static void mtic(Allegrex& c, std::uint32_t op) {
        std::uint32_t& status = c.cop0[c0::status];
        status = (status & ~c0status::ie) | (gpr_t(c, op) & c0status::ie);
        c.attention_ = true;
    }
    // A program's too: memset and memcpy of usersystemlib.prx take a line for writing with 0x18, and
    // a game drops lines of the instruction cache with 0x04 after it has loaded code.
    static void cache(Allegrex& c, std::uint32_t op) { c.cache_op(rt(op), gpr_s(c, op) + simm(op)); }

    // ------------------------------------------------------------ memory
    static std::uint32_t address(const Allegrex& c, std::uint32_t op) { return c.gpr[rs(op)] + simm(op); }
    static void load(Allegrex& c, std::uint32_t op, unsigned size, unsigned sign_from) {
        std::uint32_t v;
        if (!c.load(address(c, op), size, v))
            return;
        if (sign_from)
            v = static_cast<std::uint32_t>(s32(v << sign_from) >> sign_from);
        gpr_t(c, op) = v;
    }
    static void lb(Allegrex& c, std::uint32_t op) { load(c, op, 1, 24); }
    static void lbu(Allegrex& c, std::uint32_t op) { load(c, op, 1, 0); }
    static void lh(Allegrex& c, std::uint32_t op) { load(c, op, 2, 16); }
    static void lhu(Allegrex& c, std::uint32_t op) { load(c, op, 2, 0); }
    static void lw(Allegrex& c, std::uint32_t op) { load(c, op, 4, 0); }
    static void sb(Allegrex& c, std::uint32_t op) { c.store(address(c, op), 1, gpr_t(c, op) & 0xFF); }
    static void sh(Allegrex& c, std::uint32_t op) { c.store(address(c, op), 2, gpr_t(c, op) & 0xFFFF); }
    static void sw(Allegrex& c, std::uint32_t op) { c.store(address(c, op), 4, gpr_t(c, op)); }
    // The parts of an unaligned word, little-endian.
    static void lwl(Allegrex& c, std::uint32_t op) {
        const std::uint32_t a = address(c, op);
        const std::uint32_t shift = 24 - 8 * (a & 3);
        std::uint32_t v;
        if (c.load(a & ~3u, 4, v))
            gpr_t(c, op) = (gpr_t(c, op) & ~(0xFFFFFFFF << shift)) | v << shift;
    }
    static void lwr(Allegrex& c, std::uint32_t op) {
        const std::uint32_t a = address(c, op);
        const std::uint32_t shift = 8 * (a & 3);
        std::uint32_t v;
        if (c.load(a & ~3u, 4, v))
            gpr_t(c, op) = (gpr_t(c, op) & ~(0xFFFFFFFF >> shift)) | v >> shift;
    }
    static void swl(Allegrex& c, std::uint32_t op) {
        const std::uint32_t a = address(c, op);
        const std::uint32_t n = (a & 3) + 1;
        for (std::uint32_t i = 0; i < n; i++) {
            if (!c.store((a & ~3u) + i, 1, gpr_t(c, op) >> (8 * (4 - n + i)) & 0xFF))
                return;
        }
    }
    static void swr(Allegrex& c, std::uint32_t op) {
        const std::uint32_t a = address(c, op);
        const std::uint32_t n = 4 - (a & 3);
        for (std::uint32_t i = 0; i < n; i++) {
            if (!c.store(a + i, 1, gpr_t(c, op) >> (8 * i) & 0xFF))
                return;
        }
    }
    static void ll(Allegrex& c, std::uint32_t op) {
        std::uint32_t v;
        if (c.load(address(c, op), 4, v)) {
            gpr_t(c, op) = v;
            c.ll_ = true;
        }
    }
    static void sc(Allegrex& c, std::uint32_t op) {
        if (!c.ll_) {
            gpr_t(c, op) = 0;
            return;
        }
        if (c.store(address(c, op), 4, gpr_t(c, op)))
            gpr_t(c, op) = 1;
    }

    // ------------------------------------------------------------ FPU
    static bool fpu(Allegrex& c) {
        if (c.cop0[c0::status] & c0status::cu1)
            return true;
        c.raise(excode::unusable, 1);
        return false;
    }
    static void lwc1(Allegrex& c, std::uint32_t op) {
        std::uint32_t v;
        if (fpu(c) && c.load(address(c, op), 4, v))
            c.fpr[rt(op)] = v;
    }
    static void swc1(Allegrex& c, std::uint32_t op) {
        if (fpu(c))
            c.store(address(c, op), 4, c.fpr[rt(op)]);
    }
    static void mfc1(Allegrex& c, std::uint32_t op) {
        if (fpu(c))
            gpr_t(c, op) = c.fpr[rd(op)];
    }
    static void mtc1(Allegrex& c, std::uint32_t op) {
        if (fpu(c))
            c.fpr[rd(op)] = gpr_t(c, op);
    }
    static void cfc1(Allegrex& c, std::uint32_t op) {
        if (!fpu(c))
            return;
        if (rd(op) == 31) {
            gpr_t(c, op) = c.fcr31;
        } else if (rd(op) == 0) {
            gpr_t(c, op) = kFir;
        } else {
            c.stop("unknown register", "read of FPU control register " + std::to_string(rd(op)));
        }
    }
    static bool traps(std::uint32_t fcr) { return (fcr >> 12 & fcr >> 7 & 0x1F) || (fcr & kUnimplemented); }
    static void ctc1(Allegrex& c, std::uint32_t op) {
        if (!fpu(c))
            return;
        if (rd(op) == 0)
            return;  // read only
        if (rd(op) != 31) {
            c.stop("unknown register", "write of FPU control register " + std::to_string(rd(op)));
        } else if (gpr_t(c, op) & kUntrapped) {
            c.stop("unknown value", "the FPU's traps for inexact results and underflow are not modelled");
        } else {
            c.fcr31 = gpr_t(c, op) & kFcrBits;
            if (traps(c.fcr31))
                c.raise(excode::fpu);
        }
    }
    static void fp_branch(Allegrex& c, std::uint32_t op, bool when, bool skips) {
        if (!fpu(c))
            return;
        const bool taken = static_cast<bool>(c.fcr31 & kCondition) == when;
        if (skips) {
            likely(c, op, taken);
        } else {
            conditional(c, op, taken);
        }
    }
    static void bc1f(Allegrex& c, std::uint32_t op) { fp_branch(c, op, false, false); }
    static void bc1t(Allegrex& c, std::uint32_t op) { fp_branch(c, op, true, false); }
    static void bc1fl(Allegrex& c, std::uint32_t op) { fp_branch(c, op, false, true); }
    static void bc1tl(Allegrex& c, std::uint32_t op) { fp_branch(c, op, true, true); }

    static float value(const Allegrex& c, unsigned reg) { return std::bit_cast<float>(c.fpr[reg]); }
    // Notes what happened; false when that traps, and then nothing is written.
    static bool note(Allegrex& c, std::uint32_t causes) {
        c.fcr31 = (c.fcr31 & ~kCauses) | causes;
        if (traps(c.fcr31)) {
            c.raise(excode::fpu);
            return false;
        }
        c.fcr31 |= causes >> 10;  // the sticky flags
        return true;
    }
    // Runs f in the rounding mode of $fcr31.
    template <typename F>
    static float rounded(const Allegrex& c, const F& f) {
        static constexpr int kModes[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
        const unsigned mode = c.fcr31 & kRounding;
        if (mode)
            std::fesetround(kModes[mode]);
        const volatile float result = f();
        if (mode)
            std::fesetround(FE_TONEAREST);
        return result;
    }
    static void result(Allegrex& c, std::uint32_t op, float r, bool nan_in, std::uint32_t causes) {
        auto bits = std::bit_cast<std::uint32_t>(r);
        if (std::isnan(r) && !nan_in) {
            causes |= kInvalid;
            bits = kDefaultNan;
        }
        if ((c.fcr31 & kFlushToZero) && std::fpclassify(r) == FP_SUBNORMAL)
            bits &= 0x80000000;
        if (note(c, causes))
            c.fpr[sa(op)] = bits;
    }
    template <typename F>
    static void binary(Allegrex& c, std::uint32_t op, const F& f, bool divides = false) {
        if (!fpu(c))
            return;
        const volatile float a = value(c, rd(op));
        const volatile float b = value(c, rt(op));
        const float r = rounded(c, [&] { return f(a, b); });
        const bool finite = std::isfinite(a) && std::isfinite(b);
        std::uint32_t causes = 0;
        if (divides && b == 0 && std::isfinite(a) && a != 0) {
            causes = kDivideByZero;
        } else if (std::isinf(r) && finite) {
            causes = kOverflow;
        }
        result(c, op, r, std::isnan(a) || std::isnan(b), causes);
    }
    static void add_s(Allegrex& c, std::uint32_t op) {
        binary(c, op, [](float a, float b) { return a + b; });
    }
    static void sub_s(Allegrex& c, std::uint32_t op) {
        binary(c, op, [](float a, float b) { return a - b; });
    }
    static void mul_s(Allegrex& c, std::uint32_t op) {
        binary(c, op, [](float a, float b) { return a * b; });
    }
    static void div_s(Allegrex& c, std::uint32_t op) {
        binary(c, op, [](float a, float b) { return a / b; }, true);
    }
    static void sqrt_s(Allegrex& c, std::uint32_t op) {
        if (!fpu(c))
            return;
        const volatile float a = value(c, rd(op));
        result(c, op, rounded(c, [&] { return std::sqrt(static_cast<float>(a)); }), std::isnan(a), 0);
    }
    static void abs_s(Allegrex& c, std::uint32_t op) {
        if (fpu(c))
            c.fpr[sa(op)] = c.fpr[rd(op)] & 0x7FFFFFFF;
    }
    static void neg_s(Allegrex& c, std::uint32_t op) {
        if (fpu(c))
            c.fpr[sa(op)] = c.fpr[rd(op)] ^ 0x80000000;
    }
    static void mov_s(Allegrex& c, std::uint32_t op) {
        if (fpu(c))
            c.fpr[sa(op)] = c.fpr[rd(op)];
    }
    // mode is numbered as in $fcr31: nearest, towards zero, up, down.
    static void to_word(Allegrex& c, std::uint32_t op, unsigned mode) {
        if (!fpu(c))
            return;
        const double x = value(c, rd(op));
        double r = 0;
        std::uint32_t word = 0x7FFFFFFF;
        std::uint32_t causes = kInvalid;
        if (!std::isnan(x)) {
            r = round_to_whole(x, mode);
            if (r < -2147483648.0) {
                word = 0x80000000;
            } else if (r < 2147483648.0) {
                word = static_cast<std::uint32_t>(static_cast<std::int32_t>(r));
                causes = 0;
            }
        }
        if (note(c, causes))
            c.fpr[sa(op)] = word;
    }
    static void round_w(Allegrex& c, std::uint32_t op) { to_word(c, op, 0); }
    static void trunc_w(Allegrex& c, std::uint32_t op) { to_word(c, op, 1); }
    static void ceil_w(Allegrex& c, std::uint32_t op) { to_word(c, op, 2); }
    static void floor_w(Allegrex& c, std::uint32_t op) { to_word(c, op, 3); }
    static void cvt_w(Allegrex& c, std::uint32_t op) { to_word(c, op, c.fcr31 & kRounding); }
    static void cvt_s_w(Allegrex& c, std::uint32_t op) {
        if (!fpu(c))
            return;
        const volatile std::int32_t i = s32(c.fpr[rd(op)]);
        result(c, op, rounded(c, [&] { return static_cast<float>(i); }), false, 0);
    }
    static void compare_s(Allegrex& c, std::uint32_t op) {
        if (!fpu(c))
            return;
        const float a = value(c, rd(op));
        const float b = value(c, rt(op));
        const bool unordered = std::isnan(a) || std::isnan(b);
        const bool holds = unordered ? (op & 1) : ((op & 4) && a < b) || ((op & 2) && a == b);
        if (note(c, unordered && (op & 8) ? kInvalid : 0))
            c.fcr31 = holds ? c.fcr31 | kCondition : c.fcr31 & ~kCondition;
    }
};

std::span<const AllegrexInsn> allegrex_table() {
    static const std::vector<AllegrexInsn> table = [] {
        std::vector<AllegrexInsn> rows = {
#define X(name, mask, match, does) {mask, match, name, &AllegrexOps::does},
#include "allegrex_insn.inc"
#undef X
        };
        const std::span<const AllegrexInsn> vector_unit = vfpu_table();
        rows.insert(rows.end(), vector_unit.begin(), vector_unit.end());
        return rows;
    }();
    return table;
}

const AllegrexInsn* allegrex_decode(std::uint32_t op) {
    // By the top six bits, which every row fixes.
    static const auto by_major = [] {
        std::array<std::vector<const AllegrexInsn*>, 64> lists;
        for (const AllegrexInsn& row : allegrex_table())
            lists[row.match >> 26].push_back(&row);
        return lists;
    }();
    for (const AllegrexInsn* row : by_major[op >> 26]) {
        if ((op & row->mask) == row->match)
            return row;
    }
    return nullptr;
}

void Allegrex::decode(Slot& slot, std::uint32_t op) {
    const AllegrexInsn* insn = allegrex_decode(op);
    slot.exec = insn ? insn->exec : &AllegrexOps::unknown;
    slot.op = op;
}

}  // namespace vitaemu
