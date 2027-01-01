// The vector unit. Results are correctly rounded from double precision, and random numbers are ours. With
// Allegrex::exact_vectors they are those of a PSP (vfpu_exact.h); in between are the functions of VfpuOps from `plus`
// on.
#include "cpu/allegrex/vfpu.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numbers>
#include <string>

#include "cpu/allegrex/allegrex.h"
#include "cpu/allegrex/vfpu_exact.h"

namespace vitaemu {
namespace {

constexpr std::uint32_t kSign = 0x80000000, kDefaultNan = 0x7FC00000, kOne = 0x3F800000;
constexpr double kHalfPi = 1.57079632679489661923;

float f32(std::uint32_t v) { return std::bit_cast<float>(v); }
std::uint32_t u32(float v) { return std::bit_cast<std::uint32_t>(v); }
// A computed value: one place decides how it is rounded and what a new NaN looks like.
std::uint32_t rounded(double v) { return std::isnan(v) ? kDefaultNan : u32(static_cast<float>(v)); }

unsigned vd(std::uint32_t op) { return op & 127; }
unsigned vs(std::uint32_t op) { return op >> 8 & 127; }
unsigned vt(std::uint32_t op) { return op >> 16 & 127; }
unsigned vsize(std::uint32_t op) { return (op >> 7 & 1) + (op >> 15 & 1) * 2 + 1; }

enum class Fn { rcp, rsq, sin, cos, exp2, log2, sqrt, asin, nrcp, nsin, rexp2 };

// sin and cos of x quarter turns, exact at the whole ones.
double quarter_turns(double x, bool cosine) {
    if (!std::isfinite(x))
        return std::numeric_limits<double>::quiet_NaN();
    double r = std::fmod(x, 4.0);
    const double quarter = std::nearbyint(r);
    r = (r - quarter) * kHalfPi;
    const int q = (static_cast<int>(quarter) + (cosine ? 1 : 0)) & 3;
    const double v = q & 1 ? std::cos(r) : std::sin(r);
    return q & 2 ? -v + 0.0 : v + 0.0;
}

std::uint32_t vfpu_function(Fn fn, std::uint32_t bits) {
    const double x = f32(bits);
    switch (fn) {
    case Fn::rcp: return rounded(1 / x);
    case Fn::rsq: return rounded(1 / std::sqrt(x));
    case Fn::sin: return rounded(quarter_turns(x, false));
    case Fn::cos: return rounded(quarter_turns(x, true));
    case Fn::exp2: return rounded(std::exp2(x));
    case Fn::log2: return rounded(std::log2(x));
    case Fn::sqrt: return rounded(std::sqrt(x));
    case Fn::asin: return rounded(std::asin(x) / kHalfPi);
    case Fn::nrcp: return rounded(-1 / x);
    case Fn::nsin: return rounded(-quarter_turns(x, false));
    default: return rounded(std::exp2(-x));
    }
}

// vcst's constants, by their number; 0 is zero.
constexpr double kConstants[20] = {
    0,
    3.4028234663852886e38,   // the largest float
    std::numbers::sqrt2,     // root 2
    0.70710678118654752440,  // root 1/2
    1.12837916709551257390,  // 2 / root pi
    0.63661977236758134308,  // 2 / pi
    std::numbers::inv_pi,    // 1 / pi
    0.78539816339744830962,  // pi / 4
    1.57079632679489661923,  // pi / 2
    std::numbers::pi,        // pi
    std::numbers::e,         // e
    std::numbers::log2e,     // log2 e
    std::numbers::log10e,    // log10 e
    std::numbers::ln2,       // ln 2
    std::numbers::ln10,      // ln 10
    6.28318530717958647693,  // 2 pi
    0.52359877559829887308,  // pi / 6
    0.30102999566398119521,  // log10 2
    3.32192809488736234787,  // log2 10
    0.86602540378443864676,  // root 3 / 2
};

float half_to_float(std::uint32_t h) {
    const std::uint32_t sign = (h & 0x8000) << 16;
    const std::uint32_t exponent = h >> 10 & 31;
    const std::uint32_t mantissa = h & 0x3FF;
    if (exponent == 31)
        return f32(sign | 0x7F800000 | mantissa << 13);
    if (exponent == 0)
        return f32(sign | u32(static_cast<float>(mantissa) * 0x1p-24f));
    return f32(sign | (exponent + 112) << 23 | mantissa << 13);
}

// Towards zero.
std::uint32_t float_to_half(std::uint32_t bits) {
    const std::uint32_t sign = bits >> 16 & 0x8000;
    const std::uint32_t magnitude = bits & 0x7FFFFFFF;
    if (magnitude > 0x7F800000)
        return sign | 0x7E00;
    if (magnitude >= 0x47800000)  // 65536 and up
        return sign | 0x7C00;
    if (magnitude < 0x38800000)  // below 2^-14: a denormal half
        return sign | static_cast<std::uint32_t>(f32(magnitude) * 0x1p24f);
    return sign | (magnitude - (112u << 23)) >> 13;
}

std::uint32_t exact_function(Fn fn, std::uint32_t bits) {
    switch (fn) {
    case Fn::rcp: return vfpu_exact::reciprocal(bits);
    case Fn::rsq: return vfpu_exact::reciprocal_root(bits);
    case Fn::sin: return vfpu_exact::sine(bits);
    case Fn::cos: return vfpu_exact::cosine(bits);
    case Fn::exp2: return vfpu_exact::power(bits);
    case Fn::log2: return vfpu_exact::logarithm(bits);
    case Fn::sqrt: return vfpu_exact::root(bits);
    case Fn::asin: return vfpu_exact::arcsine(bits);
    case Fn::nrcp: return vfpu_exact::reciprocal(bits ^ kSign);
    case Fn::nsin: return vfpu_exact::sine(bits ^ kSign);
    default: return vfpu_exact::power(bits ^ kSign);
    }
}

}  // namespace

void VfpuState::reset(bool exact) {
    *this = VfpuState{};
    ctrl[vfpuctrl::spfx] = ctrl[vfpuctrl::tpfx] = kVfpuSamePrefix;
    ctrl[vfpuctrl::cc] = 0x3F;
    if (exact)
        vfpu_exact::start(*reinterpret_cast<vfpu_exact::Random*>(&ctrl[vfpuctrl::rcx0]));
}

VfpuSingles vfpu_vector(unsigned name, unsigned n) {
    if (n == 1)
        return {name & 127};
    const unsigned matrix = name & 0x1C;
    const unsigned column = name & 3;
    const unsigned turned = name >> 5 & 1;
    const unsigned first = n == 3 ? name >> 6 & 1 : name >> 5 & 2;
    VfpuSingles regs{};
    for (unsigned i = 0; i < n; i++) {
        const unsigned along = (first + i) & 3;
        regs[i] = matrix | (turned ? column << 5 | along : along << 5 | column);
    }
    return regs;
}

std::array<VfpuSingles, 4> vfpu_matrix(unsigned name, unsigned n) {
    std::array<VfpuSingles, 4> regs{};
    for (unsigned j = 0; j < n; j++)
        regs[j] = vfpu_vector((name & ~3u) | ((name + j) & 3), n);
    return regs;
}

std::uint32_t vfpu_constant(unsigned number) { return rounded(kConstants[number]); }
std::uint32_t vfpu_from_half(std::uint32_t half) { return u32(half_to_float(half)); }

struct VfpuOps {
    using Values = std::array<std::uint32_t, 4>;
    static std::uint32_t* v(Allegrex& c) { return c.vfpu.v; }
    static std::uint32_t* ctrl(Allegrex& c) { return c.vfpu.ctrl; }

