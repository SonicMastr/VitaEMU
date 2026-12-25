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

#if VITAEMU_EIGHTS
namespace {
VITAEMU_AVX2 void interpolate_eights(const float* value, const float* x, const float* y, const float* w, float* out, unsigned lanes) {
    const __m256 start = _mm256_set1_ps(value[0]), across = _mm256_set1_ps(value[1]), down = _mm256_set1_ps(value[2]);
    for (unsigned n = 0; n < lanes; n += 8) {
        __m256 v = _mm256_add_ps(_mm256_add_ps(start, _mm256_mul_ps(across, _mm256_loadu_ps(x + n))), _mm256_mul_ps(down, _mm256_loadu_ps(y + n)));
        if (w)
            v = _mm256_mul_ps(v, _mm256_loadu_ps(w + n));
        _mm256_storeu_ps(out + n, v);
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void middles_eights(unsigned first, float from, float* out) {
    const __m256i at = _mm256_add_epi32(_mm256_set1_epi32(static_cast<int>(first)), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
    _mm256_storeu_ps(out, _mm256_sub_ps(_mm256_add_ps(_mm256_cvtepi32_ps(at), _mm256_set1_ps(0.5f)), _mm256_set1_ps(from)));
    _mm256_zeroupper();
}

VITAEMU_AVX2 void invert_eights(float* v, unsigned lanes) {
    for (unsigned n = 0; n < lanes; n += 8)
        _mm256_storeu_ps(v + n, _mm256_div_ps(_mm256_set1_ps(1.0f), _mm256_loadu_ps(v + n)));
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
    for (unsigned n = 0; n < lanes; n += 8) {
        const __m128i a = _mm256_cvtps_ph(_mm256_loadu_ps(low + n), 0), b = high ? _mm256_cvtps_ph(_mm256_loadu_ps(high + n), 0) : _mm_setzero_si128();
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
    const __m256 start = _mm256_set1_ps(row.start), across = _mm256_set1_ps(row.across), down = _mm256_set1_ps(row.down * row.y);
    const __m256 first = _mm256_setr_ps(0, 1, 2, 3, 4, 5, 6, 7), in = _mm256_set1_ps(row.x), zero = _mm256_setzero_ps();
    std::uint32_t out = 0;
    for (unsigned n = 0; n < 32; n += 8) {
        const unsigned here = bits >> n & 255;
        if (!here)
            continue;
        const __m256 x = _mm256_add_ps(_mm256_add_ps(first, _mm256_set1_ps(row.left + static_cast<float>(n))), in);
        __m256 z = _mm256_add_ps(_mm256_add_ps(start, _mm256_mul_ps(across, x)), down);
        z = _mm256_max_ps(zero, z);  // not a number stays what it is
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

void interpolate(const float* value, const float* x, const float* y, const float* w, float* out, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0)
        return interpolate_eights(value, x, y, w, out, lanes);
#endif
    for (unsigned n = 0; n < lanes; n++) {
        out[n] = value[0] + value[1] * x[n] + value[2] * y[n];
        if (w)
            out[n] *= w[n];
    }
}

void middles(unsigned first, float from, float out[8]) {
#if VITAEMU_EIGHTS
    if (eights())
        return middles_eights(first, from, out);
#endif
    for (unsigned n = 0; n < 8; n++)
        out[n] = static_cast<float>(static_cast<int>(first + n)) + 0.5f - from;
}

void invert(float* v, unsigned lanes) {
#if VITAEMU_EIGHTS
    if (eights() && lanes % 8 == 0)
        return invert_eights(v, lanes);
#endif
    for (unsigned n = 0; n < lanes; n++)
        v[n] = 1.0f / v[n];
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
    for (unsigned n = 0; n < lanes; n++)
        out[n] = to_half(low[n]) | (high ? to_half(high[n]) << 16 : 0);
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
        const float z = std::max(row.start + row.across * (row.left + static_cast<float>(n) + row.x) + row.down * row.y, 0.0f);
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
