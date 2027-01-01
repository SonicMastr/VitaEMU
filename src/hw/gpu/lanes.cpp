#include "hw/gpu/lanes.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <utility>

#include "hw/gpu/usse.h"

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace vitaemu {

namespace {
const bool kThere = [] {
#if !VITAEMU_EIGHTS
    return false;
#elif defined(__aarch64__)
    return true;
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
    {260302687, 245428136, 232162279, 220256208, 209512443, 199767068, 190888910, 182766573, 175306754, 168431647,
     162075671, 156182513, 150702122, 145593300, 140820484, 136349725},
    {-493350, -438528, -392350, -353126, -319485, -290465, -265215, -243103, -223650, -206461, -191169, -177504,
     -165277, -154237, -144287, -135266},
    {936, 781, 662, 564, 486, 422, 368, 321, 284, 252, 224, 200, 180, 162, 145, 134}};
constexpr int kNoDivisor = -1000;  // so that the outcome's exponent is none
}  // namespace

#if VITAEMU_EIGHTS
namespace {
// Of floats what the interpolators keep
VITAEMU_AVX2 inline __m256 short_eights(__m256 v) {
    const __m256 kept = _mm256_castsi256_ps(_mm256_set1_epi32(~0xFF));
    const __m256 none = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFF'FF00));
    return _mm256_blendv_ps(_mm256_and_ps(v, kept), none, _mm256_cmp_ps(v, v, _CMP_UNORD_Q));
}

#ifdef __aarch64__
// With ARM's own instructions, for the three together take a quarter of a picture's time.
void interpolate_eights(const TilePlane& value, const float* x, const float* y, float* out, unsigned lanes) {
    const float64x2_t start = vdupq_n_f64(value.start);
    const uint64x2_t kept = vdupq_n_u64(~((1ull << 37) - 1));
    const uint32x4_t whole = vdupq_n_u32(~0xFFu);
    // Only such planes give what is no number, which has all bits.
    const bool odd = !std::isfinite(value.start) || !std::isfinite(value.across) || !std::isfinite(value.down);
    for (unsigned n = 0; n < lanes; n += 4) {
        const float32x4_t across = vld1q_f32(x + n);
        const float32x4_t down = vld1q_f32(y + n);
        const auto two = [&](float64x2_t at_x, float64x2_t at_y) {
            const float64x2_t v =
                vaddq_f64(vaddq_f64(start, vmulq_n_f64(at_x, value.across)), vmulq_n_f64(at_y, value.down));
            return vreinterpretq_f64_u64(vandq_u64(vreinterpretq_u64_f64(v), kept));
        };
        const float64x2_t first = two(vcvt_f64_f32(vget_low_f32(across)), vcvt_f64_f32(vget_low_f32(down)));
        const float64x2_t second = two(vcvt_high_f64_f32(across), vcvt_high_f64_f32(down));
        const float32x4_t v = vcvt_high_f32_f64(vcvt_f32_f64(first), second);
        uint32x4_t bits = vandq_u32(vreinterpretq_u32_f32(v), whole);
        if (odd)
            bits = vbslq_u32(vceqq_f32(v, v), bits, vdupq_n_u32(0x7FFF'FF00));
        vst1q_u32(reinterpret_cast<std::uint32_t*>(out) + n, bits);
    }
}

void divisors_eights(const float* w, Divisors& out, unsigned lanes) {
    static const auto tables = [] {  // each table's 16 numbers as 64 bytes
        std::array<uint8x16x4_t, 3> all;
        for (unsigned k = 0; k < 3; k++)
            all[k] = vld1q_u8_x4(reinterpret_cast<const std::uint8_t*>(kReciprocal[k]));
        return all;
    }();
    const uint8x16x4_t t0 = tables[0];
    const uint8x16x4_t t1 = tables[1];
    const uint8x16x4_t t2 = tables[2];
    for (unsigned n = 0; n < lanes; n += 8) {
        uint32x4_t by[2];
        int32x4_t up[2];
        for (unsigned half = 0; half < 2; half++) {
            const float32x4_t v = vld1q_f32(w + n + 4 * half);
            const uint32x4_t bits = vreinterpretq_u32_f32(v);
            const uint32x4_t exponent = vandq_u32(vshrq_n_u32(bits, 23), vdupq_n_u32(255));
            const uint32x4_t rest = vandq_u32(vshrq_n_u32(bits, 8), vdupq_n_u32(0x7FFF));
            const int32x4_t t = vsubq_s32(vreinterpretq_s32_u32(vandq_u32(rest, vdupq_n_u32(2047))), vdupq_n_s32(1024));
            const uint8x16_t bytes =
                vreinterpretq_u8_u32(vmlaq_n_u32(vdupq_n_u32(0x0302'0100), vshrq_n_u32(rest, 11), 0x0404'0404));
            const auto coefficient = [&](const uint8x16x4_t& table) {
                return vreinterpretq_s32_u8(vqtbl4q_u8(table, bytes));
            };
            const int32x4_t first = vshrq_n_s32(vmulq_s32(coefficient(t1), t), 6);
            const int32x4_t second = vshrq_n_s32(vmulq_s32(coefficient(t2), vmulq_s32(t, t)), 12);
            const uint32x4_t sum =
                vreinterpretq_u32_s32(vshrq_n_s32(vaddq_s32(coefficient(t0), vaddq_s32(first, second)), 12));
            const uint32x4_t one = vceqzq_u32(rest);
            const uint32x4_t odd = vorrq_u32(vceqzq_u32(exponent), vceqq_u32(exponent, vdupq_n_u32(255)));
            by[half] = vbslq_u32(one, vdupq_n_u32(0x8000), sum);
            up[half] = vbslq_s32(odd, vdupq_n_s32(kNoDivisor),
                                 vreinterpretq_s32_u32(vsubq_u32(vsubq_u32(vdupq_n_u32(126), exponent), one)));
            const float32x4_t plain = vdivq_f32(vdupq_n_f32(1.0f), v);
            vst1q_u32(out.by + n + 4 * half, by[half]);
            vst1q_s32(out.up + n + 4 * half, up[half]);
            vst1q_f32(out.plain + n + 4 * half, plain);
            vst1_u16(out.sign + n + 4 * half, vshrn_n_u32(vreinterpretq_u32_f32(plain), 16));
        }
        const uint16x8_t both = vcombine_u16(vmovn_u32(by[0]), vmovn_u32(by[1]));
        vst1q_u16(out.short_by + n, both);
        vst1q_u16(out.short_up + n, vreinterpretq_u16_s16(vcombine_s16(vmovn_s32(up[0]), vmovn_s32(up[1]))));
        vst1_u8(out.low + n, vmovn_u16(both));
        vst1_u8(out.high + n, vshrn_n_u16(both, 8));
    }
}

// What the product of a and b leaves out is the sum of a's bit i times b's bit k in place i + k, as far as that is
// below 11. By fours of their bits, the lowest two pairs are all there. Of the three from place 8 on only what is
// below place 3 of theirs counts, for which there is this table: a's three bits, and b's times 8.
constexpr auto kCorner = [] {
    std::array<std::uint8_t, 64> all{};
    for (unsigned n = 0; n < 64; n++) {
        for (unsigned i = 0; i < 3; i++) {
            for (unsigned k = 0; i + k < 3; k++)
                all[n] = static_cast<std::uint8_t>(all[n] + ((n >> i & n >> (3 + k) & 1) << (i + k)));
        }
    }
    return all;
}();

void divide_eights(float* v, const Divisors& by, unsigned lanes) {
    const uint8x16x4_t corner = vld1q_u8_x4(kCorner.data());
    for (unsigned n = 0; n < lanes; n += 16) {
        const unsigned halves = lanes - n > 8 ? 2 : 1;  // the last may be eight, which are worked out twice then
        const auto at = [&](unsigned half) { return n + 8 * (half % halves); };
        uint32x4x2_t bits[2];
        uint16x8_t a[2];
        for (unsigned half = 0; half < 2; half++) {
            bits[half] = vld1q_u32_x2(reinterpret_cast<const std::uint32_t*>(v) + at(half));
            a[half] = vorrq_u16(vshrn_high_n_u32(vshrn_n_u32(bits[half].val[0], 8), bits[half].val[1], 8),
                                vdupq_n_u16(0x8000));
        }
        const uint8x16_t a_low = vuzp1q_u8(vreinterpretq_u8_u16(a[0]), vreinterpretq_u8_u16(a[1]));
        const uint8x16_t a_high = vuzp2q_u8(vreinterpretq_u8_u16(a[0]), vreinterpretq_u8_u16(a[1]));
        const uint8x16_t b_low = vcombine_u8(vld1_u8(by.low + at(0)), vld1_u8(by.low + at(1)));
        const uint8x16_t b_high = vcombine_u8(vld1_u8(by.high + at(0)), vld1_u8(by.high + at(1)));
        const uint8x16_t a_next = vshrq_n_u8(a_low, 4);
        const uint8x16_t b_next = vshrq_n_u8(b_low, 4);
        const auto of = [&](uint8x16_t x, uint8x16_t y) {
            return vqtbl4q_u8(corner, vandq_u8(vsliq_n_u8(x, y, 3), vdupq_n_u8(63)));
        };
        const uint8x16_t above =
            vmlsq_u8(vaddq_u8(vaddq_u8(of(a_low, b_high), of(a_next, b_next)), of(a_high, b_low)), a_next, b_next);
        const uint16x8_t dropped[2] = {
            vaddq_u16(vmull_u8(vget_low_u8(a_low), vget_low_u8(b_low)), vshll_n_u8(vget_low_u8(above), 8)),
            vaddq_u16(vmull_high_u8(a_low, b_low), vshll_high_n_u8(above, 8))};
        for (unsigned half = 0; half < halves; half++) {
            const unsigned from = at(half);
            const uint16x8_t b = vld1q_u16(by.short_by + from);
            const uint16x8_t rounding = vsubq_u16(vdupq_n_u16(0x7000), dropped[half]);  // never below 0
            const uint16x8_t first = vreinterpretq_u16_u32(
                vmlal_u16(vmovl_u16(vget_low_u16(rounding)), vget_low_u16(a[half]), vget_low_u16(b)));
            const uint16x8_t second = vreinterpretq_u16_u32(vmlal_high_u16(vmovl_high_u16(rounding), a[half], b));
            const uint16x8_t upper = vuzp2q_u16(first, second);
            const uint16x8_t lower = vuzp1q_u16(first, second);
            const uint16x8_t large = vcltzq_s16(vreinterpretq_s16_u16(upper));
            const uint16x8_t rest =
                vbicq_u16(vbslq_u16(large, upper, vsriq_n_u16(vshlq_n_u16(upper, 1), lower, 15)), vdupq_n_u16(0x8000));
            const uint16x8_t top =
                vuzp2q_u16(vreinterpretq_u16_u32(bits[half].val[0]), vreinterpretq_u16_u32(bits[half].val[1]));
            const uint16x8_t up = vshrq_n_u16(vshlq_n_u16(top, 1), 8);
            const uint16x8_t now = vaddq_u16(vsubq_u16(up, large), vld1q_u16(by.short_up + from));
            const uint16x8_t outcome = vbslq_u16(vdupq_n_u16(0x8000), veorq_u16(top, vld1q_u16(by.sign + from)),
                                                 vsraq_n_u16(vshlq_n_u16(now, 7), rest, 8));
            const uint16x8_t end = vshlq_n_u16(rest, 8);
            const auto unusual = [](uint16x8_t e) {
                return vcgtq_u16(vsubq_u16(e, vdupq_n_u16(1)), vdupq_n_u16(253));
            };  // below 1 or above 254
            const uint16x8_t odd = vorrq_u16(unusual(up), unusual(now));
            uint32x4_t out[2] = {vreinterpretq_u32_u16(vzip1q_u16(end, outcome)),
                                 vreinterpretq_u32_u16(vzip2q_u16(end, outcome))};
            if (vmaxvq_u16(odd)) {
                const __m256 plain =
                    short_eights(_mm256_mul_ps(_mm256_loadu_ps(v + from), _mm256_load_ps(by.plain + from)));
                out[0] =
                    vbslq_u32(vreinterpretq_u32_s32(vmovl_s16(vget_low_s16(vreinterpretq_s16_u16(odd)))),
                              vreinterpretq_u32_f32(simde__m128_to_neon_f32(_mm256_castps256_ps128(plain))), out[0]);
                out[1] =
                    vbslq_u32(vreinterpretq_u32_s32(vmovl_high_s16(vreinterpretq_s16_u16(odd))),
                              vreinterpretq_u32_f32(simde__m128_to_neon_f32(_mm256_extractf128_ps(plain, 1))), out[1]);
            }
            vst1q_u32(reinterpret_cast<std::uint32_t*>(v) + from, out[0]);
            vst1q_u32(reinterpret_cast<std::uint32_t*>(v) + from + 4, out[1]);
        }
    }
}
#elif defined(VITAEMU_AVX512)
#include "hw/gpu/lane_sixteens.inc"
#else
VITAEMU_AVX2 void interpolate_eights(const TilePlane& value, const float* x, const float* y, float* out,
                                     unsigned lanes) {
    const __m256d start = _mm256_set1_pd(value.start);
    const __m256d across = _mm256_set1_pd(value.across);
    const __m256d down = _mm256_set1_pd(value.down);
    const __m256d kept = _mm256_castsi256_pd(_mm256_set1_epi64x(~((1ll << 37) - 1)));
    for (unsigned n = 0; n < lanes; n += 8) {
        const auto four = [&](unsigned at) VITAEMU_AVX2 {
            const __m256d v =
                _mm256_add_pd(_mm256_add_pd(start, _mm256_mul_pd(across, _mm256_cvtps_pd(_mm_loadu_ps(x + at)))),
                              _mm256_mul_pd(down, _mm256_cvtps_pd(_mm_loadu_ps(y + at))));
            return _mm256_cvtpd_ps(_mm256_and_pd(v, kept));
        };
        _mm256_storeu_ps(out + n, short_eights(_mm256_set_m128(four(n + 4), four(n))));
    }
    _mm256_zeroupper();
}

// By sixteen, for half the bits are enough of the products' partial sums; the last may be eight.
VITAEMU_AVX2 void divisors_eights(const float* w, Divisors& out, unsigned lanes) {
    const __m256i whole = _mm256_set1_epi32(0x7FFF);
    const __m256i least = _mm256_set1_epi32(0x8000);
    const __m256i byte = _mm256_set1_epi32(255);
    const __m256i zero = _mm256_setzero_si256();
    const auto coefficient = [](const std::int32_t* from, __m256i n)
                                 VITAEMU_AVX2 { return _mm256_i32gather_epi32(from, n, 4); };
    for (unsigned n = 0; n < lanes; n += 16) {
        const unsigned halves = lanes - n > 8 ? 2 : 1;
        __m256i by[2] = {zero, zero};
        for (unsigned half = 0; half < halves; half++) {
            const __m256 v = _mm256_loadu_ps(w + n + 8 * half);
            const __m256i bits = _mm256_castps_si256(v);
            const __m256i up = _mm256_and_si256(_mm256_srli_epi32(bits, 23), byte);
            const __m256i rest = _mm256_and_si256(_mm256_srli_epi32(bits, 8), whole);
            const __m256i piece = _mm256_srli_epi32(rest, 11);
            const __m256i t =
                _mm256_sub_epi32(_mm256_and_si256(rest, _mm256_set1_epi32(2047)), _mm256_set1_epi32(1024));
            const __m256i first = _mm256_srai_epi32(_mm256_mullo_epi32(coefficient(kReciprocal[1], piece), t), 6);
            const __m256i second =
                _mm256_srai_epi32(_mm256_mullo_epi32(coefficient(kReciprocal[2], piece), _mm256_mullo_epi32(t, t)), 12);
            const __m256i sum = _mm256_srai_epi32(
                _mm256_add_epi32(coefficient(kReciprocal[0], piece), _mm256_add_epi32(first, second)), 12);
            const __m256i one = _mm256_cmpeq_epi32(rest, zero);
            const __m256i odd = _mm256_or_si256(_mm256_cmpeq_epi32(up, zero), _mm256_cmpeq_epi32(up, byte));
            by[half] = _mm256_blendv_epi8(sum, least, one);
            const __m256i more = _mm256_sub_epi32(_mm256_sub_epi32(_mm256_set1_epi32(126), up), one);
            _mm256_store_si256(reinterpret_cast<__m256i*>(out.by + n + 8 * half), by[half]);
            _mm256_store_si256(reinterpret_cast<__m256i*>(out.up + n + 8 * half),
                               _mm256_blendv_epi8(more, _mm256_set1_epi32(kNoDivisor), odd));
            _mm256_store_ps(out.plain + n + 8 * half, _mm256_div_ps(_mm256_set1_ps(1.0f), v));
        }
        const __m256i both = _mm256_packus_epi32(by[0], by[1]);
        for (int k = 0; k < 11; k++) {
            _mm256_store_si256(
                reinterpret_cast<__m256i*>(out.parts[k] + n),
                _mm256_and_si256(_mm256_sll_epi16(both, _mm_cvtsi32_si128(k)), _mm256_set1_epi16(0x7FF)));
        }
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void divide_eights(float* v, const Divisors& by, unsigned lanes) {
    const __m256i byte = _mm256_set1_epi32(255);
    const __m256i zero = _mm256_setzero_si256();
    for (unsigned n = 0; n < lanes; n += 16) {
        const unsigned halves = lanes - n > 8 ? 2 : 1;
        const __m256 values[2] = {_mm256_loadu_ps(v + n),
                                  halves > 1 ? _mm256_loadu_ps(v + n + 8) : _mm256_setzero_ps()};
        __m256i whole[2] = {zero, zero};
        for (unsigned half = 0; half < halves; half++) {
            whole[half] = _mm256_or_si256(
                _mm256_and_si256(_mm256_srli_epi32(_mm256_castps_si256(values[half]), 8), _mm256_set1_epi32(0x7FFF)),
                _mm256_set1_epi32(0x8000));
        }
        const __m256i both = _mm256_packus_epi32(whole[0], whole[1]);
        __m256i dropped = zero;
        for (int k = 0; k < 11; k++) {
            const __m256i there = _mm256_srai_epi16(_mm256_sll_epi16(both, _mm_cvtsi32_si128(15 - k)), 15);
            dropped = _mm256_add_epi16(
                dropped, _mm256_and_si256(there, _mm256_load_si256(reinterpret_cast<const __m256i*>(by.parts[k] + n))));
        }
        const __m256i less[2] = {_mm256_unpacklo_epi16(dropped, zero), _mm256_unpackhi_epi16(dropped, zero)};
        for (unsigned half = 0; half < halves; half++) {
            const __m256i bits = _mm256_castps_si256(values[half]);
            const __m256i up = _mm256_and_si256(_mm256_srli_epi32(bits, 23), byte);
            const __m256i product = _mm256_add_epi32(
                _mm256_sub_epi32(_mm256_mullo_epi32(whole[half], _mm256_load_si256(reinterpret_cast<const __m256i*>(
                                                                     by.by + n + 8 * half))),
                                 less[half]),
                _mm256_set1_epi32(0x7000));
            const __m256i large = _mm256_srli_epi32(product, 31);
            const __m256i rest = _mm256_and_si256(
                _mm256_srlv_epi32(product, _mm256_add_epi32(large, _mm256_set1_epi32(15))), _mm256_set1_epi32(0x7FFF));
            const __m256i now = _mm256_add_epi32(
                _mm256_add_epi32(up, large), _mm256_load_si256(reinterpret_cast<const __m256i*>(by.up + n + 8 * half)));
            const __m256 plain = _mm256_load_ps(by.plain + n + 8 * half);
            const __m256i sign = _mm256_and_si256(_mm256_xor_si256(bits, _mm256_castps_si256(plain)),
                                                  _mm256_set1_epi32(static_cast<int>(0x8000'0000)));
            const __m256 usual = _mm256_castsi256_ps(
                _mm256_or_si256(sign, _mm256_or_si256(_mm256_slli_epi32(now, 23), _mm256_slli_epi32(rest, 8))));
            const __m256i odd =
                _mm256_or_si256(_mm256_or_si256(_mm256_cmpeq_epi32(up, zero), _mm256_cmpeq_epi32(up, byte)),
                                _mm256_or_si256(_mm256_cmpgt_epi32(_mm256_set1_epi32(1), now),
                                                _mm256_cmpgt_epi32(now, _mm256_set1_epi32(254))));
            _mm256_storeu_ps(v + n + 8 * half, _mm256_blendv_ps(usual, short_eights(_mm256_mul_ps(values[half], plain)),
                                                                _mm256_castsi256_ps(odd)));
        }
    }
    _mm256_zeroupper();
}
#endif

VITAEMU_AVX2 void middles_eights(unsigned first, float* out) {
    const __m256i at =
        _mm256_add_epi32(_mm256_set1_epi32(static_cast<int>(first)), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
    _mm256_storeu_ps(out, _mm256_add_ps(_mm256_cvtepi32_ps(at), _mm256_set1_ps(0.5f)));
    _mm256_zeroupper();
}

// Sixteen at a time
VITAEMU_AVX2 void yuv_eights(const FromYuv& k, const std::uint8_t* luma, const std::uint8_t* cb, const std::uint8_t* cr,
                             unsigned apart, std::uint32_t* out, std::size_t count) {
    const __m256i none = _mm256_setzero_si256();
    const __m256i most = _mm256_set1_epi16(255);
    const __m256i opaque = _mm256_set1_epi16(static_cast<short>(0xFF00));
    __m256i bright_blue[3];
    __m256i red[3];
    __m256i add[3];
    for (unsigned c = 0; c < 3; c++) {
        bright_blue[c] = _mm256_set1_epi32((k.by[c][0] & 0xFFFF) | k.by[c][1] << 16);
        red[c] = _mm256_set1_epi32(k.by[c][2] & 0xFFFF);
        add[c] = _mm256_set1_epi32(k.add[c] + 256);
    }
    const auto twice = [](__m128i v) VITAEMU_AVX2 {
        return _mm256_set_m128i(_mm_unpackhi_epi16(v, v), _mm_unpacklo_epi16(v, v));
    };
    for (std::size_t n = 0; n < count; n += 16) {
        const __m256i y = _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(luma + n)));
        __m256i u;
        __m256i v;
        if (apart == 2) {
            const __m128i both = _mm_loadu_si128(reinterpret_cast<const __m128i*>(std::min(cb, cr) + n));
            const __m256i first = twice(_mm_and_si128(both, _mm_set1_epi16(255)));
            const __m256i second = twice(_mm_srli_epi16(both, 8));
            u = cb < cr ? first : second;
            v = cb < cr ? second : first;
        } else {
            u = twice(_mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(cb + n / 2))));
            v = twice(_mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(cr + n / 2))));
        }
        const __m256i yu[2] = {_mm256_unpacklo_epi16(y, u), _mm256_unpackhi_epi16(y, u)};
        const __m256i v0[2] = {_mm256_unpacklo_epi16(v, none), _mm256_unpackhi_epi16(v, none)};
        __m256i colour[3];
        for (unsigned c = 0; c < 3; c++) {
            const auto half = [&](unsigned h) VITAEMU_AVX2 {
                return _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(yu[h], bright_blue[c]),
                                                                           _mm256_madd_epi16(v0[h], red[c])),
                                                          add[c]),
                                         9);
            };
            colour[c] = _mm256_max_epi16(_mm256_min_epi16(_mm256_packs_epi32(half(0), half(1)), most), none);
        }
        const __m256i low = _mm256_or_si256(colour[0], _mm256_slli_epi16(colour[1], 8));
        const __m256i high = _mm256_or_si256(colour[2], opaque);
        const __m256i a = _mm256_unpacklo_epi16(low, high);
        const __m256i b = _mm256_unpackhi_epi16(low, high);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + n), _mm256_permute2x128_si256(a, b, 0x20));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + n + 8), _mm256_permute2x128_si256(a, b, 0x31));
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void mix_eights(const std::uint32_t* above, std::uint32_t* under, std::size_t count, int alpha,
                             bool added) {
    const __m256i byte = _mm256_set1_epi32(255);
    const __m256i full = _mm256_set1_epi32(static_cast<int>(0xFF00'0000));
    const __m256i most = _mm256_set1_epi32(1023);
    const __m256i all = _mm256_set1_epi32(alpha);
    const auto wide = [&](__m256i w, int at) VITAEMU_AVX2 {
        const __m256i c = _mm256_and_si256(_mm256_srl_epi32(w, _mm_cvtsi32_si128(at)), byte);
        return _mm256_or_si256(_mm256_slli_epi32(c, 2), _mm256_srli_epi32(c, 6));
    };
    for (std::size_t n = 0; n < count; n += 8) {
        auto* const to = reinterpret_cast<__m256i*>(under + n);
        const __m256i w = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(above + n));
        const __m256i p = _mm256_loadu_si256(to);
        const __m256i a = alpha < 0 ? _mm256_srli_epi32(w, 24) : all;
        if (_mm256_testc_si256(a, byte)) {  // all 255
            _mm256_storeu_si256(to, _mm256_or_si256(w, full));
            continue;
        }
        const __m256i share = added ? byte : a;
        const __m256i rest = _mm256_sub_epi32(byte, a);
        __m256i out = full;
        for (int at = 0; at < 24; at += 8) {
            const __m256i sum = _mm256_add_epi32(
                _mm256_add_epi32(_mm256_mullo_epi32(wide(w, at), share), _mm256_mullo_epi32(wide(p, at), rest)),
                _mm256_set1_epi32(127));
            // Below 2^20, so a float has all of it, and a little more makes up for a quotient that is just too small
            const __m256i over = _mm256_cvttps_epi32(_mm256_add_ps(
                _mm256_mul_ps(_mm256_cvtepi32_ps(sum), _mm256_set1_ps(1.0f / 255)), _mm256_set1_ps(0.001f)));
            out = _mm256_or_si256(
                out, _mm256_sll_epi32(_mm256_srli_epi32(_mm256_min_epi32(over, most), 2), _mm_cvtsi32_si128(at)));
        }
        _mm256_storeu_si256(to, out);
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 std::uint32_t inside_eights(const std::int64_t start[3], const std::int64_t across[3]) {
    __m256i side[3];
    __m256i step[3];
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
    const auto half = [&](__m256 v) VITAEMU_AVX2 {
        return _mm256_cvtps_ph(_mm256_blendv_ps(v, none, _mm256_cmp_ps(v, v, _CMP_UNORD_Q)), 0);
    };
    for (unsigned n = 0; n < lanes; n += 8) {
        const __m128i a = half(_mm256_loadu_ps(low + n));
        const __m128i b = high ? half(_mm256_loadu_ps(high + n)) : _mm_setzero_si128();
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + n), _mm_unpacklo_epi16(a, b));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + n + 4), _mm_unpackhi_epi16(a, b));
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void bytes_eights(const float* const from[4], std::uint32_t* out, unsigned lanes) {
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256 most = _mm256_set1_ps(255.0f);
    const __m256 half = _mm256_set1_ps(0.5f);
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

#ifdef __aarch64__
// With ARM's own instructions, which say what a line has in a few steps: that is most of what these do.
constexpr std::array<std::uint32_t, 8> kEach{1, 2, 4, 8, 16, 32, 64, 128};
struct EightLanes {  // all ones for the lanes of eight whose bits are set
    uint32x4_t low, high;
};
inline EightLanes lanes_of(unsigned bits) {
    const uint32x4x2_t each = vld1q_u32_x2(kEach.data());
    const uint32x4_t all = vdupq_n_u32(bits);
    return {vtstq_u32(all, each.val[0]), vtstq_u32(all, each.val[1])};
}

std::uint32_t depth_eights(const DepthRow& row, std::uint32_t bits, float* kept) {
    static constexpr std::array<double, 8> kPlaces{0, 1, 2, 3, 4, 5, 6, 7};
    const float64x2_t start = vdupq_n_f64(row.plane.start + row.plane.down * row.y);
    const uint64x2_t kept_bits = vdupq_n_u64(~((1ull << 29) - 1));
    const float64x2x4_t places = vld1q_f64_x4(kPlaces.data());
    const uint32x4x2_t each = vld1q_u32_x2(kEach.data());
    std::uint32_t out = 0;
    for (unsigned n = 0; n < 32; n += 8) {
        const unsigned here = bits >> n & 255;
        if (!here)
            continue;
        const float64x2_t from = vdupq_n_f64(n + static_cast<double>(row.x));
        const auto two = [&](float64x2_t at) {
            const float64x2_t v = vaddq_f64(start, vmulq_n_f64(vaddq_f64(at, from), row.plane.across));
            return vreinterpretq_f64_u64(vandq_u64(vreinterpretq_u64_f64(v), kept_bits));
        };
        const uint32x4_t wanted = vdupq_n_u32(here);
        const auto four = [&](float64x2_t first, float64x2_t second, float* at, uint32x4_t each_of) {
            const uint32x4_t v = vreinterpretq_u32_f32(vcvt_high_f32_f64(vcvt_f32_f64(two(first)), two(second)));
            // 0 for what is below; not a number stays what it is
            const float32x4_t z = vreinterpretq_f32_u32(vbicq_u32(v, vcltzq_f32(vreinterpretq_f32_u32(v))));
            const float32x4_t there = vld1q_f32(at);
            uint32x4_t passes = vdupq_n_u32(0);
            if (row.compare & 1)
                passes = vcltq_f32(z, there);
            if (row.compare & 2)
                passes = vorrq_u32(passes, vceqq_f32(z, there));
            if (row.compare & 4)
                passes = vorrq_u32(passes, vcgtq_f32(z, there));
            passes = vandq_u32(passes, vtstq_u32(wanted, each_of));
            if (!row.stays)
                vst1q_f32(at, vbslq_f32(passes, z, there));
            return vandq_u32(passes, each_of);
        };
        const uint32x4_t low = four(places.val[0], places.val[1], kept + n, each.val[0]);
        const uint32x4_t high = four(places.val[2], places.val[3], kept + n + 4, each.val[1]);
        out |= vaddvq_u32(vorrq_u32(low, high)) << n;
    }
    return out;
}

// Column by column of eight, of which few triangles have more than one, and four lines at a time.
void inside_lines_eights(const Sides& sides, unsigned first, unsigned last, std::uint32_t columns,
                         std::uint32_t* lines) {
    static constexpr std::array<std::int32_t, 8> kPlaces{0, 1, 2, 3, 4, 5, 6, 7};
    static constexpr std::array<std::uint8_t, 16> kBits{1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    const int32x4x2_t places = vld1q_s32_x2(kPlaces.data());
    const uint8x16_t bits = vld1q_u8(kBits.data());
    const int32x4_t down[3] = {vdupq_n_s32(static_cast<std::int32_t>(sides.down[0])),
                               vdupq_n_s32(static_cast<std::int32_t>(sides.down[1])),
                               vdupq_n_s32(static_cast<std::int32_t>(sides.down[2]))};
    for (unsigned y = first; y <= last; y++)
        lines[y] = 0;
    for (unsigned x = 0; x < 32; x += 8) {
        if (!(columns >> x & 255))
            continue;
        int32x4_t low[3];
        int32x4_t high[3];
        for (unsigned n = 0; n < 3; n++) {
            const int32x4_t start =
                vdupq_n_s32(static_cast<std::int32_t>(sides.start[n] + sides.down[n] * first + sides.across[n] * x));
            const auto across = static_cast<std::int32_t>(sides.across[n]);
            low[n] = vmlaq_n_s32(start, places.val[0], across);
            high[n] = vmlaq_n_s32(start, places.val[1], across);
        }
        // The upper halves of what has its highest bit set where one of the three is below 0
        const auto line = [&] {
            const uint16x8_t any = vuzp2q_u16(vreinterpretq_u16_s32(vorrq_s32(vorrq_s32(low[0], low[1]), low[2])),
                                              vreinterpretq_u16_s32(vorrq_s32(vorrq_s32(high[0], high[1]), high[2])));
            for (unsigned n = 0; n < 3; n++) {
                low[n] = vaddq_s32(low[n], down[n]);
                high[n] = vaddq_s32(high[n], down[n]);
            }
            return vreinterpretq_u8_u16(any);
        };
        const auto inside = [&](uint8x16_t one, uint8x16_t other) {
            return vandq_u8(vcgezq_s8(vreinterpretq_s8_u8(vuzp2q_u8(one, other))), bits);
        };
        for (unsigned y = first; y <= last; y += 4) {
            const uint8x16_t one = line();
            const uint8x16_t two = line();
            uint8x16_t upper = inside(one, two);
            uint8x16_t lower = upper;
            if (y + 2 <= last) {
                const uint8x16_t three = line();
                lower = inside(three, line());
            }
            upper = vpaddq_u8(upper, lower);
            upper = vpaddq_u8(upper, upper);
            const std::uint32_t four = vgetq_lane_u32(vreinterpretq_u32_u8(vpaddq_u8(upper, upper)), 0);
            for (unsigned n = 0; n < 4 && y + n <= last; n++)
                lines[y + n] |= (four >> 8 * n & 255) << x;
        }
    }
}

void colour_eights(std::uint32_t* to, std::uint32_t colour, std::uint32_t bits) {
    const uint32x4_t now = vdupq_n_u32(colour);
    for (unsigned x = 0; x < 32; x += 8) {
        if (const unsigned here = bits >> x & 255) {
            const EightLanes which = lanes_of(here);
            vst1q_u32(to + x, vbslq_u32(which.low, now, vld1q_u32(to + x)));
            vst1q_u32(to + x + 4, vbslq_u32(which.high, now, vld1q_u32(to + x + 4)));
        }
    }
}

void place_eights(std::uint32_t* to, const std::uint32_t* from, unsigned bits) {
    const EightLanes which = lanes_of(bits);
    vst1q_u32(to, vbslq_u32(which.low, vld1q_u32(from), vld1q_u32(to)));
    vst1q_u32(to + 4, vbslq_u32(which.high, vld1q_u32(from + 4), vld1q_u32(to + 4)));
}
#elif !defined(VITAEMU_AVX512)
VITAEMU_AVX2 inline __m256i lanes_of(unsigned bits) {
    const __m256i each = _mm256_setr_epi32(1, 2, 4, 8, 16, 32, 64, 128);
    return _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_set1_epi32(static_cast<int>(bits)), each), each);
}

VITAEMU_AVX2 std::uint32_t depth_eights(const DepthRow& row, std::uint32_t bits, float* kept) {
    const __m256d start = _mm256_set1_pd(row.plane.start + row.plane.down * row.y);
    const __m256d across = _mm256_set1_pd(row.plane.across);
    const __m256d in = _mm256_set1_pd(row.x);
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
VITAEMU_AVX2 void inside_lines_eights(const Sides& sides, unsigned first, unsigned last, std::uint32_t columns,
                                      std::uint32_t* lines) {
    const auto whole = [](std::int64_t v) VITAEMU_AVX2 { return _mm256_set1_epi32(static_cast<int>(v)); };
    const __m256i each = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    const __m256i down[3] = {whole(sides.down[0]), whole(sides.down[1]), whole(sides.down[2])};
    for (unsigned y = first; y <= last; y++)
        lines[y] = 0;
    for (unsigned x = 0; x < 32; x += 8) {
        if (!(columns >> x & 255))
            continue;
        __m256i side[3];
        for (unsigned n = 0; n < 3; n++) {
            side[n] = _mm256_add_epi32(whole(sides.start[n] + sides.down[n] * first + sides.across[n] * x),
                                       _mm256_mullo_epi32(whole(sides.across[n]), each));
        }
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
    for (unsigned x = 0; x < 32; x += 8) {
        if (const unsigned here = bits >> x & 255) {
            auto* const at = reinterpret_cast<__m256i*>(to + x);
            _mm256_storeu_si256(at, _mm256_blendv_epi8(_mm256_loadu_si256(at), now, lanes_of(here)));
        }
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void place_eights(std::uint32_t* to, const std::uint32_t* from, unsigned bits) {
    const __m256i now = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(from));
    const __m256i there = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(to));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(to), _mm256_blendv_epi8(there, now, lanes_of(bits)));
    _mm256_zeroupper();
}
#endif

VITAEMU_AVX2 std::uint32_t unlike_eights(const std::uint32_t* a, const std::uint32_t* b) {
    std::uint32_t same = 0;
    for (unsigned x = 0; x < 32; x += 8) {
        const __m256i alike = _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + x)),
                                                 _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + x)));
        same |= static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(alike))) << x;
    }
    _mm256_zeroupper();
    return ~same;
}