    static bool usable(Allegrex& c) {
        if (c.cop0[c0::status] & c0status::cu2)
            return true;
        c.raise(excode::unusable, 2);
        return false;
    }
    static void not_modelled(Allegrex& c, const char* what) { c.stop("unknown value", what); }
    // Prefixes last for one instruction.
    static void done(Allegrex& c) {
        ctrl(c)[vfpuctrl::spfx] = ctrl(c)[vfpuctrl::tpfx] = kVfpuSamePrefix;
        ctrl(c)[vfpuctrl::dpfx] = 0;
    }
    static bool plain(Allegrex& c) {
        if (ctrl(c)[vfpuctrl::spfx] == kVfpuSamePrefix && ctrl(c)[vfpuctrl::tpfx] == kVfpuSamePrefix &&
            ctrl(c)[vfpuctrl::dpfx] == 0)
            return true;
        not_modelled(c, "a prefix on this vector operation is not modelled");
        return false;
    }

    static Values read(Allegrex& c, unsigned name, unsigned n) {
        const VfpuSingles regs = vfpu_vector(name, n);
        Values out{};
        for (unsigned i = 0; i < n; i++)
            out[i] = v(c)[regs[i]];
        return out;
    }
    // Operands as the prefix `which` leaves them: a constant, or an element of the vector,
    // without its sign or turned over.
    static bool prefixed(Allegrex& c, unsigned which, const Values& raw, unsigned n, Values& out) {
        static constexpr float kSmall[8] = {0, 1, 2, 0.5f, 3, 1.0f / 3, 0.25f, 1.0f / 6};
        const std::uint32_t p = ctrl(c)[which];
        for (unsigned i = 0; i < n; i++) {
            const unsigned from = p >> (2 * i) & 3;
            const unsigned magnitude = p >> (8 + i) & 1;
            if (p >> (12 + i) & 1) {
                out[i] = u32(kSmall[from + 4 * magnitude]);
            } else if (from >= n) {
                not_modelled(c, "a prefix takes an element from outside the vector");
                return false;
            } else {
                out[i] = magnitude ? raw[from] & ~kSign : raw[from];
            }
            if (p >> (16 + i) & 1)
                out[i] ^= kSign;
        }
        return true;
    }
    static bool source(Allegrex& c, unsigned which, unsigned name, unsigned n, Values& out) {
        return prefixed(c, which, read(c, name, n), n, out);
    }
    static bool s_of(Allegrex& c, std::uint32_t op, unsigned n, Values& out) {
        return source(c, vfpuctrl::spfx, vs(op), n, out);
    }
    static bool t_of(Allegrex& c, std::uint32_t op, unsigned n, Values& out) {
        return source(c, vfpuctrl::tpfx, vt(op), n, out);
    }
    // Writes n results under the target prefix, which clamps and masks, and ends the
    // prefixes. Elements whose bit is not in `which` stay as they are.
    static void write(Allegrex& c, unsigned name, unsigned n, const Values& values, bool integer = false,
                      unsigned which = 0xF) {
        const std::uint32_t p = ctrl(c)[vfpuctrl::dpfx];
        const VfpuSingles regs = vfpu_vector(name, n);
        for (unsigned i = 0; i < n; i++) {
            if (!(which >> i & 1) || (p >> (8 + i) & 1))
                continue;
            std::uint32_t value = values[i];
            const unsigned clamp = p >> (2 * i) & 3;
            if (clamp & 1) {
                if (integer) {
                    not_modelled(c, "clamping an integer result is not modelled");
                    return;
                }
                const float low = clamp == 1 ? 0.0f : -1.0f;
                const float x = f32(value);
                if (x < low) {
                    value = u32(low);
                } else if (x > 1.0f) {
                    value = kOne;
                }
            }
            v(c)[regs[i]] = value;
        }
        done(c);
    }

    // ------------------------------------------------------------ element by element
    template <typename F>
    static void two(Allegrex& c, std::uint32_t op, const F& f) {
        if (!usable(c))
            return;
        const unsigned n = vsize(op);
        Values s;
        Values t;
        Values d;
        if (!s_of(c, op, n, s) || !t_of(c, op, n, t))
            return;
        for (unsigned i = 0; i < n; i++)
            d[i] = f(s[i], t[i]);
        write(c, vd(op), n, d);
    }
    static double d(std::uint32_t x) { return f32(x); }
    // The arithmetic, either way.
    static bool exact(const Allegrex& c) { return c.exact_vectors_; }
    static std::uint32_t plus(const Allegrex& c, std::uint32_t a, std::uint32_t b) {
        return exact(c) ? vfpu_exact::plus(a, b) : rounded(d(a) + d(b));
    }
    static std::uint32_t minus(const Allegrex& c, std::uint32_t a, std::uint32_t b) {
        return exact(c) ? vfpu_exact::plus(a, b ^ kSign) : rounded(d(a) - d(b));
    }
    static std::uint32_t times(const Allegrex& c, std::uint32_t a, std::uint32_t b) {
        return exact(c) ? vfpu_exact::times(a, b) : rounded(d(a) * d(b));
    }
    static std::uint32_t over(const Allegrex& c, std::uint32_t a, std::uint32_t b) {
        return exact(c) ? vfpu_exact::over(a, b) : rounded(d(a) / d(b));
    }
    static std::uint32_t function(const Allegrex& c, Fn fn, std::uint32_t a) {
        return exact(c) ? exact_function(fn, a) : vfpu_function(fn, a);
    }
    // The sum of n products. What is past them counts as 0 with a PSP's numbers.
    static std::uint32_t products(const Allegrex& c, const Values& a, const Values& b, unsigned n) {
        if (exact(c)) {
            Values x = {};
            Values y = {};
            std::copy_n(a.begin(), n, x.begin());
            std::copy_n(b.begin(), n, y.begin());
            return vfpu_exact::dot(x, y);
        }
        double sum = 0;
        for (unsigned i = 0; i < n; i++)
            sum += d(a[i]) * d(b[i]);
        return rounded(sum);
    }
    static void vadd(Allegrex& c, std::uint32_t op) {
        two(c, op, [&](std::uint32_t a, std::uint32_t b) { return plus(c, a, b); });
    }
    static void vsub(Allegrex& c, std::uint32_t op) {
        two(c, op, [&](std::uint32_t a, std::uint32_t b) { return minus(c, a, b); });
    }
    static void vmul(Allegrex& c, std::uint32_t op) {
        two(c, op, [&](std::uint32_t a, std::uint32_t b) { return times(c, a, b); });
    }
    static void vdiv(Allegrex& c, std::uint32_t op) {
        two(c, op, [&](std::uint32_t a, std::uint32_t b) { return over(c, a, b); });
    }
    // With a NaN the two are ordered as sign and magnitude.
    static bool below(std::uint32_t a, std::uint32_t b) {
        if (!std::isnan(f32(a)) && !std::isnan(f32(b)))
            return f32(a) < f32(b);
        const auto key = [](std::uint32_t x) {
            return x & kSign ? -static_cast<std::int64_t>(x & ~kSign) : static_cast<std::int64_t>(x);
        };
        return key(a) < key(b);
    }
    static void vmin(Allegrex& c, std::uint32_t op) {
        two(c, op, [](std::uint32_t a, std::uint32_t b) { return below(b, a) ? b : a; });
    }
    static void vmax(Allegrex& c, std::uint32_t op) {
        two(c, op, [](std::uint32_t a, std::uint32_t b) { return below(a, b) ? b : a; });
    }
    static void vsge(Allegrex& c, std::uint32_t op) {
        two(c, op, [](std::uint32_t a, std::uint32_t b) { return f32(a) >= f32(b) ? kOne : 0; });
    }
    static void vslt(Allegrex& c, std::uint32_t op) {
        two(c, op, [](std::uint32_t a, std::uint32_t b) { return f32(a) < f32(b) ? kOne : 0; });
    }
    static std::uint32_t sign_of(double x) {
        if (x > 0)
            return kOne;
        return x < 0 ? kOne | kSign : 0;
    }
    static void vscmp(Allegrex& c, std::uint32_t op) {
        two(c, op, [](std::uint32_t a, std::uint32_t b) { return sign_of(d(a) - d(b)); });
    }

