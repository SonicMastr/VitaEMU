#include "hw/gpu/lanes.h"

#include <algorithm>
#include <bit>
#include <cmath>

#include "hw/gpu/usse.h"

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace vitaemu {

namespace {
const bool kThere = [] {
#if !VITAEMU_EIGHTS
    return false;
#elif defined(_MSC_VER)
    int info[4];
    __cpuid(info, 1);
    const int needed = 1 << 29 | 1 << 28 | 1 << 27;
    if ((info[2] & needed) != needed || (_xgetbv(0) & 6) != 6)
        return false;
    __cpuidex(info, 7, 0);
    return (info[1] & 1 << 5) != 0;
#else
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("f16c");
#endif
}();
bool allowed = true;
}  // namespace

bool eights() { return kThere && allowed; }
void allow_eights(bool now) { allowed = now; }

namespace {
// The reciprocal of a number from 1 to 2 with 15 bits after the first, in as many: a parabola for
// each sixteenth of the way. By 2^12, 2^8 and 2^4. Fitted to what a dev kit has.
constexpr std::int32_t kReciprocal[3][16] = {
    {260302687, 245428136, 232162279, 220256208, 209512443, 199767068, 190888910, 182766573, 175306754, 168431647, 162075671, 156182513, 150702122, 145593300, 140820484, 136349725},
    {-493350, -438528, -392350, -353126, -319485, -290465, -265215, -243103, -223650, -206461, -191169, -177504, -165277, -154237, -144287, -135266},
    {936, 781, 662, 564, 486, 422, 368, 321, 284, 252, 224, 200, 180, 162, 145, 134}};
constexpr int kNoDivisor = -1000;  // so that the outcome's exponent is none
}  // namespace

#if VITAEMU_EIGHTS
namespace {
// Of floats what the interpolators keep
VITAEMU_AVX2 inline __m256 short_eights(__m256 v) {
    const __m256 kept = _mm256_castsi256_ps(_mm256_set1_epi32(~0xFF)), none = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFF'FF00));
    return _mm256_blendv_ps(_mm256_and_ps(v, kept), none, _mm256_cmp_ps(v, v, _CMP_UNORD_Q));
}

VITAEMU_AVX2 void interpolate_eights(const TilePlane& value, const float* x, const float* y, float* out, unsigned lanes) {
    const __m256d start = _mm256_set1_pd(value.start), across = _mm256_set1_pd(value.across), down = _mm256_set1_pd(value.down);
    const __m256d kept = _mm256_castsi256_pd(_mm256_set1_epi64x(~((1ll << 37) - 1)));
    for (unsigned n = 0; n < lanes; n += 8) {
        const auto four = [&](unsigned at) VITAEMU_AVX2 {
            const __m256d v = _mm256_add_pd(_mm256_add_pd(start, _mm256_mul_pd(across, _mm256_cvtps_pd(_mm_loadu_ps(x + at)))), _mm256_mul_pd(down, _mm256_cvtps_pd(_mm_loadu_ps(y + at))));
            return _mm256_cvtpd_ps(_mm256_and_pd(v, kept));
        };
        _mm256_storeu_ps(out + n, short_eights(_mm256_set_m128(four(n + 4), four(n))));
    }
    _mm256_zeroupper();
}

// By sixteen, for half the bits are enough of the products' partial sums; the last may be eight.
VITAEMU_AVX2 void divisors_eights(const float* w, Divisors& out, unsigned lanes) {
    const __m256i whole = _mm256_set1_epi32(0x7FFF), least = _mm256_set1_epi32(0x8000), byte = _mm256_set1_epi32(255), zero = _mm256_setzero_si256();
    const auto coefficient = [](const std::int32_t* from, __m256i n) VITAEMU_AVX2 { return _mm256_i32gather_epi32(from, n, 4); };
    for (unsigned n = 0; n < lanes; n += 16) {
        const unsigned halves = lanes - n > 8 ? 2 : 1;
        __m256i by[2] = {zero, zero};
        for (unsigned half = 0; half < halves; half++) {
            const __m256 v = _mm256_loadu_ps(w + n + 8 * half);
            const __m256i bits = _mm256_castps_si256(v), up = _mm256_and_si256(_mm256_srli_epi32(bits, 23), byte), rest = _mm256_and_si256(_mm256_srli_epi32(bits, 8), whole);
            const __m256i piece = _mm256_srli_epi32(rest, 11), t = _mm256_sub_epi32(_mm256_and_si256(rest, _mm256_set1_epi32(2047)), _mm256_set1_epi32(1024));
            const __m256i first = _mm256_srai_epi32(_mm256_mullo_epi32(coefficient(kReciprocal[1], piece), t), 6);
            const __m256i second = _mm256_srai_epi32(_mm256_mullo_epi32(coefficient(kReciprocal[2], piece), _mm256_mullo_epi32(t, t)), 12);
            const __m256i sum = _mm256_srai_epi32(_mm256_add_epi32(coefficient(kReciprocal[0], piece), _mm256_add_epi32(first, second)), 12);
            const __m256i one = _mm256_cmpeq_epi32(rest, zero), odd = _mm256_or_si256(_mm256_cmpeq_epi32(up, zero), _mm256_cmpeq_epi32(up, byte));
            by[half] = _mm256_blendv_epi8(sum, least, one);
            const __m256i more = _mm256_sub_epi32(_mm256_sub_epi32(_mm256_set1_epi32(126), up), one);
            _mm256_store_si256(reinterpret_cast<__m256i*>(out.by + n + 8 * half), by[half]);
            _mm256_store_si256(reinterpret_cast<__m256i*>(out.up + n + 8 * half), _mm256_blendv_epi8(more, _mm256_set1_epi32(kNoDivisor), odd));
            _mm256_store_ps(out.plain + n + 8 * half, _mm256_div_ps(_mm256_set1_ps(1.0f), v));
        }
        const __m256i both = _mm256_packus_epi32(by[0], by[1]);
        for (int k = 0; k < 11; k++)
            _mm256_store_si256(reinterpret_cast<__m256i*>(out.parts[k] + n), _mm256_and_si256(_mm256_slli_epi16(both, k), _mm256_set1_epi16(0x7FF)));
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void divide_eights(float* v, const Divisors& by, unsigned lanes) {
    const __m256i byte = _mm256_set1_epi32(255), zero = _mm256_setzero_si256();
    for (unsigned n = 0; n < lanes; n += 16) {
        const unsigned halves = lanes - n > 8 ? 2 : 1;
        const __m256 values[2] = {_mm256_loadu_ps(v + n), halves > 1 ? _mm256_loadu_ps(v + n + 8) : _mm256_setzero_ps()};
        __m256i whole[2] = {zero, zero};
        for (unsigned half = 0; half < halves; half++)
            whole[half] = _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi32(_mm256_castps_si256(values[half]), 8), _mm256_set1_epi32(0x7FFF)), _mm256_set1_epi32(0x8000));
        const __m256i both = _mm256_packus_epi32(whole[0], whole[1]);
        __m256i dropped = zero;
        for (int k = 0; k < 11; k++) {
            const __m256i there = _mm256_srai_epi16(_mm256_slli_epi16(both, 15 - k), 15);
            dropped = _mm256_add_epi16(dropped, _mm256_and_si256(there, _mm256_load_si256(reinterpret_cast<const __m256i*>(by.parts[k] + n))));
        }
        const __m256i less[2] = {_mm256_unpacklo_epi16(dropped, zero), _mm256_unpackhi_epi16(dropped, zero)};
        for (unsigned half = 0; half < halves; half++) {
            const __m256i bits = _mm256_castps_si256(values[half]), up = _mm256_and_si256(_mm256_srli_epi32(bits, 23), byte);
            const __m256i product = _mm256_add_epi32(_mm256_sub_epi32(_mm256_mullo_epi32(whole[half], _mm256_load_si256(reinterpret_cast<const __m256i*>(by.by + n + 8 * half))), less[half]),
                                                     _mm256_set1_epi32(0x7000));
            const __m256i large = _mm256_srli_epi32(product, 31), rest = _mm256_and_si256(_mm256_srlv_epi32(product, _mm256_add_epi32(large, _mm256_set1_epi32(15))), _mm256_set1_epi32(0x7FFF));
            const __m256i now = _mm256_add_epi32(_mm256_add_epi32(up, large), _mm256_load_si256(reinterpret_cast<const __m256i*>(by.up + n + 8 * half)));
            const __m256 plain = _mm256_load_ps(by.plain + n + 8 * half);
            const __m256i sign = _mm256_and_si256(_mm256_xor_si256(bits, _mm256_castps_si256(plain)), _mm256_set1_epi32(static_cast<int>(0x8000'0000)));
            const __m256 usual = _mm256_castsi256_ps(_mm256_or_si256(sign, _mm256_or_si256(_mm256_slli_epi32(now, 23), _mm256_slli_epi32(rest, 8))));
            const __m256i odd = _mm256_or_si256(_mm256_or_si256(_mm256_cmpeq_epi32(up, zero), _mm256_cmpeq_epi32(up, byte)),
                                                _mm256_or_si256(_mm256_cmpgt_epi32(_mm256_set1_epi32(1), now), _mm256_cmpgt_epi32(now, _mm256_set1_epi32(254))));
            _mm256_storeu_ps(v + n + 8 * half, _mm256_blendv_ps(usual, short_eights(_mm256_mul_ps(values[half], plain)), _mm256_castsi256_ps(odd)));
        }
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void middles_eights(unsigned first, float* out) {
    const __m256i at = _mm256_add_epi32(_mm256_set1_epi32(static_cast<int>(first)), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
    _mm256_storeu_ps(out, _mm256_add_ps(_mm256_cvtepi32_ps(at), _mm256_set1_ps(0.5f)));
    _mm256_zeroupper();
}

// Sixteen at a time
VITAEMU_AVX2 void yuv_eights(const FromYuv& k, const std::uint8_t* luma, const std::uint8_t* cb, const std::uint8_t* cr, unsigned apart, std::uint32_t* out, std::size_t count) {
    const __m256i none = _mm256_setzero_si256(), most = _mm256_set1_epi16(255), opaque = _mm256_set1_epi16(static_cast<short>(0xFF00));
    __m256i bright_blue[3], red[3], add[3];
    for (unsigned c = 0; c < 3; c++) {
        bright_blue[c] = _mm256_set1_epi32((k.by[c][0] & 0xFFFF) | k.by[c][1] << 16);
        red[c] = _mm256_set1_epi32(k.by[c][2] & 0xFFFF);
        add[c] = _mm256_set1_epi32(k.add[c] + 256);
    }
    const auto twice = [](__m128i v) VITAEMU_AVX2 { return _mm256_set_m128i(_mm_unpackhi_epi16(v, v), _mm_unpacklo_epi16(v, v)); };
    for (std::size_t n = 0; n < count; n += 16) {
        const __m256i y = _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(luma + n)));
        __m256i u, v;
        if (apart == 2) {
            const __m128i both = _mm_loadu_si128(reinterpret_cast<const __m128i*>(std::min(cb, cr) + n));
            const __m256i first = twice(_mm_and_si128(both, _mm_set1_epi16(255))), second = twice(_mm_srli_epi16(both, 8));
            u = cb < cr ? first : second, v = cb < cr ? second : first;
        } else {
            u = twice(_mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(cb + n / 2))));
            v = twice(_mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(cr + n / 2))));
        }
        const __m256i yu[2] = {_mm256_unpacklo_epi16(y, u), _mm256_unpackhi_epi16(y, u)}, v0[2] = {_mm256_unpacklo_epi16(v, none), _mm256_unpackhi_epi16(v, none)};
        __m256i colour[3];
        for (unsigned c = 0; c < 3; c++) {
            const auto half = [&](unsigned h) VITAEMU_AVX2 {
                return _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(yu[h], bright_blue[c]), _mm256_madd_epi16(v0[h], red[c])), add[c]), 9);
            };
            colour[c] = _mm256_max_epi16(_mm256_min_epi16(_mm256_packs_epi32(half(0), half(1)), most), none);
        }
        const __m256i low = _mm256_or_si256(colour[0], _mm256_slli_epi16(colour[1], 8)), high = _mm256_or_si256(colour[2], opaque);
        const __m256i a = _mm256_unpacklo_epi16(low, high), b = _mm256_unpackhi_epi16(low, high);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + n), _mm256_permute2x128_si256(a, b, 0x20));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + n + 8), _mm256_permute2x128_si256(a, b, 0x31));
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void mix_eights(const std::uint32_t* above, std::uint32_t* under, std::size_t count, int alpha, bool added) {
    const __m256i byte = _mm256_set1_epi32(255), full = _mm256_set1_epi32(static_cast<int>(0xFF00'0000)), most = _mm256_set1_epi32(1023), all = _mm256_set1_epi32(alpha);
    const auto wide = [&](__m256i w, int at) VITAEMU_AVX2 {
        const __m256i c = _mm256_and_si256(_mm256_srl_epi32(w, _mm_cvtsi32_si128(at)), byte);
        return _mm256_or_si256(_mm256_slli_epi32(c, 2), _mm256_srli_epi32(c, 6));
    };
    for (std::size_t n = 0; n < count; n += 8) {
        __m256i* const to = reinterpret_cast<__m256i*>(under + n);
        const __m256i w = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(above + n)), p = _mm256_loadu_si256(to);
        const __m256i a = alpha < 0 ? _mm256_srli_epi32(w, 24) : all;
        if (_mm256_testc_si256(a, byte)) {  // all 255
            _mm256_storeu_si256(to, _mm256_or_si256(w, full));
            continue;
        }
        const __m256i share = added ? byte : a, rest = _mm256_sub_epi32(byte, a);
        __m256i out = full;
        for (int at = 0; at < 24; at += 8) {
            const __m256i sum = _mm256_add_epi32(_mm256_add_epi32(_mm256_mullo_epi32(wide(w, at), share), _mm256_mullo_epi32(wide(p, at), rest)), _mm256_set1_epi32(127));
            // Below 2^20, so a float has all of it, and a little more makes up for a quotient that is just too small
            const __m256i over = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(_mm256_cvtepi32_ps(sum), _mm256_set1_ps(1.0f / 255)), _mm256_set1_ps(0.001f)));
            out = _mm256_or_si256(out, _mm256_sll_epi32(_mm256_srli_epi32(_mm256_min_epi32(over, most), 2), _mm_cvtsi32_si128(at)));
        }
        _mm256_storeu_si256(to, out);
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 std::uint32_t inside_eights(const std::int64_t start[3], const std::int64_t across[3]) {
    __m256i side[3], step[3];
    for (unsigned n = 0; n < 3; n++) {
        const std::int64_t a = across[n];
        side[n] = _mm256_add_epi64(_mm256_set1_epi64x(start[n]), _mm256_setr_epi64x(0, a, 2 * a, 3 * a));
        step[n] = _mm256_set1_epi64x(4 * a);
    }
    std::uint32_t outside = 0;
    for (unsigned x = 0; x < 32; x += 4) {
        const __m256i any = _mm256_or_si256(_mm256_or_si256(side[0], side[1]), side[2]);
        outside |= static_cast<std::uint32_t>(_mm256_movemask_pd(_mm256_castsi256_pd(any))) << x;
        for (unsigned n = 0; n < 3; n++)
            side[n] = _mm256_add_epi64(side[n], step[n]);
    }
    _mm256_zeroupper();
    return ~outside;
}

VITAEMU_AVX2 void halves_eights(const float* low, const float* high, std::uint32_t* out, unsigned lanes) {
    const __m256 none = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFF'E000));
    const auto half = [&](__m256 v) VITAEMU_AVX2 { return _mm256_cvtps_ph(_mm256_blendv_ps(v, none, _mm256_cmp_ps(v, v, _CMP_UNORD_Q)), 0); };
    for (unsigned n = 0; n < lanes; n += 8) {
        const __m128i a = half(_mm256_loadu_ps(low + n)), b = high ? half(_mm256_loadu_ps(high + n)) : _mm_setzero_si128();
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + n), _mm_unpacklo_epi16(a, b));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + n + 4), _mm_unpackhi_epi16(a, b));
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void bytes_eights(const float* const from[4], std::uint32_t* out, unsigned lanes) {
    const __m256 one = _mm256_set1_ps(1.0f), most = _mm256_set1_ps(255.0f), half = _mm256_set1_ps(0.5f);
    for (unsigned n = 0; n < lanes; n += 8) {
        __m256i word = _mm256_setzero_si256();
        for (unsigned c = 0; c < 4 && from[c]; c++) {
            const __m256 held = _mm256_min_ps(_mm256_max_ps(_mm256_loadu_ps(from[c] + n), _mm256_setzero_ps()), one);
            const __m256i byte = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(held, most), half));
            word = _mm256_or_si256(word, _mm256_sll_epi32(byte, _mm_cvtsi32_si128(static_cast<int>(8 * c))));
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + n), word);
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 inline __m256i lanes_of(unsigned bits) {
    const __m256i each = _mm256_setr_epi32(1, 2, 4, 8, 16, 32, 64, 128);
    return _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_set1_epi32(static_cast<int>(bits)), each), each);
}