VITAEMU_AVX2 void mean_eights(std::uint32_t* a, const std::uint32_t* b, const std::uint32_t* c,
                              const std::uint32_t* d) {
    const __m256i zero = _mm256_setzero_si256();
    for (unsigned x = 0; x < 32; x += 8) {
        __m256i low = zero;
        __m256i high = zero;
        for (const std::uint32_t* const from : {static_cast<const std::uint32_t*>(a), b, c, d}) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(from + x));
            low = _mm256_add_epi16(low, _mm256_unpacklo_epi8(v, zero));
            high = _mm256_add_epi16(high, _mm256_unpackhi_epi8(v, zero));
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(a + x),
                            _mm256_packus_epi16(_mm256_srli_epi16(low, 2), _mm256_srli_epi16(high, 2)));
    }
    _mm256_zeroupper();
}

}  // namespace
#endif

float log2_of(float v) {
    using lanes::kInfinite, lanes::kLog2, lanes::kRootOfHalf;
    if (!(v >= 0.0f))
        return std::numeric_limits<float>::quiet_NaN();
    if (v == 0.0f)
        return -kInfinite;
    if (v == kInfinite)
        return v;
    const bool small = v < 0x1p-126f;
    const auto bits = std::bit_cast<std::uint32_t>(small ? v * 0x1p24f : v);
    const std::int32_t turns = static_cast<std::int32_t>(bits - kRootOfHalf) >> 23;
    const auto m = std::bit_cast<float>(bits - (static_cast<std::uint32_t>(turns) << 23));
    const float whole = static_cast<float>(turns) - (small ? 24.0f : 0.0f);
    const float s = (m - 1.0f) / (m + 1.0f);
    const float square = s * s;
    float sum = kLog2[0];
    for (unsigned n = 1; n < 5; n++)
        sum = sum * square + kLog2[n];
    return whole + sum * s;
}