    template <typename F>
    static void one(Allegrex& c, std::uint32_t op, const F& f) {
        if (!usable(c))
            return;
        const unsigned n = vsize(op);
        Values s;
        Values out;
        if (!s_of(c, op, n, s))
            return;
        for (unsigned i = 0; i < n; i++)
            out[i] = f(s[i]);
        write(c, vd(op), n, out);
    }
    static void vmov(Allegrex& c, std::uint32_t op) {
        one(c, op, [](std::uint32_t a) { return a; });
    }
    static void vabs(Allegrex& c, std::uint32_t op) {
        one(c, op, [](std::uint32_t a) { return a & ~kSign; });
    }
    static void vneg(Allegrex& c, std::uint32_t op) {
        one(c, op, [](std::uint32_t a) { return a ^ kSign; });
    }
    static void vsat0(Allegrex& c, std::uint32_t op) {
        one(c, op, [](std::uint32_t a) -> std::uint32_t {
            if (f32(a) <= 0)
                return 0;
            return f32(a) > 1 ? kOne : a;
        });
    }
    static void vsat1(Allegrex& c, std::uint32_t op) {
        one(c, op, [](std::uint32_t a) {
            if (f32(a) < -1)
                return kOne | kSign;
            return f32(a) > 1 ? kOne : a;
        });
    }
    static void vocp(Allegrex& c, std::uint32_t op) {
        one(c, op, [&](std::uint32_t a) { return minus(c, kOne, a); });
    }
    static void vsgn(Allegrex& c, std::uint32_t op) {
        one(c, op, [](std::uint32_t a) { return sign_of(d(a)); });
    }
    template <Fn fn>
    static void function(Allegrex& c, std::uint32_t op) {
        one(c, op, [&](std::uint32_t a) { return function(c, fn, a); });
    }
    // On a PSP these three are the plain function with the prefix that turns the operand's sign over, always, so that
    // a prefix of the program's that does the same changes nothing.
    template <Fn fn>
    static void turned(Allegrex& c, std::uint32_t op) {
        if (!usable(c))
            return;
        if (exact(c))
            ctrl(c)[vfpuctrl::spfx] &= ~0xF0000u;
        function<fn>(c, op);
    }

    // ------------------------------------------------------------ made, not computed from operands
    static void fill(Allegrex& c, std::uint32_t op, std::uint32_t value) {
        if (!usable(c))
            return;
        const Values out = {value, value, value, value};
        write(c, vd(op), vsize(op), out);
    }
    static void vzero(Allegrex& c, std::uint32_t op) { fill(c, op, 0); }
    static void vone(Allegrex& c, std::uint32_t op) { fill(c, op, kOne); }
    static void vidt(Allegrex& c, std::uint32_t op) {
        if (!usable(c))
            return;
        const unsigned n = vsize(op);
        const unsigned at = vd(op) & (n == 2 ? 1 : 3);
        Values out = {};
        if (at < n)
            out[at] = kOne;
        write(c, vd(op), n, out);
    }
    static void vcst(Allegrex& c, std::uint32_t op) {
        const unsigned which = op >> 16 & 31;
        if (which >= 20) {
            not_modelled(c, "vcst has no constant of that number");
        } else {
            fill(c, op, vfpu_constant(which));
        }
    }
    static void viim(Allegrex& c, std::uint32_t op) {
        if (!usable(c))
            return;
        const Values out = {u32(static_cast<float>(static_cast<std::int16_t>(op)))};
        write(c, vt(op), 1, out);
    }
    static void vfim(Allegrex& c, std::uint32_t op) {
        if (!usable(c))
            return;
        const Values out = {vfpu_from_half(op & 0xFFFF)};
        write(c, vt(op), 1, out);
    }
    // Ours: a generator of one word, kept in the first of the random registers.
    static std::uint32_t random(Allegrex& c) {
        std::uint32_t z = ctrl(c)[vfpuctrl::rcx0] += 0x9E3779B9;
        z = (z ^ z >> 16) * 0x85EBCA6B;
        z = (z ^ z >> 13) * 0xC2B2AE35;
        return z ^ z >> 16;
    }
    static vfpu_exact::Random& random_state(Allegrex& c) {
        return *reinterpret_cast<vfpu_exact::Random*>(&ctrl(c)[vfpuctrl::rcx0]);
    }
    static void vrnds(Allegrex& c, std::uint32_t op) {
        Values s;
        if (!usable(c) || !s_of(c, op, 1, s))
            return;
        if (exact(c)) {
            vfpu_exact::seed(random_state(c), s[0]);
        } else {
            ctrl(c)[vfpuctrl::rcx0] = s[0];
        }
        done(c);
    }
    static void draw(Allegrex& c, std::uint32_t op, std::uint32_t keep, std::uint32_t set) {
        if (!usable(c))
            return;
        Values out = {};
        const unsigned n = vsize(op);
        for (unsigned i = 0; i < n; i++)  // a PSP begins with the last element
            out[exact(c) ? n - 1 - i : i] = ((exact(c) ? vfpu_exact::draw(random_state(c)) : random(c)) & keep) | set;
        write(c, vd(op), vsize(op), out, true);
    }
    static void vrndi(Allegrex& c, std::uint32_t op) { draw(c, op, 0xFFFFFFFF, 0); }
    static void vrndf1(Allegrex& c, std::uint32_t op) { draw(c, op, 0x007FFFFF, kOne); }        // from 1 up to 2
    static void vrndf2(Allegrex& c, std::uint32_t op) { draw(c, op, 0x007FFFFF, 0x40000000); }  // from 2 up to 4