VITAEMU_AVX2 std::uint32_t depth_eights(const DepthRow& row, std::uint32_t bits, float* kept) {
    const __m256d start = _mm256_set1_pd(row.plane.start + row.plane.down * row.y), across = _mm256_set1_pd(row.plane.across), in = _mm256_set1_pd(row.x);
    const __m256d kept_bits = _mm256_castsi256_pd(_mm256_set1_epi64x(~((1ll << 29) - 1)));
    const __m256 zero = _mm256_setzero_ps();
    std::uint32_t out = 0;
    for (unsigned n = 0; n < 32; n += 8) {
        const unsigned here = bits >> n & 255;
        if (!here)
            continue;
        const auto four = [&](unsigned at) VITAEMU_AVX2 {
            const __m256d x = _mm256_add_pd(_mm256_add_pd(_mm256_setr_pd(0, 1, 2, 3), _mm256_set1_pd(at)), in);
            return _mm256_cvtpd_ps(_mm256_and_pd(_mm256_add_pd(start, _mm256_mul_pd(across, x)), kept_bits));
        };
        const __m256 z = _mm256_max_ps(zero, _mm256_set_m128(four(n + 4), four(n)));  // not a number stays what it is
        const __m256 there = _mm256_loadu_ps(kept + n);
        __m256 passes = zero;
        if (row.compare & 1)
            passes = _mm256_cmp_ps(z, there, _CMP_LT_OQ);
        if (row.compare & 2)
            passes = _mm256_or_ps(passes, _mm256_cmp_ps(z, there, _CMP_EQ_OQ));
        if (row.compare & 4)
            passes = _mm256_or_ps(passes, _mm256_cmp_ps(z, there, _CMP_GT_OQ));
        passes = _mm256_and_ps(passes, _mm256_castsi256_ps(lanes_of(here)));
        out |= static_cast<std::uint32_t>(_mm256_movemask_ps(passes)) << n;
        if (!row.stays)
            _mm256_storeu_ps(kept + n, _mm256_blendv_ps(there, z, passes));
    }
    _mm256_zeroupper();
    return out;
}