float exp2_of(float v) {
    using lanes::kExp2, lanes::kLeastExp2, lanes::kMostExp2;
    if (v != v)
        return v;
    const float held = std::max(kLeastExp2, std::min(kMostExp2, v));
    const float whole = std::floor(held + 0.5f);
    const float f = held - whole;
    float sum = kExp2[0];
    for (unsigned n = 1; n < 7; n++)
        sum = sum * f + kExp2[n];
    sum = sum * f + 1.0f;
    // In two steps, for what is smaller than a normal number
    const auto turns = static_cast<std::int32_t>(whole);
    const std::int32_t first = turns >> 1;
    const auto power = [](std::int32_t n) { return std::bit_cast<float>(static_cast<std::uint32_t>(n + 127) << 23); };
    return sum * power(first) * power(turns - first);
}

namespace {
float shortened(float v) {
    return std::bit_cast<float>(v != v ? 0x7FFF'FF00u : std::bit_cast<std::uint32_t>(v) & ~0xFFu);
}
}  // namespace

void interpolate(const TilePlane& value, const float* x, const float* y, float* out, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0) {
        interpolate_eights(value, x, y, out, lanes);
        return;
    }
#endif
    for (unsigned n = 0; n < lanes; n++) {
        const double all = value.start + value.across * x[n] + value.down * y[n];
        out[n] = shortened(
            static_cast<float>(std::bit_cast<double>(std::bit_cast<std::uint64_t>(all) & ~((1ull << 37) - 1))));
    }
}

