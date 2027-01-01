// The vector unit in translated code: what programs use most, on operands without prefixes. The
// interpreter's functions (vfpu.cpp) say what a result is: rounded once from doubles, and one NaN.
// An operation on two singles gives the same when it is done in singles.
#include <algorithm>
#include <bit>

#include "cpu/allegrex/allegrex_writer.h"

namespace vitaemu {
using x64::rax, x64::rcx, x64::rdx;
using x64::Xmm, x64::If, x64::Mem, x64::Alu, x64::Shift;
using x64::xmm0, x64::xmm1, x64::xmm2, x64::xmm3, x64::xmm4, x64::xmm5, x64::xmm6, x64::xmm7, x64::xmm8, x64::xmm9;

namespace {
// The PC's instructions, with the prefix each is used with.
enum : std::uint32_t {
    movss = 0x0F10,
    movss_store = 0x0F11,  // F3
    movaps = 0x0F28,
    high_to_low = 0x0F12,
    low_to_high = 0x0F16,
    unpcklps = 0x0F14,  // none
    andps = 0x0F54,
    andnps = 0x0F55,
    orps = 0x0F56,
    xorps = 0x0F57,
    cmpps = 0x0FC2,
    shufps = 0x0FC6,
    sqrtps = 0x0F51,
    addps = 0x0F58,
    mulps = 0x0F59,
    subps = 0x0F5C,
    minps = 0x0F5D,
    divps = 0x0F5E,
    maxps = 0x0F5F,
    from_words = 0x0F5B,          // none; as an integer to the nearest with 66, towards zero with F3
    singles_to_doubles = 0x0F5A,  // none; one with F3; back with 66, one with F2
    sqrt_wide = 0x0F51,
    add_wide = 0x0F58,
    mul_wide = 0x0F59,
    sub_wide = 0x0F5C,
    div_wide = 0x0F5E,  // 66, one with F2
    pshufd = 0x0F70,
    same_words = 0x0F76,  // 66
};
// cmpps's comparisons; the last four are true when there is a NaN.
constexpr std::uint8_t kEqual = 0, kLess = 1, kNotGreater = 2, kNan = 3, kNotEqual = 4, kNotLess = 5, kNoNan = 7;

// The rows of vfpu_table that are written here, by what they match.
enum : std::uint32_t {
    v_add = 0x60000000,
    v_sub = 0x60800000,
    v_div = 0x63800000,
    v_mul = 0x64000000,
    v_dot = 0x64800000,
    v_scl = 0x65000000,
    v_hdp = 0x66000000,
    v_crs = 0x66800000,
    v_det = 0x67000000,
    v_cmp = 0x6C000000,
    v_min = 0x6D000000,
    v_max = 0x6D800000,
    v_scmp = 0x6E800000,
    v_sge = 0x6F000000,
    v_slt = 0x6F800000,
    v_mov = 0xD0000000,
    v_abs = 0xD0010000,
    v_neg = 0xD0020000,
    v_idt = 0xD0030000,
    v_sat0 = 0xD0040000,
    v_sat1 = 0xD0050000,
    v_zero = 0xD0060000,
    v_one = 0xD0070000,
    v_rcp = 0xD0100000,
    v_rsq = 0xD0110000,
    v_sqrt = 0xD0160000,
    v_nrcp = 0xD0180000,
    v_bfy1 = 0xD0420000,
    v_bfy2 = 0xD0430000,
    v_ocp = 0xD0440000,
    v_fad = 0xD0460000,
    v_avg = 0xD0470000,
    v_sgn = 0xD04A0000,
    v_mfvc = 0xD0500000,
    v_mtvc = 0xD0510000,
    v_cst = 0xD0600000,
    v_f2in = 0xD2000000,
    v_f2iz = 0xD2200000,
    v_i2f = 0xD2800000,
    v_cmovt = 0xD2A00000,
    v_cmovf = 0xD2A80000,
    v_pfxs = 0xDC000000,
    v_pfxt = 0xDD000000,
    v_pfxd = 0xDE000000,
    v_iim = 0xDF000000,
    v_fim = 0xDF800000,
    v_mmul = 0xF0000000,
    v_tfm2 = 0xF0800000,
    v_tfm3 = 0xF1000000,
    v_tfm4 = 0xF1800000,
    v_mscl = 0xF2000000,
    v_crsp = 0xF2800000,
    v_mmov = 0xF3800000,
    v_midt = 0xF3830000,
    v_mzero = 0xF3860000,
    v_mone = 0xF3870000,
    v_nop = 0xFFFF0000,
    v_sync = 0xFFFF0320,
    v_flush = 0xFFFF040D,
    v_mfv = 0x48600000,
    v_mtv = 0x48E00000,
    v_lvs = 0xC8000000,
    v_svs = 0xE8000000,
    v_lvq = 0xD8000000,
    v_svq = 0xF8000000,
};
constexpr std::uint32_t kOne = 0x3F800000, kSign = 0x80000000;

Mem constant(const void* member) {
    return {AllegrexWriter::kNumbers,
            static_cast<std::int32_t>(static_cast<const char*>(member) -
                                      reinterpret_cast<const char*>(&AllegrexWriter::kValues))};
}
Xmm wide_column(unsigned k, bool high) { return static_cast<Xmm>(8 + 2 * k + high); }

// Whether a PSP's results are other ones than those written here. With exact_vectors the interpreter has them.
bool calculates(std::uint32_t kind) {
    switch (kind) {
    case v_add:
    case v_sub:
    case v_mul:
    case v_div:
    case v_dot:
    case v_hdp:
    case v_scl:
    case v_det:
    case v_crs:
    case v_crsp:
    case v_ocp:
    case v_rcp:
    case v_nrcp:
    case v_sqrt:
    case v_rsq:
    case v_bfy1:
    case v_bfy2:
    case v_fad:
    case v_avg:
    case v_mmul:
    case v_mscl:
    case v_tfm2:
    case v_tfm3:
    case v_tfm4: return true;
    default: return false;
    }
}
}  // namespace

const AllegrexWriter::Numbers AllegrexWriter::kValues = {
    {kOne, kOne, kOne, kOne},
    {kOne | kSign, kOne | kSign, kOne | kSign, kOne | kSign},
    {kSign, kSign, kSign, kSign},
    {~kSign, ~kSign, ~kSign, ~kSign},
    {0x7F800000, 0x7F800000, 0x7F800000, 0x7F800000},
    {~0x7FC00000u, ~0x7FC00000u, ~0x7FC00000u, ~0x7FC00000u},
    {0, kSign, 0, kSign},
    {0, 0, kSign, kSign},
    {1ull << 63, 1ull << 63},
};

// ---- operands

void AllegrexWriter::need_vfpu() {
    if (known_.vfpu)
        return;
    e_.test(at(&cpu_.cop0[c0::status]), c0status::cu2);
    otherwise(If::Equal);
    known_.vfpu = true;
}

bool AllegrexWriter::no_prefixes() {
    if (known_.prefixes == Prefixes::Some)
        return false;
    if (known_.prefixes == Prefixes::Unknown) {
        e_.load(rax, control(vfpuctrl::spfx));
        e_.load(rcx, control(vfpuctrl::tpfx));
        e_.alu(Alu::Xor, rax, kVfpuSamePrefix);
        e_.alu(Alu::Xor, rcx, kVfpuSamePrefix);
        e_.alu(Alu::Or, rax, rcx);
        e_.alu(Alu::Or, rax, control(vfpuctrl::dpfx));
        otherwise(If::NotEqual);
        known_.prefixes = Prefixes::None;
    }
    return true;
}

void AllegrexWriter::collect(Xmm to, const VfpuSingles& regs, unsigned n) {
    const auto two = [&](Xmm x, unsigned from) {
        if (regs[from + 1] == regs[from] + 1) {
            e_.load64(x, single(regs[from]));
            return;
        }
        e_.vector(0xF3, movss, x, single(regs[from]));
        e_.vector(0xF3, movss, xmm5, single(regs[from + 1]));
        e_.vector(0, unpcklps, x, xmm5);
    };
    if (n == 1) {
        e_.vector(0xF3, movss, to, single(regs[0]));
        return;
    }
    if (n == 4 && regs[1] == regs[0] + 1 && regs[2] == regs[0] + 2 && regs[3] == regs[0] + 3) {
        e_.load128(to, single(regs[0]));
        return;
    }
    two(to, 0);
    if (n == 3) {
        e_.vector(0xF3, movss, xmm4, single(regs[2]));
    } else if (n == 4) {
        two(xmm4, 2);
    }
    if (n > 2)
        e_.vector(0, low_to_high, to, xmm4);
}

void AllegrexWriter::scatter(const VfpuSingles& regs, unsigned n, Xmm from) {
    if (n == 4 && regs[1] == regs[0] + 1 && regs[2] == regs[0] + 2 && regs[3] == regs[0] + 3) {
        e_.store128(single(regs[0]), from);
        return;
    }
    for (unsigned i = 0; i < n;) {
        if (i + 1 < n && !(i & 1) && regs[i + 1] == regs[i] + 1) {
            if (i)
                e_.vector(0x66, pshufd, xmm5, from, 0xEE);
            e_.store64(single(regs[i]), i ? xmm5 : from);
            i += 2;
            continue;
        }
        if (i)
            e_.vector(0x66, pshufd, xmm5, from, static_cast<std::uint8_t>(i * 0x55));
        e_.vector(0xF3, movss_store, i ? xmm5 : from, single(regs[i]));
        i++;
    }
}

void AllegrexWriter::get_vector(Xmm to, unsigned name, unsigned n) {
    const VfpuSingles regs = vfpu_vector(name, n);
    collect(to, regs, n);
}
void AllegrexWriter::put_vector(unsigned name, unsigned n, Xmm from) {
    const VfpuSingles regs = vfpu_vector(name, n);
    scatter(regs, n, from);
}

void AllegrexWriter::no_nan(Xmm x, Xmm spare) {
    e_.vector(0, movaps, spare, x);
    e_.vector(0, cmpps, spare, x, kNan);
    e_.vector(0, orps, x, spare);
    e_.vector(0, andps, spare, constant(kValues.no_nan));
    e_.vector(0, xorps, x, spare);
}

void AllegrexWriter::broadcast(Xmm to, std::uint32_t value) {
    e_.mov(rax, value);
    e_.mov(to, rax);
    e_.vector(0, shufps, to, to, 0);
}

void AllegrexWriter::store_constant(unsigned to, unsigned n, const std::array<std::uint32_t, 4>& values) {
    const VfpuSingles regs = vfpu_vector(to, n);
    for (unsigned i = 0; i < n; i++)
        e_.store(single(regs[i]), values[i]);
}

// ---- sums of products, in doubles and one after the other

void AllegrexWriter::sum(Xmm to, std::initializer_list<Term> terms, unsigned s, unsigned t, unsigned n) {
    const VfpuSingles a = vfpu_vector(s, n);
    const VfpuSingles b = vfpu_vector(t, n);
    bool first = true;
    for (const Term& term : terms) {
        const Xmm x = first ? to : xmm1;
        e_.vector(0xF3, singles_to_doubles, x, single(a[term.s]));
        e_.vector(0xF3, singles_to_doubles, xmm2, single(b[term.t]));
        e_.vector(0xF2, mul_wide, x, xmm2);
        if (!first) {
            e_.vector(0xF2, term.minus ? sub_wide : add_wide, to, xmm1);
        } else if (term.minus) {
            e_.vector(0, xorps, to, constant(kValues.wide_signs));
        }
        first = false;
    }
    e_.vector(0xF2, singles_to_doubles, to, to);
    no_nan(to, xmm1);
}

void AllegrexWriter::dot(unsigned to, unsigned s, unsigned t, unsigned n, bool homogeneous) {
    const VfpuSingles a = vfpu_vector(s, n);
    const VfpuSingles b = vfpu_vector(t, n);
    e_.vector(0, xorps, xmm0, xmm0);
    for (unsigned i = 0; i < n; i++) {
        e_.vector(0xF3, singles_to_doubles, xmm1, single(b[i]));
        if (!homogeneous || i + 1 < n) {  // otherwise it counts as 1
            e_.vector(0xF3, singles_to_doubles, xmm2, single(a[i]));
            e_.vector(0xF2, mul_wide, xmm1, xmm2);
        }
        e_.vector(0xF2, add_wide, xmm0, xmm1);
    }
    e_.vector(0xF2, singles_to_doubles, xmm0, xmm0);
    no_nan(xmm0, xmm1);
    e_.vector(0xF3, movss_store, xmm0, single(to));
}

// The matrix that vmmul and vtfm multiply by: its columns are the rows of the one that the instruction names.
void AllegrexWriter::wide_matrix(unsigned name, unsigned n) {
    const auto columns = vfpu_matrix(name, n);
    for (unsigned k = 0; k < n; k++) {
        VfpuSingles row{};
        for (unsigned i = 0; i < n; i++)
            row[i] = columns[i][k];
        collect(xmm0, row, n);
        e_.vector(0, singles_to_doubles, wide_column(k, false), xmm0);
        if (n > 2) {
            e_.vector(0, high_to_low, xmm0, xmm0);
            e_.vector(0, singles_to_doubles, wide_column(k, true), xmm0);
        }
    }
}

// What of the vector is not given counts as 1.
void AllegrexWriter::matrix_times(Xmm to, const VfpuSingles& t, unsigned given, unsigned n) {
    e_.vector(0, xorps, xmm0, xmm0);
    e_.vector(0, xorps, xmm1, xmm1);
    for (unsigned k = 0; k < n; k++) {
        if (k < given) {
            e_.vector(0xF3, singles_to_doubles, xmm2, single(t[k]));
            e_.vector(0, low_to_high, xmm2, xmm2);
            e_.vector(0, movaps, xmm3, xmm2);
            e_.vector(0x66, mul_wide, xmm3, wide_column(k, false));
            e_.vector(0x66, add_wide, xmm0, xmm3);
            if (n > 2) {
                e_.vector(0x66, mul_wide, xmm2, wide_column(k, true));
                e_.vector(0x66, add_wide, xmm1, xmm2);
            }
        } else {
            e_.vector(0x66, add_wide, xmm0, wide_column(k, false));
            if (n > 2)
                e_.vector(0x66, add_wide, xmm1, wide_column(k, true));
        }
    }
    e_.vector(0x66, singles_to_doubles, xmm0, xmm0);
    if (n > 2) {
        e_.vector(0x66, singles_to_doubles, xmm1, xmm1);
        e_.vector(0, low_to_high, xmm0, xmm1);
    }
    no_nan(xmm0, xmm2);
    if (to != xmm0)
        e_.vector(0, movaps, to, xmm0);
}

bool AllegrexWriter::matrices(unsigned d, unsigned s, unsigned t, unsigned n) {
    if (n < 2)
        return false;
    const auto to = vfpu_matrix(d, n);
    switch (kind_) {
    case v_mmul: {
        wide_matrix(s, n);
        const auto from = vfpu_matrix(t, n);
        for (unsigned j = 0; j < n; j++)
            matrix_times(static_cast<Xmm>(xmm4 + j), from[j], n, n);
        // scatter changes xmm5, so what is there goes first.
        e_.vector(0, movaps, xmm0, xmm5);
        for (unsigned j = 0; j < n; j++)
            scatter(to[j], n, j == 1 ? xmm0 : static_cast<Xmm>(xmm4 + j));
        return true;
    }
    case v_mscl:
        e_.vector(0xF3, movss, xmm3, single(t));
        e_.vector(0, shufps, xmm3, xmm3, 0);
        [[fallthrough]];
    case v_mmov: {
        const auto from = vfpu_matrix(s, n);
        for (unsigned j = 0; j < n; j++) {
            const Xmm x = static_cast<Xmm>(xmm6 + j);
            collect(x, from[j], n);
            if (kind_ == v_mscl) {
                e_.vector(0, mulps, x, xmm3);
                no_nan(x, xmm0);
            }
        }
        for (unsigned j = 0; j < n; j++)
            scatter(to[j], n, static_cast<Xmm>(xmm6 + j));
        return true;
    }
    default:
        for (unsigned j = 0; j < n; j++) {
            for (unsigned i = 0; i < n; i++)
                e_.store(single(to[j][i]), kind_ == v_mone || (kind_ == v_midt && i == j) ? kOne : 0u);
        }
        return true;
    }
}

// ---- compare: a bit of CC per element, one for "any" and one for "all"

void AllegrexWriter::compare_vectors(unsigned s, unsigned t, unsigned n) {
    const std::uint32_t every = (1u << n) - 1;
    const unsigned condition = op_ & 15;
    if (condition == 0 || condition == 4) {
        e_.mov(rax, condition ? every : 0u);
    } else {
        const auto compare = [&](Xmm a, Xmm b, std::uint8_t how) { e_.vector(0, cmpps, a, b, how); };
        get_vector(xmm0, s, n);
        if (condition < 8) {
            get_vector(xmm1, t, n);
        } else if (condition == 8 || condition == 12) {
            e_.vector(0, xorps, xmm1, xmm1);
        } else {
            e_.vector(0, movaps, xmm1, constant(kValues.infinities));
        }
        if (condition >= 8 && (condition & 3) > 1)
            e_.vector(0, andps, xmm0, constant(kValues.magnitudes));
        Xmm result = xmm0;
        switch (condition) {
        case 1:
        case 8:
        case 10: compare(xmm0, xmm1, kEqual); break;
        case 2:
        case 15: compare(xmm0, xmm1, kLess); break;
        case 3: compare(xmm0, xmm1, kNotGreater); break;
        case 5:
        case 12:
        case 14: compare(xmm0, xmm1, kNotEqual); break;
        case 6:
            compare(xmm1, xmm0, kNotGreater);
            result = xmm1;
            break;
        case 7:
            compare(xmm1, xmm0, kLess);
            result = xmm1;
            break;
        case 9: compare(xmm0, xmm0, kNan); break;
        case 11: compare(xmm0, xmm1, kNotLess); break;
        default: compare(xmm0, xmm0, kNoNan); break;
        }
        e_.signs32(rax, result);
        e_.alu(Alu::And, rax, every);
    }
    e_.mov(rcx, 0u);
    e_.mov(rdx, 0u);
    e_.alu(Alu::Cmp, rax, every);
    e_.set(If::Equal, rcx);
    e_.test(rax, rax);
    e_.set(If::NotEqual, rdx);
    e_.shift(Shift::Shl, rcx, 5);
    e_.shift(Shift::Shl, rdx, 4);
    e_.alu(Alu::Or, rax, rcx);
    e_.alu(Alu::Or, rax, rdx);
    e_.load(rcx, control(vfpuctrl::cc));
    e_.alu(Alu::And, rcx, ~(every | 0x30));
    e_.alu(Alu::Or, rcx, rax);
    e_.store(control(vfpuctrl::cc), rcx);
}

// ---- what prefixes have no part in

bool AllegrexWriter::vector_memory() {
    const bool quad = kind_ == v_lvq || kind_ == v_svq;
    const unsigned low = op_ >> 16 & 31;
    const VfpuSingles regs = quad ? vfpu_vector(low | (op_ & 1) << 5, 4) : VfpuSingles{low | (op_ & 3) << 5};
    address(simm() & ~3u);
    reach(quad ? 16 : 4);
    switch (kind_) {
    case v_lvs:
        e_.load(rdx, kThere);
        e_.store(single(regs[0]), rdx);
        break;
    case v_svs:
        e_.load(rdx, single(regs[0]));
        e_.store(kThere, rdx);
        break;
    case v_lvq:
        e_.load128(xmm0, kThere);
        scatter(regs, 4, xmm0);
        break;
    default:
        collect(xmm0, regs, 4);
        e_.store128(kThere, xmm0);
        break;
    }
    return true;
}

bool AllegrexWriter::vector_moves() {
    static constexpr std::uint32_t kKept[4] = {0x000FFFFF, 0x000FFFFF, 0x00000FFF, 0x3F};
    const auto to_control = [&](unsigned number) {  // from eax
        if (number < 4) {
            e_.alu(Alu::And, rax, kKept[number]);
        } else if (number >= vfpuctrl::rcx0 && cpu_.exact_vectors_) {
            e_.alu(Alu::And, rax, 0xFFFFF);
            e_.alu(Alu::Or, rax, kOne);
        }
        e_.store(control(number), rax);
        if (number < 3)
            known_.prefixes = Prefixes::Unknown;
    };
    switch (kind_) {
    case v_mfv:
    case v_mtv: {
        const unsigned reg = op_ & 0xFF;
        if (reg >= 128 + vfpuctrl::count)
            return false;
        const Mem there = reg < 128 ? single(reg) : control(reg - 128);
        if (kind_ == v_mfv) {
            e_.load(rax, there);
            put(rt(), rax);
        } else {
            get(rax, rt());
            if (reg < 128) {
                e_.store(there, rax);
            } else {
                to_control(reg - 128);
            }
        }
        return true;
    }
    case v_mfvc:
        if ((op_ >> 8 & 127) >= vfpuctrl::count)
            return false;
        e_.load(rax, control(op_ >> 8 & 127));
        e_.store(single(op_ & 127), rax);
        return true;
    case v_mtvc:
        if ((op_ & 127) >= vfpuctrl::count)
            return false;
        e_.load(rax, single(op_ >> 8 & 127));
        to_control(op_ & 127);
        return true;
    default: {  // vpfxs, vpfxt, vpfxd
        const unsigned which = op_ >> 24 & 3;
        e_.store(control(which), op_ & kKept[which]);
        known_.prefixes = Prefixes::Some;
        return true;
    }
    }
}

// ---- the rest

bool AllegrexWriter::native_vector() {
    const unsigned n = (op_ >> 7 & 1) + (op_ >> 15 & 1) * 2 + 1;
    const unsigned d = op_ & 127;
    const unsigned s = op_ >> 8 & 127;
    const unsigned t = op_ >> 16 & 127;
    switch (kind_) {
    case v_mfv:
    case v_mtv:
    case v_mfvc:
    case v_mtvc:
    case v_pfxs:
    case v_pfxt:
    case v_pfxd: need_vfpu(); return vector_moves();
    case v_lvs:
    case v_svs:
    case v_lvq:
    case v_svq: need_vfpu(); return vector_memory();
    case v_nop:
    case v_sync:
    case v_flush: need_vfpu(); return true;
    default: break;
    }
    need_vfpu();
    if (cpu_.exact_vectors_ && calculates(kind_))
        return false;
    if (!no_prefixes())
        return false;

    const auto two = [&](std::uint32_t how, bool rounds) {
        get_vector(xmm0, s, n);
        get_vector(xmm1, t, n);
        e_.vector(0, how, xmm0, xmm1);
        if (rounds)
            no_nan(xmm0, xmm1);
        put_vector(d, n, xmm0);
        return true;
    };
    const auto with_number = [&](std::uint32_t how, Mem number) {
        get_vector(xmm0, s, n);
        e_.vector(0, how, xmm0, number);
        put_vector(d, n, xmm0);
        return true;
    };
    // `number` how the operand
    const auto number_with = [&](std::uint32_t how, Mem number) {
        get_vector(xmm1, s, n);
        e_.vector(0, movaps, xmm0, number);
        e_.vector(0, how, xmm0, xmm1);
        no_nan(xmm0, xmm1);
        put_vector(d, n, xmm0);
        return true;
    };
    // 1, -1 or 0: xmm0 compared with xmm1
    const auto sign_of = [&] {
        e_.vector(0, movaps, xmm2, xmm1);
        e_.vector(0, cmpps, xmm2, xmm0, kLess);  // the second is less
        e_.vector(0, cmpps, xmm0, xmm1, kLess);
        e_.vector(0, andps, xmm2, constant(kValues.ones));
        e_.vector(0, andps, xmm0, constant(kValues.minus_ones));
        e_.vector(0, orps, xmm0, xmm2);
        put_vector(d, n, xmm0);
        return true;
    };
    const auto fill = [&](unsigned to, unsigned count, std::uint32_t value) {
        store_constant(to, count, {value, value, value, value});
        return true;
    };

    switch (kind_) {
    case v_add: return two(addps, true);
    case v_sub: return two(subps, true);
    case v_mul: return two(mulps, true);
    case v_div: return two(divps, true);
    case v_min:
    case v_max:
        get_vector(xmm0, t, n);
        get_vector(xmm1, s, n);
        e_.vector(0, movaps, xmm2, xmm0);
        e_.vector(0, cmpps, xmm2, xmm1, kNan);
        e_.signs32(rax, xmm2);
        e_.test(rax, rax);
        otherwise(If::NotEqual);  // the order of NaNs is another one
        e_.vector(0, kind_ == v_min ? minps : maxps, xmm0, xmm1);
        put_vector(d, n, xmm0);
        return true;
    case v_sge:
        get_vector(xmm1, s, n);
        get_vector(xmm0, t, n);
        e_.vector(0, cmpps, xmm0, xmm1, kNotGreater);
        e_.vector(0, andps, xmm0, constant(kValues.ones));
        put_vector(d, n, xmm0);
        return true;
    case v_slt:
        get_vector(xmm0, s, n);
        get_vector(xmm1, t, n);
        e_.vector(0, cmpps, xmm0, xmm1, kLess);
        e_.vector(0, andps, xmm0, constant(kValues.ones));
        put_vector(d, n, xmm0);
        return true;
    case v_scmp:
        get_vector(xmm0, s, n);
        get_vector(xmm1, t, n);
        return sign_of();
    case v_sgn:
        get_vector(xmm0, s, n);
        e_.vector(0, xorps, xmm1, xmm1);
        return sign_of();
    case v_dot: dot(d, s, t, n, false); return true;
    case v_hdp: dot(d, s, t, n, true); return true;
    case v_scl:
        get_vector(xmm0, s, n);
        e_.vector(0xF3, movss, xmm1, single(t));
        e_.vector(0, shufps, xmm1, xmm1, 0);
        e_.vector(0, mulps, xmm0, xmm1);
        no_nan(xmm0, xmm1);
        put_vector(d, n, xmm0);
        return true;
    case v_det:
        if (n != 2)
            return false;
        sum(xmm0, {{false, 0, 1}, {true, 1, 0}}, s, t, 2);
        e_.vector(0xF3, movss_store, xmm0, single(d));
        return true;
    case v_crs:
        if (n != 3)
            return false;
        get_vector(xmm0, s, 3);
        get_vector(xmm1, t, 3);
        e_.vector(0x66, pshufd, xmm0, xmm0, 0b11'00'10'01);
        e_.vector(0x66, pshufd, xmm1, xmm1, 0b11'01'00'10);
        e_.vector(0, mulps, xmm0, xmm1);
        no_nan(xmm0, xmm1);
        put_vector(d, 3, xmm0);
        return true;
    case v_crsp: {
        if (n < 3)
            return false;
        if (n == 3) {
            sum(xmm6, {{false, 1, 2}, {true, 2, 1}}, s, t, 3);
            sum(xmm7, {{false, 2, 0}, {true, 0, 2}}, s, t, 3);
            sum(xmm8, {{false, 0, 1}, {true, 1, 0}}, s, t, 3);
        } else {
            sum(xmm6, {{false, 0, 3}, {false, 1, 2}, {true, 2, 1}, {false, 3, 0}}, s, t, 4);
            sum(xmm7, {{true, 0, 2}, {false, 1, 3}, {false, 2, 0}, {false, 3, 1}}, s, t, 4);
            sum(xmm8, {{false, 0, 1}, {true, 1, 0}, {false, 2, 3}, {false, 3, 2}}, s, t, 4);
            sum(xmm9, {{true, 0, 0}, {true, 1, 1}, {true, 2, 2}, {false, 3, 3}}, s, t, 4);
        }
        const VfpuSingles regs = vfpu_vector(d, n);
        for (unsigned i = 0; i < n; i++)
            e_.vector(0xF3, movss_store, static_cast<Xmm>(xmm6 + i), single(regs[i]));
        return true;
    }
    case v_cmp: compare_vectors(s, t, n); return true;

    case v_mov:
        get_vector(xmm0, s, n);
        put_vector(d, n, xmm0);
        return true;
    case v_abs: return with_number(andps, constant(kValues.magnitudes));
    case v_neg: return with_number(xorps, constant(kValues.signs));
    case v_sat0:
        get_vector(xmm1, s, n);
        e_.vector(0, movaps, xmm2, xmm1);
        e_.vector(0, xorps, xmm0, xmm0);
        e_.vector(0, cmpps, xmm2, xmm0, kNotGreater);
        e_.vector(0, andnps, xmm2, xmm1);
        e_.vector(0, movaps, xmm0, constant(kValues.ones));
        e_.vector(0, minps, xmm0, xmm2);  // the second when there is a NaN
        put_vector(d, n, xmm0);
        return true;
    case v_sat1:
        get_vector(xmm1, s, n);
        e_.vector(0, movaps, xmm2, constant(kValues.minus_ones));
        e_.vector(0, maxps, xmm2, xmm1);
        e_.vector(0, movaps, xmm0, constant(kValues.ones));
        e_.vector(0, minps, xmm0, xmm2);
        put_vector(d, n, xmm0);
        return true;
    case v_ocp: return number_with(subps, constant(kValues.ones));
    case v_rcp: return number_with(divps, constant(kValues.ones));
    case v_nrcp: return number_with(divps, constant(kValues.minus_ones));
    case v_sqrt:
        get_vector(xmm1, s, n);
        e_.vector(0, sqrtps, xmm0, xmm1);
        no_nan(xmm0, xmm1);
        put_vector(d, n, xmm0);
        return true;
    case v_rsq: {  // both steps in doubles
        const VfpuSingles from = vfpu_vector(s, n);
        const VfpuSingles to = vfpu_vector(d, n);
        e_.vector(0, movaps, xmm3, constant(kValues.ones));
        e_.vector(0xF3, singles_to_doubles, xmm3, xmm3);
        for (unsigned i = 0; i < n; i++) {
            const Xmm x = static_cast<Xmm>(xmm6 + i);
            e_.vector(0xF3, singles_to_doubles, xmm0, single(from[i]));
            e_.vector(0xF2, sqrt_wide, xmm0, xmm0);
            e_.vector(0, movaps, x, xmm3);
            e_.vector(0xF2, div_wide, x, xmm0);
            e_.vector(0xF2, singles_to_doubles, x, x);
            no_nan(x, xmm0);
        }
        for (unsigned i = 0; i < n; i++)
            e_.vector(0xF3, movss_store, static_cast<Xmm>(xmm6 + i), single(to[i]));
        return true;
    }
    case v_bfy1:
    case v_bfy2: {
        const bool pairs = kind_ == v_bfy1;
        if (n != 4 && !(pairs && n == 2))
            return false;
        get_vector(xmm2, s, n);
        e_.vector(0x66, pshufd, xmm0, xmm2, pairs ? 0b10'10'00'00 : 0b01'00'01'00);
        e_.vector(0x66, pshufd, xmm1, xmm2, pairs ? 0b11'11'01'01 : 0b11'10'11'10);
        e_.vector(0, xorps, xmm1, pairs ? constant(kValues.odd_signs) : constant(kValues.last_signs));
        e_.vector(0, addps, xmm0, xmm1);
        no_nan(xmm0, xmm1);
        put_vector(d, n, xmm0);
        return true;
    }
    case v_fad:
    case v_avg: {
        const VfpuSingles from = vfpu_vector(s, n);
        e_.vector(0, xorps, xmm0, xmm0);
        for (unsigned i = 0; i < n; i++) {
            e_.vector(0xF3, singles_to_doubles, xmm1, single(from[i]));
            e_.vector(0xF2, add_wide, xmm0, xmm1);
        }
        if (kind_ == v_avg) {
            e_.mov64(rax, std::bit_cast<std::uint64_t>(static_cast<double>(n)));
            e_.mov64(xmm1, rax);
            e_.vector(0xF2, div_wide, xmm0, xmm1);
        }
        e_.vector(0xF2, singles_to_doubles, xmm0, xmm0);
        no_nan(xmm0, xmm1);
        e_.vector(0xF3, movss_store, xmm0, single(d));
        return true;
    }

    case v_zero: return fill(d, n, 0);
    case v_one: return fill(d, n, kOne);
    case v_idt: {
        std::array<std::uint32_t, 4> values{};
        values[d & (n == 2 ? 1 : 3)] = kOne;
        store_constant(d, n, values);
        return true;
    }
    case v_cst: return (op_ >> 16 & 31) < 20 && fill(d, n, vfpu_constant(op_ >> 16 & 31));
    case v_iim: return fill(t, 1, std::bit_cast<std::uint32_t>(static_cast<float>(static_cast<std::int16_t>(op_))));
    case v_fim: return fill(t, 1, vfpu_from_half(op_ & 0xFFFF));

    case v_i2f:  // rounded once: the scale is a power of two
    case v_f2in:
    case v_f2iz: {
        const std::uint32_t scale = op_ >> 16 & 31;
        get_vector(xmm0, s, n);
        if (kind_ == v_i2f)
            e_.vector(0, from_words, xmm0, xmm0);
        if (scale) {
            broadcast(xmm1, (kind_ == v_i2f ? 127 - scale : 127 + scale) << 23);
            e_.vector(0, mulps, xmm0, xmm1);
        }
        if (kind_ != v_i2f) {
            e_.vector(kind_ == v_f2in ? 0x66 : 0xF3, from_words, xmm0, xmm0);
            e_.vector(0, movaps, xmm1, constant(kValues.signs));
            e_.vector(0x66, same_words, xmm1, xmm0);
            e_.signs32(rax, xmm1);
            e_.test(rax, rax);
            otherwise(If::NotEqual);  // it may not fit
        }
        put_vector(d, n, xmm0);
        return true;
    }
    case v_cmovt:
    case v_cmovf: {
        const unsigned bit = op_ >> 16 & 7;
        if (bit > 5)
            return false;
        Label skip;
        e_.test(control(vfpuctrl::cc), 1u << bit);
        e_.jump(kind_ == v_cmovt ? If::Equal : If::NotEqual, skip);
        get_vector(xmm0, s, n);
        put_vector(d, n, xmm0);
        e_.bind(skip);
        return true;
    }

    case v_mmul:
    case v_mscl:
    case v_mmov:
    case v_midt:
    case v_mzero:
    case v_mone: return matrices(d, s, t, n);
    case v_tfm2:
    case v_tfm3:
    case v_tfm4: {
        const unsigned side = (op_ >> 23 & 3) + 1;
        if (n != side && n + 1 != side)
            return false;
        const VfpuSingles regs = vfpu_vector(t, n);
        wide_matrix(s, side);
        matrix_times(xmm0, regs, n, side);
        put_vector(d, side, xmm0);
        return true;
    }
    default: return false;
    }
}

}  // namespace vitaemu