// Column by column of eight, of which few triangles have more than one.
VITAEMU_AVX2 void inside_lines_eights(const Sides& sides, unsigned first, unsigned last, std::uint32_t columns, std::uint32_t* lines) {
    const auto whole = [](std::int64_t v) VITAEMU_AVX2 { return _mm256_set1_epi32(static_cast<int>(v)); };
    const __m256i each = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    const __m256i down[3] = {whole(sides.down[0]), whole(sides.down[1]), whole(sides.down[2])};
    for (unsigned y = first; y <= last; y++)
        lines[y] = 0;
    for (unsigned x = 0; x < 32; x += 8) {
        if (!(columns >> x & 255))
            continue;
        __m256i side[3];
        for (unsigned n = 0; n < 3; n++)
            side[n] = _mm256_add_epi32(whole(sides.start[n] + sides.down[n] * first + sides.across[n] * x), _mm256_mullo_epi32(whole(sides.across[n]), each));
        for (unsigned y = first; y <= last; y++) {
            const __m256i any = _mm256_or_si256(_mm256_or_si256(side[0], side[1]), side[2]);
            lines[y] |= static_cast<std::uint32_t>(~_mm256_movemask_ps(_mm256_castsi256_ps(any)) & 255) << x;
            for (unsigned n = 0; n < 3; n++)
                side[n] = _mm256_add_epi32(side[n], down[n]);
        }
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void colour_eights(std::uint32_t* to, std::uint32_t colour, std::uint32_t bits) {
    const __m256i now = _mm256_set1_epi32(static_cast<int>(colour));
    for (unsigned x = 0; x < 32; x += 8)
        if (const unsigned here = bits >> x & 255)
            _mm256_maskstore_epi32(reinterpret_cast<int*>(to + x), lanes_of(here), now);
    _mm256_zeroupper();
}

VITAEMU_AVX2 std::uint32_t unlike_eights(const std::uint32_t* a, const std::uint32_t* b) {
    std::uint32_t same = 0;
    for (unsigned x = 0; x < 32; x += 8) {
        const __m256i alike = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + x)), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + x)));
        same |= static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(alike))) << x;
    }
    _mm256_zeroupper();
    return ~same;
}