void find_divisors(const float* w, Divisors& out, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0) {
        divisors_eights(w, out, lanes);
        return;
    }
#endif
    for (unsigned n = 0; n < lanes; n++) {
        const auto bits = std::bit_cast<std::uint32_t>(w[n]);
        const int up = static_cast<int>(bits >> 23 & 255);
        const int rest = static_cast<int>(bits >> 8 & 0x7FFF);
        const int piece = rest >> 11;
        const int t = (rest & 2047) - 1024;
        out.by[n] = rest ? static_cast<std::uint32_t>((kReciprocal[0][piece] + (kReciprocal[1][piece] * t >> 6) +
                                                       (kReciprocal[2][piece] * (t * t) >> 12)) >>
                                                      12)
                         : 0x8000;
        out.up[n] = up == 0 || up == 255 ? kNoDivisor : 126 - up + !rest;
        out.plain[n] = 1.0f / w[n];
    }
}

void divide(float* v, const Divisors& by, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0) {
        divide_eights(v, by, lanes);
        return;
    }
#endif
    for (unsigned n = 0; n < lanes; n++) {
        const auto bits = std::bit_cast<std::uint32_t>(v[n]);
        const std::uint32_t whole = (bits >> 8 & 0x7FFF) | 0x8000;
        std::uint32_t product = whole * by.by[n] + 0x7000;
        for (unsigned k = 0; k < 11; k++)
            product -= whole >> k & 1 ? by.by[n] << k & 0x7FF : 0;
        const std::uint32_t large = product >> 31;
        const std::uint32_t rest = product >> (15 + large) & 0x7FFF;
        const int before = static_cast<int>(bits >> 23 & 255);
        const int up = before + static_cast<int>(large) + by.up[n];
        if (before == 0 || before == 255 || up < 1 || up > 254) {
            v[n] = shortened(v[n] * by.plain[n]);
        } else {
            v[n] = std::bit_cast<float>(((bits ^ std::bit_cast<std::uint32_t>(by.plain[n])) & 0x8000'0000) |
                                        static_cast<std::uint32_t>(up) << 23 | rest << 8);
        }
    }
}