    // ------------------------------------------------------------ across the elements
    static void single(Allegrex& c, std::uint32_t op, std::uint32_t value) {
        const Values out = {value};
        write(c, vd(op), 1, out);
    }
    static void dot(Allegrex& c, std::uint32_t op, bool homogeneous) {
        if (!usable(c))
            return;
        const unsigned n = vsize(op);
        Values s;
        Values t;
        if (!s_of(c, op, n, s) || !t_of(c, op, n, t))
            return;
        if (homogeneous)
            s[n - 1] = kOne;
        single(c, op, products(c, s, t, n));
    }
    static void vdot(Allegrex& c, std::uint32_t op) { dot(c, op, false); }
    static void vhdp(Allegrex& c, std::uint32_t op) { dot(c, op, true); }
    static void sum(Allegrex& c, std::uint32_t op, bool average) {
        if (!usable(c))
            return;
        const unsigned n = vsize(op);
        Values s;
        if (!s_of(c, op, n, s))
            return;
        if (exact(c)) {
            const std::uint32_t part = !average || n == 1 ? kOne : u32(1.0f / static_cast<float>(n));
            single(c, op, products(c, s, {part, part, part, part}, n));
            return;
        }
        double total = 0;
        for (unsigned i = 0; i < n; i++)
            total += d(s[i]);
        single(c, op, rounded(average ? total / n : total));
    }
    static void vfad(Allegrex& c, std::uint32_t op) { sum(c, op, false); }
    static void vavg(Allegrex& c, std::uint32_t op) { sum(c, op, true); }
    static void vscl(Allegrex& c, std::uint32_t op) {
        if (!usable(c))
            return;
        const unsigned n = vsize(op);
        Values s;
        Values t;
        Values out;
        Values scalar;
        scalar.fill(read(c, vt(op), 1)[0]);
        if (!s_of(c, op, n, s) || !prefixed(c, vfpuctrl::tpfx, scalar, n, t))
            return;
        for (unsigned i = 0; i < n; i++)
            out[i] = times(c, s[i], t[i]);
        write(c, vd(op), n, out);
    }
    // Sizes an operation exists in: bit n for n elements.
    static bool sized(Allegrex& c, std::uint32_t op, unsigned sizes) {
        if (sizes >> vsize(op) & 1)
            return true;
        c.reserved(op);
        return false;
    }
    static void vdet(Allegrex& c, std::uint32_t op) {
        Values s;
        Values t;
        if (!usable(c) || !sized(c, op, 1 << 2) || !s_of(c, op, 2, s) || !t_of(c, op, 2, t))
            return;
        single(c, op,
               exact(c) ? products(c, s, {t[1], t[0] ^ kSign}, 2) : rounded(d(s[0]) * d(t[1]) - d(s[1]) * d(t[0])));
    }
    static void vcrs(Allegrex& c, std::uint32_t op) {
        Values s;
        Values t;
        if (!usable(c) || !sized(c, op, 1 << 3) || !s_of(c, op, 3, s) || !t_of(c, op, 3, t))
            return;
        const Values out = {times(c, s[1], t[2]), times(c, s[2], t[0]), times(c, s[0], t[1])};
        write(c, vd(op), 3, out);
    }
    // The cross product of triples, the product of quaternions (x, y, z, w) of quads.
    static void vcrsp(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        Values s;
        Values t;
        if (!usable(c) || !sized(c, op, 1 << 3 | 1 << 4) || !s_of(c, op, n, s) || !t_of(c, op, n, t))
            return;
        Values out;
        if (exact(c)) {  // sums of products with the signs of t's elements changed. A triple has four of them too:
            if (n == 3)
                s[3] = 0;  // the last is this by t's last element
            const std::uint32_t x = t[0];
            const std::uint32_t y = t[1];
            const std::uint32_t z = t[2];
            const std::uint32_t w = n == 4 ? t[3] : 0;
            const std::uint32_t no = n == 4 ? kSign : 0;
            const Values by[4] = {{w, z, y ^ kSign, n == 4 ? x : 0},
                                  {z ^ kSign, w, x, n == 4 ? y : 0},
                                  {y, x ^ kSign, w, z},
                                  {x ^ no, y ^ no, z ^ no, w}};
            for (unsigned i = 0; i < n; i++)
                out[i] = vfpu_exact::dot(s, by[i]);
            write(c, vd(op), n, out);
            return;
        }
        const double x = d(s[0]);
        const double y = d(s[1]);
        const double z = d(s[2]);
        const double a = d(t[0]);
        const double b = d(t[1]);
        const double e = d(t[2]);
        if (n == 3) {
            out[0] = rounded(y * e - z * b);
            out[1] = rounded(z * a - x * e);
            out[2] = rounded(x * b - y * a);
        } else {
            const double w = d(s[3]);
            const double f = d(t[3]);
            out[0] = rounded(x * f + y * e - z * b + w * a);
            out[1] = rounded(-x * e + y * f + z * a + w * b);
            out[2] = rounded(x * b - y * a + z * f + w * e);
            out[3] = rounded(-x * a - y * b - z * e + w * f);
        }
        write(c, vd(op), n, out);
    }
    // Sums and differences of pairs.
    static void vbfy1(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        Values s;
        Values out;
        if (!usable(c) || !sized(c, op, 1 << 2 | 1 << 4) || !s_of(c, op, n, s))
            return;
        for (unsigned i = 0; i < n; i += 2) {
            out[i] = plus(c, s[i], s[i + 1]);
            out[i + 1] = minus(c, s[i], s[i + 1]);
        }
        write(c, vd(op), n, out);
    }
    static void vbfy2(Allegrex& c, std::uint32_t op) {
        Values s;
        if (!usable(c) || !sized(c, op, 1 << 4) || !s_of(c, op, 4, s))
            return;
        const Values out = {plus(c, s[0], s[2]), plus(c, s[1], s[3]), minus(c, s[0], s[2]), minus(c, s[1], s[3])};
        write(c, vd(op), 4, out);
    }
    // Steps of a sorting network: element i compares with `other`, and takes the smaller
    // or the larger.
    static void sort(Allegrex& c, std::uint32_t op, const std::array<unsigned, 4>& other,
                     const std::array<bool, 4>& larger) {
        Values s;
        Values out;
        if (!usable(c) || !sized(c, op, 1 << 4) || !s_of(c, op, 4, s))
            return;
        for (unsigned i = 0; i < 4; i++) {
            const std::uint32_t a = s[i];
            const std::uint32_t b = s[other[i]];
            out[i] = below(a, b) != larger[i] ? a : b;
        }
        write(c, vd(op), 4, out);
    }
    static void vsrt1(Allegrex& c, std::uint32_t op) { sort(c, op, {1, 0, 3, 2}, {false, true, false, true}); }
    static void vsrt2(Allegrex& c, std::uint32_t op) { sort(c, op, {3, 2, 1, 0}, {false, false, true, true}); }
    static void vsrt3(Allegrex& c, std::uint32_t op) { sort(c, op, {1, 0, 3, 2}, {true, false, true, false}); }
    static void vsrt4(Allegrex& c, std::uint32_t op) { sort(c, op, {3, 2, 1, 0}, {true, true, false, false}); }
    static void vsocp(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        Values s;
        Values out;
        if (!usable(c) || !sized(c, op, 1 << 1 | 1 << 2) || !s_of(c, op, n, s))
            return;
        for (unsigned i = 0; i < n; i++) {
            const float x = f32(s[i]);
            out[2 * i] = u32(std::clamp(1.0f - x, 0.0f, 1.0f));
            out[2 * i + 1] = u32(std::clamp(x, 0.0f, 1.0f));
        }
        write(c, vd(op), 2 * n, out);
    }