VITAEMU_AVX2 void mean_eights(std::uint32_t* a, const std::uint32_t* b, const std::uint32_t* c, const std::uint32_t* d) {
    const __m256i zero = _mm256_setzero_si256();
    for (unsigned x = 0; x < 32; x += 8) {
        __m256i low = zero, high = zero;
        for (const std::uint32_t* const from : {static_cast<const std::uint32_t*>(a), b, c, d}) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(from + x));
            low = _mm256_add_epi16(low, _mm256_unpacklo_epi8(v, zero));
            high = _mm256_add_epi16(high, _mm256_unpackhi_epi8(v, zero));
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(a + x), _mm256_packus_epi16(_mm256_srli_epi16(low, 2), _mm256_srli_epi16(high, 2)));
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void place_eights(std::uint32_t* to, const std::uint32_t* from, unsigned bits) {
    const __m256i now = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(from)), there = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(to));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(to), _mm256_blendv_epi8(there, now, lanes_of(bits)));
    _mm256_zeroupper();
}
}  // namespace
#endif

float log2_of(float v) {
    using namespace lanes;
    if (!(v >= 0.0f))
        return std::numeric_limits<float>::quiet_NaN();
    if (v == 0.0f)
        return -kInfinite;
    if (v == kInfinite)
        return v;
    const bool small = v < 0x1p-126f;
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(small ? v * 0x1p24f : v);
    const std::int32_t turns = static_cast<std::int32_t>(bits - kRootOfHalf) >> 23;
    const float m = std::bit_cast<float>(bits - (static_cast<std::uint32_t>(turns) << 23)), whole = static_cast<float>(turns) - (small ? 24.0f : 0.0f);
    const float s = (m - 1.0f) / (m + 1.0f), square = s * s;
    float sum = kLog2[0];
    for (unsigned n = 1; n < 5; n++)
        sum = sum * square + kLog2[n];
    return whole + sum * s;
}