void from_yuv_line(const FromYuv& k, const std::uint8_t* luma, const std::uint8_t* cb, const std::uint8_t* cr,
                   unsigned apart, std::uint32_t* out, std::size_t count) {
    std::size_t n = 0;
#if VITAEMU_EIGHTS
    if (eights())
        yuv_eights(k, luma, cb, cr, apart, out, n = count / 16 * 16);
#endif
    for (; n < count; n++) {
        const std::int32_t y = luma[n];
        const std::int32_t u = cb[n / 2 * apart];
        const std::int32_t v = cr[n / 2 * apart];
        std::uint32_t pixel = 0xFF00'0000;
        for (unsigned c = 0; c < 3; c++) {
            pixel |= static_cast<std::uint32_t>(
                         std::clamp((y * k.by[c][0] + u * k.by[c][1] + v * k.by[c][2] + k.add[c] + 256) >> 9, 0, 255))
                     << (8 * c);
        }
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
        const std::uint32_t w = above[n];
        const std::uint32_t a = alpha < 0 ? w >> 24 : static_cast<std::uint32_t>(alpha);
        const std::uint32_t share = added ? 255 : a;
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
    if (eights()) {
        middles_eights(first, out);
        return;
    }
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
    if (eights() && sides.narrow) {
        inside_lines_eights(sides, first, last, columns, lines);
        return;
    }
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
    if (eights() && lanes % 8 == 0) {
        halves_eights(low, high, out, lanes);
        return;
    }
#endif
    const auto half = [](float v) { return v == v ? to_half(v) : 0x7FFF; };
    for (unsigned n = 0; n < lanes; n++)
        out[n] = half(low[n]) | (high ? half(high[n]) << 16 : 0);
}

void as_bytes(const float* const from[4], std::uint32_t* out, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0) {
        bytes_eights(from, out, lanes);
        return;
    }
#endif
    std::fill_n(out, lanes, 0u);
    for (unsigned c = 0; c < 4 && from[c]; c++) {
        for (unsigned n = 0; n < lanes; n++) {
            const float held = from[c][n] > 0.0f ? std::min(from[c][n], 1.0f) : 0.0f;  // not a number is 0
            // NOLINTNEXTLINE(bugprone-incorrect-roundings): a half more in floats, then cut off, as bytes_eights does
            out[n] |= static_cast<std::uint32_t>(static_cast<std::int32_t>(held * 255.0f + 0.5f)) << (8 * c);
        }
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
        if (!((row.compare & 1 && z < kept[n]) || (row.compare & 2 && z == kept[n]) ||
              (row.compare & 4 && z > kept[n])))
            continue;
        out |= 1u << n;
        if (!row.stays)
            kept[n] = z;
    }
    return out;
}

void place_eight(std::uint32_t* to, const std::uint32_t* from, unsigned bits) {
#if VITAEMU_EIGHTS
    if (eights()) {
        place_eights(to, from, bits);
        return;
    }
#endif
    for (unsigned n = 0; n < 8; n++) {
        if (bits >> n & 1)
            to[n] = from[n];
    }
}

void place_colour(std::uint32_t* to, std::uint32_t colour, std::uint32_t bits) {
#if VITAEMU_EIGHTS
    if (eights()) {
        colour_eights(to, colour, bits);
        return;
    }
#endif
    for (unsigned n = 0; n < 32; n++) {
        if (bits >> n & 1)
            to[n] = colour;
    }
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
    if (eights()) {
        mean_eights(a, b, c, d);
        return;
    }
#endif
    for (unsigned n = 0; n < 32; n++) {
        std::uint32_t out = 0;
        for (unsigned at = 0; at < 32; at += 8)
            out |= ((a[n] >> at & 255) + (b[n] >> at & 255) + (c[n] >> at & 255) + (d[n] >> at & 255)) / 4 << at;
        a[n] = out;
    }
}

}  // namespace vitaemu