    // ------------------------------------------------------------ compare and choose
    static bool condition(unsigned cond, float s, float t) {
        switch (cond) {
        case 0: return false;
        case 1: return s == t;
        case 2: return s < t;
        case 3: return s <= t;
        case 4: return true;
        case 5: return s != t;
        case 6: return s >= t;
        case 7: return s > t;
        case 8: return s == 0;
        case 9: return std::isnan(s);
        case 10: return std::isinf(s);
        case 11: return !std::isfinite(s);
        case 12: return s != 0;
        case 13: return !std::isnan(s);
        case 14: return !std::isinf(s);
        default: return std::isfinite(s);
        }
    }
    // A bit of CC per element, one for "any" and one for "all".
    static void vcmp(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        Values s;
        Values t;
        if (!usable(c) || !s_of(c, op, n, s) || !t_of(c, op, n, t))
            return;
        std::uint32_t bits = 0;
        for (unsigned i = 0; i < n; i++)
            bits |= std::uint32_t{condition(op & 15, f32(s[i]), f32(t[i]))} << i;
        const std::uint32_t every = (1u << n) - 1;
        const std::uint32_t result = bits | (bits ? 1u << 4 : 0) | (bits == every ? 1u << 5 : 0);
        std::uint32_t& cc = ctrl(c)[vfpuctrl::cc];
        cc = (cc & ~(every | 0x30)) | result;
        done(c);
    }
    static void move_if(Allegrex& c, std::uint32_t op, bool wanted) {
        const unsigned n = vsize(op);
        const unsigned bit = op >> 16 & 7;
        Values s;
        if (bit > 6) {
            c.reserved(op);
            return;
        }
        if (!usable(c) || !s_of(c, op, n, s))
            return;
        const std::uint32_t cc = ctrl(c)[vfpuctrl::cc];
        unsigned which = 0;
        for (unsigned i = 0; i < n; i++)
            which |= static_cast<unsigned>(static_cast<bool>(cc >> (bit == 6 ? i : bit) & 1) == wanted) << i;
        write(c, vd(op), n, s, false, which);
    }
    static void vcmovt(Allegrex& c, std::uint32_t op) { move_if(c, op, true); }
    static void vcmovf(Allegrex& c, std::uint32_t op) { move_if(c, op, false); }
    static void branch_on(Allegrex& c, std::uint32_t op, bool when, bool likely) {
        const unsigned bit = op >> 18 & 7;
        if (bit > 5) {
            c.reserved(op);
            return;
        }
        if (!usable(c))
            return;
        const bool taken = static_cast<bool>(ctrl(c)[vfpuctrl::cc] >> bit & 1) == when;
        const std::uint32_t to = c.pc_ + (static_cast<std::uint32_t>(static_cast<std::int16_t>(op)) << 2);
        if (taken) {
            c.branch(to);
        } else if (likely) {
            c.skip_delay_slot();
        } else {
            c.branch_ = true;
        }
    }
    static void bvf(Allegrex& c, std::uint32_t op) { branch_on(c, op, false, false); }
    static void bvt(Allegrex& c, std::uint32_t op) { branch_on(c, op, true, false); }
    static void bvfl(Allegrex& c, std::uint32_t op) { branch_on(c, op, false, true); }
    static void bvtl(Allegrex& c, std::uint32_t op) { branch_on(c, op, true, true); }

    // ------------------------------------------------------------ conversions
    // The integer that a whole number is, or the nearest one there is.
    static std::uint32_t limited(double x) {
        if (x >= 2147483647.0)
            return 0x7FFFFFFF;
        if (x <= -2147483648.0)
            return 0x80000000;
        return static_cast<std::uint32_t>(static_cast<std::int32_t>(x));
    }
    // To integers, scaled by a power of two, limited to what fits. mode: nearest, towards
    // zero, up, down.
    static void to_int(Allegrex& c, std::uint32_t op, unsigned mode) {
        const unsigned n = vsize(op);
        Values s;
        Values out;
        if (!usable(c) || !s_of(c, op, n, s))
            return;
        for (unsigned i = 0; i < n; i++) {
            const double x = std::ldexp(d(s[i]), static_cast<int>(op >> 16 & 31));
            if (std::isnan(x)) {
                out[i] = 0x7FFFFFFF;
                continue;
            }
            out[i] = limited(round_to_whole(x, mode));
        }
        write(c, vd(op), n, out, true);
    }
    static void vf2in(Allegrex& c, std::uint32_t op) { to_int(c, op, 0); }
    static void vf2iz(Allegrex& c, std::uint32_t op) { to_int(c, op, 1); }
    static void vf2iu(Allegrex& c, std::uint32_t op) { to_int(c, op, 2); }
    static void vf2id(Allegrex& c, std::uint32_t op) { to_int(c, op, 3); }
    static void vi2f(Allegrex& c, std::uint32_t op) {
        const int scale = static_cast<int>(op >> 16 & 31);
        const unsigned n = vsize(op);
        Values s;
        Values out;
        if (!usable(c) || !s_of(c, op, n, s))
            return;
        for (unsigned i = 0; i < n; i++)
            out[i] = rounded(std::ldexp(static_cast<double>(static_cast<std::int32_t>(s[i])), -scale));
        write(c, vd(op), n, out);
    }
    static void vh2f(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        Values s;
        Values out;
        if (!usable(c) || !sized(c, op, 1 << 1 | 1 << 2) || !s_of(c, op, n, s))
            return;
        for (unsigned i = 0; i < 2 * n; i++)
            out[i] = u32(half_to_float(s[i / 2] >> (16 * (i & 1)) & 0xFFFF));
        write(c, vd(op), 2 * n, out);
    }
    static void vf2h(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        Values s;
        Values out = {};
        if (!usable(c) || !sized(c, op, 1 << 2 | 1 << 4) || !s_of(c, op, n, s))
            return;
        for (unsigned i = 0; i < n; i++)
            out[i / 2] |= float_to_half(s[i]) << (16 * (i & 1));
        write(c, vd(op), n / 2, out, true);
    }
    // Bytes of a single to four integers.
    static void widen_bytes(Allegrex& c, std::uint32_t op, bool repeated) {
        Values s;
        Values out;
        if (!usable(c) || !sized(c, op, 1 << 1) || !s_of(c, op, 1, s))
            return;
        for (unsigned i = 0; i < 4; i++) {
            const std::uint32_t byte = s[0] >> (8 * i) & 0xFF;
            out[i] = repeated ? byte * 0x01010101u >> 1 : byte << 24;
        }
        write(c, vd(op), 4, out, true);
    }
    static void vuc2i(Allegrex& c, std::uint32_t op) { widen_bytes(c, op, true); }
    static void vc2i(Allegrex& c, std::uint32_t op) { widen_bytes(c, op, false); }
    static void widen_halves(Allegrex& c, std::uint32_t op, unsigned shift) {
        const unsigned n = vsize(op);
        Values s;
        Values out;
        if (!usable(c) || !sized(c, op, 1 << 1 | 1 << 2) || !s_of(c, op, n, s))
            return;
        for (unsigned i = 0; i < 2 * n; i++)
            out[i] = (s[i / 2] >> (16 * (i & 1)) & 0xFFFF) << shift;
        write(c, vd(op), 2 * n, out, true);
    }
    static void vus2i(Allegrex& c, std::uint32_t op) { widen_halves(c, op, 15); }
    static void vs2i(Allegrex& c, std::uint32_t op) { widen_halves(c, op, 16); }
    // The highest `bits` of an integer. With `positive` the sign is left out, and a negative one is 0.
    static std::uint32_t highest(std::uint32_t x, unsigned bits, bool positive) {
        if (!positive)
            return x >> (32 - bits);
        return static_cast<std::int32_t>(x) < 0 ? 0 : x >> (31 - bits);
    }
    // Four integers to the bytes of a single.
    static void narrow_bytes(Allegrex& c, std::uint32_t op, bool positive) {
        Values s;
        Values out = {};
        if (!usable(c) || !sized(c, op, 1 << 4) || !s_of(c, op, 4, s))
            return;
        for (unsigned i = 0; i < 4; i++) {
            out[0] |= highest(s[i], 8, positive) << (8 * i);
        }
        write(c, vd(op), 1, out, true);
    }
    static void vi2uc(Allegrex& c, std::uint32_t op) { narrow_bytes(c, op, true); }
    static void vi2c(Allegrex& c, std::uint32_t op) { narrow_bytes(c, op, false); }
    static void narrow_halves(Allegrex& c, std::uint32_t op, bool positive) {
        const unsigned n = vsize(op);
        Values s;
        Values out = {};
        if (!usable(c) || !sized(c, op, 1 << 2 | 1 << 4) || !s_of(c, op, n, s))
            return;
        for (unsigned i = 0; i < n; i++) {
            out[i / 2] |= highest(s[i], 16, positive) << (16 * (i & 1));
        }
        write(c, vd(op), n / 2, out, true);
    }
    static void vi2us(Allegrex& c, std::uint32_t op) { narrow_halves(c, op, true); }
    static void vi2s(Allegrex& c, std::uint32_t op) { narrow_halves(c, op, false); }
    // Four colours of 8-8-8-8, red lowest, to four of 16 bits. widths: red, green, blue, alpha.
    static void colours(Allegrex& c, std::uint32_t op, const std::array<unsigned, 4>& widths) {
        Values s;
        Values out = {};
        if (!usable(c) || !sized(c, op, 1 << 4) || !s_of(c, op, 4, s))
            return;
        for (unsigned i = 0; i < 4; i++) {
            std::uint32_t packed = 0;
            unsigned at = 0;
            for (unsigned k = 0; k < 4; k++) {
                packed |= (s[i] >> (8 * k) & 0xFF) >> (8 - widths[k]) << at;
                at += widths[k];
            }
            out[i / 2] |= (packed & 0xFFFF) << (16 * (i & 1));
        }
        write(c, vd(op), 2, out, true);
    }
    static void vt4444(Allegrex& c, std::uint32_t op) { colours(c, op, {4, 4, 4, 4}); }
    static void vt5551(Allegrex& c, std::uint32_t op) { colours(c, op, {5, 5, 5, 1}); }
    static void vt5650(Allegrex& c, std::uint32_t op) { colours(c, op, {5, 6, 5, 0}); }