float exp2_of(float v) {
    using namespace lanes;
    if (v != v)
        return v;
    const float held = std::max(kLeastExp2, std::min(kMostExp2, v)), whole = std::floor(held + 0.5f), f = held - whole;
    float sum = kExp2[0];
    for (unsigned n = 1; n < 7; n++)
        sum = sum * f + kExp2[n];
    sum = sum * f + 1.0f;
    // In two steps, for what is smaller than a normal number
    const std::int32_t turns = static_cast<std::int32_t>(whole), first = turns >> 1;
    const auto power = [](std::int32_t n) { return std::bit_cast<float>(static_cast<std::uint32_t>(n + 127) << 23); };
    return sum * power(first) * power(turns - first);
}

namespace {
float shortened(float v) { return std::bit_cast<float>(v != v ? 0x7FFF'FF00u : std::bit_cast<std::uint32_t>(v) & ~0xFFu); }
}  // namespace

void interpolate(const TilePlane& value, const float* x, const float* y, float* out, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0)
        return interpolate_eights(value, x, y, out, lanes);
#endif
    for (unsigned n = 0; n < lanes; n++) {
        const double all = value.start + value.across * x[n] + value.down * y[n];
        out[n] = shortened(static_cast<float>(std::bit_cast<double>(std::bit_cast<std::uint64_t>(all) & ~((1ull << 37) - 1))));
    }
}

void find_divisors(const float* w, Divisors& out, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0)
        return divisors_eights(w, out, lanes);
#endif
    for (unsigned n = 0; n < lanes; n++) {
        const auto bits = std::bit_cast<std::uint32_t>(w[n]);
        const int up = static_cast<int>(bits >> 23 & 255), rest = static_cast<int>(bits >> 8 & 0x7FFF), piece = rest >> 11, t = (rest & 2047) - 1024;
        out.by[n] = rest ? static_cast<std::uint32_t>((kReciprocal[0][piece] + (kReciprocal[1][piece] * t >> 6) + (kReciprocal[2][piece] * (t * t) >> 12)) >> 12) : 0x8000;
        out.up[n] = up == 0 || up == 255 ? kNoDivisor : 126 - up + !rest;
        out.plain[n] = 1.0f / w[n];
    }
}

void divide(float* v, const Divisors& by, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0)
        return divide_eights(v, by, lanes);
#endif
    for (unsigned n = 0; n < lanes; n++) {
        const auto bits = std::bit_cast<std::uint32_t>(v[n]);
        const std::uint32_t whole = (bits >> 8 & 0x7FFF) | 0x8000;
        std::uint32_t product = whole * by.by[n] + 0x7000;
        for (unsigned k = 0; k < 11; k++)
            product -= whole >> k & 1 ? by.by[n] << k & 0x7FF : 0;
        const std::uint32_t large = product >> 31, rest = product >> (15 + large) & 0x7FFF;
        const int before = static_cast<int>(bits >> 23 & 255), up = before + static_cast<int>(large) + by.up[n];
        if (before == 0 || before == 255 || up < 1 || up > 254)
            v[n] = shortened(v[n] * by.plain[n]);
        else
            v[n] = std::bit_cast<float>(((bits ^ std::bit_cast<std::uint32_t>(by.plain[n])) & 0x8000'0000) | static_cast<std::uint32_t>(up) << 23 | rest << 8);
    }
}

void from_yuv_line(const FromYuv& k, const std::uint8_t* luma, const std::uint8_t* cb, const std::uint8_t* cr, unsigned apart, std::uint32_t* out, std::size_t count) {
    std::size_t n = 0;
#if VITAEMU_EIGHTS
    if (eights())
        yuv_eights(k, luma, cb, cr, apart, out, n = count / 16 * 16);
#endif
    for (; n < count; n++) {
        const std::int32_t y = luma[n], u = cb[n / 2 * apart], v = cr[n / 2 * apart];
        std::uint32_t pixel = 0xFF00'0000;
        for (unsigned c = 0; c < 3; c++)
            pixel |= static_cast<std::uint32_t>(std::clamp((y * k.by[c][0] + u * k.by[c][1] + v * k.by[c][2] + k.add[c] + 256) >> 9, 0, 255)) << (8 * c);
        out[n] = pixel;
    }
}

void mix_over(const std::uint32_t* above, std::uint32_t* under, std::size_t count, int alpha, bool added) {
    std::size_t n = 0;
#if VITAEMU_EIGHTS
    if (eights())
        mix_eights(above, under, n = count / 8 * 8, alpha, added);
#endif
    for (; n < count; n++) {
        const std::uint32_t w = above[n], a = alpha < 0 ? w >> 24 : static_cast<std::uint32_t>(alpha), share = added ? 255 : a;
        std::uint32_t out = 0xFF00'0000;
        for (unsigned at = 0; at < 24; at += 8) {
            const auto wide = [at](std::uint32_t v) { return (v >> at & 255) << 2 | (v >> at & 255) >> 6; };
            out |= std::min(1023u, (wide(w) * share + wide(under[n]) * (255 - a) + 127) / 255) >> 2 << at;
        }
        under[n] = out;
    }
}

void middles(unsigned first, float out[8]) {
#if VITAEMU_EIGHTS
    if (eights())
        return middles_eights(first, out);
#endif
    for (unsigned n = 0; n < 8; n++)
        out[n] = static_cast<float>(static_cast<int>(first + n)) + 0.5f;
}

std::uint32_t inside_sides(const std::int64_t start[3], const std::int64_t across[3]) {
#if VITAEMU_EIGHTS
    if (eights())
        return inside_eights(start, across);
#endif
    std::uint32_t out = 0;
    for (unsigned x = 0; x < 32; x++) {
        const auto side = [&](unsigned n) { return start[n] + across[n] * x; };
        if ((side(0) | side(1) | side(2)) >= 0)
            out |= 1u << x;
    }
    return out;
}

void inside_lines(const Sides& sides, unsigned first, unsigned last, std::uint32_t columns, std::uint32_t lines[32]) {
#if VITAEMU_EIGHTS
    if (eights() && sides.narrow)
        return inside_lines_eights(sides, first, last, columns, lines);
#endif
    for (unsigned y = first; y <= last; y++) {
        std::int64_t start[3];
        for (unsigned n = 0; n < 3; n++)
            start[n] = sides.start[n] + sides.down[n] * y;
        lines[y] = inside_sides(start, sides.across);
    }
}

void as_halves(const float* low, const float* high, std::uint32_t* out, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0)
        return halves_eights(low, high, out, lanes);
#endif
    const auto half = [](float v) { return v == v ? to_half(v) : 0x7FFF; };
    for (unsigned n = 0; n < lanes; n++)
        out[n] = half(low[n]) | (high ? half(high[n]) << 16 : 0);
}