    // ------------------------------------------------------------ matrices
    struct Matrix {
        std::array<Values, 4> at;  // [column][row]
    };
    static Matrix matrix_of(Allegrex& c, unsigned name, unsigned n) {
        Matrix m{};
        const auto regs = vfpu_matrix(name, n);
        for (unsigned j = 0; j < n; j++) {
            for (unsigned i = 0; i < n; i++)
                m.at[j][i] = v(c)[regs[j][i]];
        }
        return m;
    }
    template <typename F>
    static void set_matrix(Allegrex& c, unsigned name, unsigned n, const F& element) {
        const auto regs = vfpu_matrix(name, n);
        for (unsigned j = 0; j < n; j++) {
            for (unsigned i = 0; i < n; i++)
                v(c)[regs[j][i]] = element(j, i);
        }
    }
    static bool matrix_operation(Allegrex& c, std::uint32_t op) {
        return usable(c) && sized(c, op, 1 << 2 | 1 << 3 | 1 << 4) && plain(c);
    }
    // Of the first matrix the columns that its field names are multiplied, not the rows: an assembler that
    // writes the product of two matrices turns the bit for its transpose round.
    static void vmmul(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        if (!matrix_operation(c, op))
            return;
        const Matrix s = matrix_of(c, vs(op), n);
        const Matrix t = matrix_of(c, vt(op), n);
        Matrix out{};
        for (unsigned j = 0; j < n; j++) {
            for (unsigned i = 0; i < n; i++)
                out.at[j][i] = products(c, s.at[i], t.at[j], n);
        }
        set_matrix(c, vd(op), n, [&](unsigned j, unsigned i) { return out.at[j][i]; });
    }
    static void vmscl(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        if (!matrix_operation(c, op))
            return;
        const Matrix s = matrix_of(c, vs(op), n);
        const Values scalar = read(c, vt(op), 1);
        set_matrix(c, vd(op), n, [&](unsigned j, unsigned i) { return times(c, s.at[j][i], scalar[0]); });
    }
    static void vmmov(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        if (!matrix_operation(c, op))
            return;
        const Matrix copy = matrix_of(c, vs(op), n);
        set_matrix(c, vd(op), n, [&](unsigned j, unsigned i) { return copy.at[j][i]; });
    }
    static void vmidt(Allegrex& c, std::uint32_t op) {
        if (matrix_operation(c, op))
            set_matrix(c, vd(op), vsize(op), [](unsigned j, unsigned i) { return i == j ? kOne : 0; });
    }
    static void vmzero(Allegrex& c, std::uint32_t op) {
        if (matrix_operation(c, op))
            set_matrix(c, vd(op), vsize(op), [](unsigned, unsigned) { return 0u; });
    }
    static void vmone(Allegrex& c, std::uint32_t op) {
        if (matrix_operation(c, op))
            set_matrix(c, vd(op), vsize(op), [](unsigned, unsigned) { return kOne; });
    }
    // The dot products of the matrix's columns with a vector. With a vector one element short (vhtfm) its last is 1.
    static void vtfm(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        const unsigned rows = op >> 23 & 3;  // rows: the matrix's side less one
        if (n != rows && n != rows + 1) {
            c.reserved(op);
            return;
        }
        if (!usable(c) || !plain(c))
            return;
        const unsigned side = rows + 1;
        const Matrix m = matrix_of(c, vs(op), side);
        Values t = read(c, vt(op), n);
        Values out;
        if (n == rows)
            t[n] = kOne;
        for (unsigned i = 0; i < side; i++)
            out[i] = products(c, m.at[i], t, side);
        write(c, vd(op), side, out);
    }
    // A column or row of a rotation: the sine and cosine of an angle in quarter turns, put
    // where the immediate says.
    static void vrot(Allegrex& c, std::uint32_t op) {
        const unsigned n = vsize(op);
        const unsigned imm = op >> 16 & 31;
        const unsigned cos_at = imm & 3;
        const unsigned sin_at = imm >> 2 & 3;
        if (!usable(c) || !sized(c, op, 1 << 2 | 1 << 3 | 1 << 4) || !plain(c))
            return;
        const Values angle = read(c, vs(op), 1);
        const std::uint32_t sine = function(c, (imm & 16) ? Fn::nsin : Fn::sin, angle[0]);
        const std::uint32_t cosine = function(c, Fn::cos, angle[0]);
        Values out;
        for (unsigned i = 0; i < 4; i++)
            out[i] = sin_at == cos_at || i == sin_at ? sine : 0;
        out[cos_at] = cosine;
        write(c, vd(op), n, out);
    }