void as_bytes(const float* const from[4], std::uint32_t* out, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0)
        return bytes_eights(from, out, lanes);
#endif
    std::fill_n(out, lanes, 0u);
    for (unsigned c = 0; c < 4 && from[c]; c++)
        for (unsigned n = 0; n < lanes; n++) {
            const float held = from[c][n] > 0.0f ? std::min(from[c][n], 1.0f) : 0.0f;  // not a number is 0
            out[n] |= static_cast<std::uint32_t>(static_cast<std::int32_t>(held * 255.0f + 0.5f)) << (8 * c);
        }
}

std::uint32_t test_depth(const DepthRow& row, std::uint32_t bits, float kept[32]) {
#if VITAEMU_EIGHTS
    if (eights())
        return depth_eights(row, bits, kept);
#endif
    std::uint32_t out = 0;
    for (unsigned n = 0; n < 32; n++) {
        if (!(bits >> n & 1))
            continue;
        const float z = std::max(row.depth_at(n), 0.0f);
        if (!((row.compare & 1 && z < kept[n]) || (row.compare & 2 && z == kept[n]) || (row.compare & 4 && z > kept[n])))
            continue;
        out |= 1u << n;
        if (!row.stays)
            kept[n] = z;
    }
    return out;
}

void place_eight(std::uint32_t* to, const std::uint32_t* from, unsigned bits) {
#if VITAEMU_EIGHTS
    if (eights())
        return place_eights(to, from, bits);
#endif
    for (unsigned n = 0; n < 8; n++)
        if (bits >> n & 1)
            to[n] = from[n];
}