    // ------------------------------------------------------------ moves, loads, stores
    static bool control(Allegrex& c, unsigned number) {
        if (number < vfpuctrl::count)
            return true;
        c.stop("unknown register", "vector unit control register " + std::to_string(number));
        return false;
    }
    static void set_control(Allegrex& c, unsigned number, std::uint32_t value) {
        static constexpr std::uint32_t kKept[4] = {0x000FFFFF, 0x000FFFFF, 0x00000FFF, 0x3F};
        if (number < 4) {
            value &= kKept[number];
        } else if (number >= vfpuctrl::rcx0 && exact(c)) {
            value = vfpu_exact::kept(value);
        }
        ctrl(c)[number] = value;
    }
    static std::uint32_t* gpr_of(Allegrex& c, std::uint32_t op) { return &c.gpr[op >> 16 & 31]; }
    static void mfv(Allegrex& c, std::uint32_t op) {
        if (!usable(c))
            return;
        const unsigned reg = op & 0xFF;
        if (reg < 128) {
            *gpr_of(c, op) = v(c)[reg];
        } else if (reg == 255 && gpr_of(c, op) == &c.gpr[0]) {
            // The thread manager's wait, behind vsync and vflush: what is read goes nowhere.
        } else if (control(c, reg - 128)) {
            *gpr_of(c, op) = ctrl(c)[reg - 128];
        }
    }
    static void mtv(Allegrex& c, std::uint32_t op) {
        if (!usable(c))
            return;
        const unsigned reg = op & 0xFF;
        if (reg < 128) {
            v(c)[reg] = *gpr_of(c, op);
        } else if (control(c, reg - 128)) {
            set_control(c, reg - 128, *gpr_of(c, op));
        }
    }
    static void vmfvc(Allegrex& c, std::uint32_t op) {
        const unsigned number = op >> 8 & 0x7F;
        if (usable(c) && control(c, number))
            v(c)[vd(op)] = ctrl(c)[number];
    }
    static void vmtvc(Allegrex& c, std::uint32_t op) {
        const unsigned number = op & 0x7F;
        if (usable(c) && control(c, number))
            set_control(c, number, v(c)[vs(op)]);
    }
    static void vpfxs(Allegrex& c, std::uint32_t op) {
        if (usable(c))
            set_control(c, vfpuctrl::spfx, op);
    }
    static void vpfxt(Allegrex& c, std::uint32_t op) {
        if (usable(c))
            set_control(c, vfpuctrl::tpfx, op);
    }
    static void vpfxd(Allegrex& c, std::uint32_t op) {
        if (usable(c))
            set_control(c, vfpuctrl::dpfx, op);
    }
    static void nothing(Allegrex& c, std::uint32_t /*op*/) { usable(c); }  // vnop, vsync, vflush: nothing waits here
    static void named(Allegrex& c, std::uint32_t /*op*/) {
        c.stop("unknown instruction", "vsbn, vsbz, vlgb and vwbn are not modelled");
    }

    static std::uint32_t address(const Allegrex& c, std::uint32_t op) {
        return c.gpr[op >> 21 & 31] + static_cast<std::uint32_t>(static_cast<std::int16_t>(op & 0xFFFC));
    }
    static unsigned single_name(std::uint32_t op) { return (op >> 16 & 31) | (op & 3) << 5; }
    static unsigned quad_name(std::uint32_t op) { return (op >> 16 & 31) | (op & 1) << 5; }
    static void lv_s(Allegrex& c, std::uint32_t op) {
        std::uint32_t value;
        if (usable(c) && c.load(address(c, op), 4, value))
            v(c)[single_name(op)] = value;
    }
    static void sv_s(Allegrex& c, std::uint32_t op) {
        if (usable(c))
            c.store(address(c, op), 4, v(c)[single_name(op)]);
    }
    static bool quad_aligned(Allegrex& c, std::uint32_t at, unsigned code) {
        if (!(at & 15))
            return true;
        c.address_error(code, at);
        return false;
    }
    static void lv_q(Allegrex& c, std::uint32_t op) {
        const std::uint32_t at = address(c, op);
        if (!usable(c) || !quad_aligned(c, at, excode::address_load))
            return;
        Values value;
        for (unsigned i = 0; i < 4; i++) {
            if (!c.load(at + 4 * i, 4, value[i]))
                return;
        }
        const VfpuSingles regs = vfpu_vector(quad_name(op), 4);
        for (unsigned i = 0; i < 4; i++)
            v(c)[regs[i]] = value[i];
    }
    static void sv_q(Allegrex& c, std::uint32_t op) {
        const std::uint32_t at = address(c, op);
        if (!usable(c) || !quad_aligned(c, at, excode::address_store))
            return;
        const VfpuSingles regs = vfpu_vector(quad_name(op), 4);
        for (unsigned i = 0; i < 4; i++) {
            if (!c.store(at + 4 * i, 4, v(c)[regs[i]]))
                return;
        }
    }
    // The parts of a quad that is only word-aligned: "left" is the elements that end at
    // the given word, "right" those that begin there, within its block of 16 bytes.
    static void quad_part(Allegrex& c, std::uint32_t op, bool left, bool write_memory) {
        if (!usable(c))
            return;
        const std::uint32_t at = address(c, op);
        const unsigned word = at >> 2 & 3;
        const unsigned count = left ? word + 1 : 4 - word;
        const VfpuSingles regs = vfpu_vector(quad_name(op), 4);
        for (unsigned i = 0; i < count; i++) {
            const std::uint32_t where = left ? at - 4 * i : at + 4 * i;
            const unsigned element = left ? 3 - i : i;
            std::uint32_t value = v(c)[regs[element]];
            if (write_memory ? !c.store(where, 4, value) : !c.load(where, 4, value))
                return;
            if (!write_memory)
                v(c)[regs[element]] = value;
        }
    }
    static void lvl_q(Allegrex& c, std::uint32_t op) { quad_part(c, op, true, false); }
    static void lvr_q(Allegrex& c, std::uint32_t op) { quad_part(c, op, false, false); }
    static void svl_q(Allegrex& c, std::uint32_t op) { quad_part(c, op, true, true); }
    static void svr_q(Allegrex& c, std::uint32_t op) { quad_part(c, op, false, true); }
};

std::span<const AllegrexInsn> vfpu_table() {
#define X(name, mask, match, does) {mask, match, name, &VfpuOps::does}
    static const AllegrexInsn table[] = {
        // three operands: the top bits name the operation
        X("vadd", 0xFF800000, 0x60000000, vadd),
        X("vsub", 0xFF800000, 0x60800000, vsub),
        X("vsbn", 0xFF800000, 0x61000000, named),
        X("vdiv", 0xFF800000, 0x63800000, vdiv),
        X("vmul", 0xFF800000, 0x64000000, vmul),
        X("vdot", 0xFF800000, 0x64800000, vdot),
        X("vscl", 0xFF800000, 0x65000000, vscl),
        X("vhdp", 0xFF800000, 0x66000000, vhdp),
        X("vcrs", 0xFF800000, 0x66800000, vcrs),
        X("vdet", 0xFF800000, 0x67000000, vdet),
        X("vcmp", 0xFF800070, 0x6C000000, vcmp),
        X("vmin", 0xFF800000, 0x6D000000, vmin),
        X("vmax", 0xFF800000, 0x6D800000, vmax),
        X("vscmp", 0xFF800000, 0x6E800000, vscmp),
        X("vsge", 0xFF800000, 0x6F000000, vsge),
        X("vslt", 0xFF800000, 0x6F800000, vslt),
        // one operand
        X("vmov", 0xFFFF0000, 0xD0000000, vmov),
        X("vabs", 0xFFFF0000, 0xD0010000, vabs),
        X("vneg", 0xFFFF0000, 0xD0020000, vneg),
        X("vidt", 0xFFFF0000, 0xD0030000, vidt),
        X("vsat0", 0xFFFF0000, 0xD0040000, vsat0),
        X("vsat1", 0xFFFF0000, 0xD0050000, vsat1),
        X("vzero", 0xFFFF0000, 0xD0060000, vzero),
        X("vone", 0xFFFF0000, 0xD0070000, vone),
        X("vrcp", 0xFFFF0000, 0xD0100000, function<Fn::rcp>),
        X("vrsq", 0xFFFF0000, 0xD0110000, function<Fn::rsq>),
        X("vsin", 0xFFFF0000, 0xD0120000, function<Fn::sin>),
        X("vcos", 0xFFFF0000, 0xD0130000, function<Fn::cos>),
        X("vexp2", 0xFFFF0000, 0xD0140000, function<Fn::exp2>),
        X("vlog2", 0xFFFF0000, 0xD0150000, function<Fn::log2>),
        X("vsqrt", 0xFFFF0000, 0xD0160000, function<Fn::sqrt>),
        X("vasin", 0xFFFF0000, 0xD0170000, function<Fn::asin>),
        X("vnrcp", 0xFFFF0000, 0xD0180000, turned<Fn::nrcp>),
        X("vnsin", 0xFFFF0000, 0xD01A0000, turned<Fn::nsin>),
        X("vrexp2", 0xFFFF0000, 0xD01C0000, turned<Fn::rexp2>),
        X("vrnds", 0xFFFF0000, 0xD0200000, vrnds),
        X("vrndi", 0xFFFF0000, 0xD0210000, vrndi),
        X("vrndf1", 0xFFFF0000, 0xD0220000, vrndf1),
        X("vrndf2", 0xFFFF0000, 0xD0230000, vrndf2),
        X("vf2h", 0xFFFF0000, 0xD0320000, vf2h),
        X("vh2f", 0xFFFF0000, 0xD0330000, vh2f),
        X("vsbz", 0xFFFF0000, 0xD0360000, named),
        X("vlgb", 0xFFFF0000, 0xD0370000, named),
        X("vuc2i", 0xFFFF0000, 0xD0380000, vuc2i),
        X("vc2i", 0xFFFF0000, 0xD0390000, vc2i),
        X("vus2i", 0xFFFF0000, 0xD03A0000, vus2i),
        X("vs2i", 0xFFFF0000, 0xD03B0000, vs2i),
        X("vi2uc", 0xFFFF0000, 0xD03C0000, vi2uc),
        X("vi2c", 0xFFFF0000, 0xD03D0000, vi2c),
        X("vi2us", 0xFFFF0000, 0xD03E0000, vi2us),
        X("vi2s", 0xFFFF0000, 0xD03F0000, vi2s),
        X("vsrt1", 0xFFFF0000, 0xD0400000, vsrt1),
        X("vsrt2", 0xFFFF0000, 0xD0410000, vsrt2),
        X("vbfy1", 0xFFFF0000, 0xD0420000, vbfy1),
        X("vbfy2", 0xFFFF0000, 0xD0430000, vbfy2),
        X("vocp", 0xFFFF0000, 0xD0440000, vocp),
        X("vsocp", 0xFFFF0000, 0xD0450000, vsocp),
        X("vfad", 0xFFFF0000, 0xD0460000, vfad),
        X("vavg", 0xFFFF0000, 0xD0470000, vavg),
        X("vsrt3", 0xFFFF0000, 0xD0480000, vsrt3),
        X("vsrt4", 0xFFFF0000, 0xD0490000, vsrt4),
        X("vsgn", 0xFFFF0000, 0xD04A0000, vsgn),
        X("vmfvc", 0xFFFF0000, 0xD0500000, vmfvc),
        X("vmtvc", 0xFFFF0000, 0xD0510000, vmtvc),
        X("vt4444", 0xFFFF0000, 0xD0590000, vt4444),
        X("vt5551", 0xFFFF0000, 0xD05A0000, vt5551),
        X("vt5650", 0xFFFF0000, 0xD05B0000, vt5650),
        X("vcst", 0xFFE00000, 0xD0600000, vcst),
        X("vf2in", 0xFFE00000, 0xD2000000, vf2in),
        X("vf2iz", 0xFFE00000, 0xD2200000, vf2iz),
        X("vf2iu", 0xFFE00000, 0xD2400000, vf2iu),
        X("vf2id", 0xFFE00000, 0xD2600000, vf2id),
        X("vi2f", 0xFFE00000, 0xD2800000, vi2f),
        X("vcmovt", 0xFFF80000, 0xD2A00000, vcmovt),
        X("vcmovf", 0xFFF80000, 0xD2A80000, vcmovf),
        X("vwbn", 0xFF000000, 0xD3000000, named),
        // prefixes and immediates
        X("vpfxs", 0xFF000000, 0xDC000000, vpfxs),
        X("vpfxt", 0xFF000000, 0xDD000000, vpfxt),
        X("vpfxd", 0xFF000000, 0xDE000000, vpfxd),
        X("viim", 0xFF800000, 0xDF000000, viim),
        X("vfim", 0xFF800000, 0xDF800000, vfim),
        // matrices
        X("vmmul", 0xFF800000, 0xF0000000, vmmul),
        X("vtfm2", 0xFF800000, 0xF0800000, vtfm),
        X("vtfm3", 0xFF800000, 0xF1000000, vtfm),
        X("vtfm4", 0xFF800000, 0xF1800000, vtfm),
        X("vmscl", 0xFF800000, 0xF2000000, vmscl),
        X("vcrsp/vqmul", 0xFF800000, 0xF2800000, vcrsp),
        X("vmmov", 0xFFFF0000, 0xF3800000, vmmov),
        X("vmidt", 0xFFFF0000, 0xF3830000, vmidt),
        X("vmzero", 0xFFFF0000, 0xF3860000, vmzero),
        X("vmone", 0xFFFF0000, 0xF3870000, vmone),
        X("vrot", 0xFFE00000, 0xF3A00000, vrot),
        X("vnop", 0xFFFFFFFF, 0xFFFF0000, nothing),
        X("vsync", 0xFFFFFFFF, 0xFFFF0320, nothing),
        X("vflush", 0xFFFFFFFF, 0xFFFF040D, nothing),
        // coprocessor 2 and its memory accesses
        X("mfv", 0xFFE0FF00, 0x48600000, mfv),
        X("mtv", 0xFFE0FF00, 0x48E00000, mtv),
        X("bvf", 0xFFE30000, 0x49000000, bvf),
        X("bvt", 0xFFE30000, 0x49010000, bvt),
        X("bvfl", 0xFFE30000, 0x49020000, bvfl),
        X("bvtl", 0xFFE30000, 0x49030000, bvtl),
        X("lv.s", 0xFC000000, 0xC8000000, lv_s),
        X("sv.s", 0xFC000000, 0xE8000000, sv_s),
        X("lv.q", 0xFC000002, 0xD8000000, lv_q),
        X("sv.q", 0xFC000000, 0xF8000000, sv_q),
        X("lvl.q", 0xFC000002, 0xD4000000, lvl_q),
        X("lvr.q", 0xFC000002, 0xD4000002, lvr_q),
        X("svl.q", 0xFC000002, 0xF4000000, svl_q),
        X("svr.q", 0xFC000002, 0xF4000002, svr_q),
    };
#undef X
    return table;
}

}  // namespace vitaemu