void place_colour(std::uint32_t* to, std::uint32_t colour, std::uint32_t bits) {
#if VITAEMU_EIGHTS
    if (eights())
        return colour_eights(to, colour, bits);
#endif
    for (unsigned n = 0; n < 32; n++)
        if (bits >> n & 1)
            to[n] = colour;
}

std::uint32_t unlike(const std::uint32_t* a, const std::uint32_t* b) {
#if VITAEMU_EIGHTS
    if (eights())
        return unlike_eights(a, b);
#endif
    std::uint32_t out = 0;
    for (unsigned n = 0; n < 32; n++)
        out |= std::uint32_t{a[n] != b[n]} << n;
    return out;
}

void mean_of_bytes(std::uint32_t* a, const std::uint32_t* b, const std::uint32_t* c, const std::uint32_t* d) {
#if VITAEMU_EIGHTS
    if (eights())
        return mean_eights(a, b, c, d);
#endif
    for (unsigned n = 0; n < 32; n++) {
        std::uint32_t out = 0;
        for (unsigned at = 0; at < 32; at += 8)
            out |= ((a[n] >> at & 255) + (b[n] >> at & 255) + (c[n] >> at & 255) + (d[n] >> at & 255)) / 4 << at;
        a[n] = out;
    }
}

}  // namespace vitaemu
