// What the drawing does for many pixels at once: eight at a time where the processor can,
// with the same outcome where it cannot.
#pragma once

#include <cstdint>
#include <limits>

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#define VITAEMU_EIGHTS 1
#ifdef _MSC_VER
#define VITAEMU_AVX2
#define VITAEMU_ALWAYS __forceinline
#else
#define VITAEMU_AVX2 __attribute__((target("avx2,f16c")))
#define VITAEMU_ALWAYS inline __attribute__((always_inline))
#endif
#endif

namespace vitaemu {

// The processor has AVX2 and 16-bit floats, the system keeps their registers, and nobody has
// asked to do without them.
bool eights();
void allow_eights(bool allowed);  // for tests, while nothing is drawn

// While there is one, floats that are smaller than a normal number are 0, given or taken: that is
// how the shader processor works with them.
class FlushDenormals {
public:
#if VITAEMU_EIGHTS
    FlushDenormals() : before_(_mm_getcsr()) { _mm_setcsr(before_ | 0x8040); }
    ~FlushDenormals() { _mm_setcsr(before_); }
    FlushDenormals(const FlushDenormals&) = delete;
    FlushDenormals& operator=(const FlushDenormals&) = delete;

private:
    unsigned before_;
#endif
};

// The pixels of a tile are done in groups of up to four pieces of 8 x 2. A piece has 16 lanes:
// its upper line, then its lower one.
inline constexpr unsigned kPiece = 16, kBelow = 8;

// The logarithm and the power of 2, exact for whole powers and else within three of the last
// place. The C library's own differ from processor to processor; these are sums and products in
// one order, so that they come out the same everywhere, and eight at a time (log2_eights).
float log2_of(float v);
float exp2_of(float v);

// value[0] + value[1] * x + value[2] * y at each lane, times w if there is one.
void interpolate(const float* value, const float* x, const float* y, const float* w, float* out, unsigned lanes);

// The middles of eight pixels of a line, the first of which is the pixel `first`, less `from`.
void middles(unsigned first, float from, float out[8]);
// 1 / v at each lane.
void invert(float* v, unsigned lanes);

// For 32 pixels of a row, a bit for each: none of the three sides' values is below 0. They are
// `start` at the first pixel, and `across` more at each next one.
std::uint32_t inside_sides(const std::int64_t start[3], const std::int64_t across[3]);

// The same for the lines `first` to `last` of a tile, of which only the pixels of `columns` count:
// the values are `down` more on each next line. All that comes up fits into 32 bits if `narrow`.
struct Sides {
    std::int64_t start[3], across[3], down[3];
    bool narrow;
};
void inside_lines(const Sides& sides, unsigned first, unsigned last, std::uint32_t columns, std::uint32_t lines[32]);

// Pairs of values as 16-bit floats, the first ones in the low half; and four values, held
// between 0 and 1, as bytes, the first one the lowest.
void as_halves(const float* low, const float* high, std::uint32_t* out, unsigned lanes);
void as_bytes(const float* const from[4], std::uint32_t* out, unsigned lanes);

// The depth test of a row of 32 pixels: of those in `bits`, the ones that pass.
struct DepthRow {
    float start, across, down;  // the plane of the depth
    float left, x, y;           // the row's first pixel on the screen, and what it is off by in the plane; its line in it
    std::uint32_t compare;      // a bit each for less, equal and greater
    bool stays;                 // what passes does not leave its depth there
};
std::uint32_t test_depth(const DepthRow& row, std::uint32_t bits, float kept[32]);

// Of eight pixels, those whose bit is set, over the ones that are there; and one colour for the
// pixels of a row of 32 whose bits are set.
void place_eight(std::uint32_t* to, const std::uint32_t* from, unsigned bits);
void place_colour(std::uint32_t* to, std::uint32_t colour, std::uint32_t bits);

// A bit for each pixel of two rows of 32 that is not the same in both.
std::uint32_t unlike(const std::uint32_t* a, const std::uint32_t* b);

// The mean of four samples of each pixel of a row of 32, byte by byte and cut off, into the first.
void mean_of_bytes(std::uint32_t* a, const std::uint32_t* b, const std::uint32_t* c, const std::uint32_t* d);

namespace lanes {
// log2(m) for m from the root of 1/2 to the root of 2: s times a series in s * s, s = (m - 1) / (m + 1)
inline constexpr float kLog2[] = {3.20598898e-1f, 4.12198583e-1f, 5.77078016e-1f, 9.61796694e-1f, 2.88539008f};
// 2^f for f from -1/2 to 1/2: ln(2)^n / n!, from n = 7 down to 1
inline constexpr float kExp2[] = {1.52527338e-5f, 1.54035304e-4f, 1.33335581e-3f, 9.61812911e-3f, 5.55041087e-2f, 2.40226507e-1f, 6.93147181e-1f};
inline constexpr std::uint32_t kRootOfHalf = 0x3F35'04F3;
inline constexpr float kInfinite = std::numeric_limits<float>::infinity();
inline constexpr float kMostExp2 = 129.0f, kLeastExp2 = -152.0f;  // from here on it is infinite, or 0

#if VITAEMU_EIGHTS
// What to_shader_half gives (usse.h).
VITAEMU_AVX2 VITAEMU_ALWAYS __m128i shader_halves(__m256 v) {
    __m128i out = _mm256_cvtps_ph(v, 0);
    const __m128i most = _mm_set1_epi16(0x7C00), odd = _mm_cmpeq_epi16(_mm_and_si128(out, most), most);
    if (!_mm_testz_si128(odd, odd)) [[unlikely]] {
        const auto narrow = [](__m256 mask) VITAEMU_AVX2 {
            const __m256i words = _mm256_castps_si256(mask);
            return _mm_packs_epi32(_mm256_castsi256_si128(words), _mm256_extracti128_si256(words, 1));
        };
        const __m256 size = _mm256_andnot_ps(_mm256_set1_ps(-0.0f), v);
        const __m128i finite = narrow(_mm256_cmp_ps(size, _mm256_set1_ps(kInfinite), _CMP_LT_OQ)), none = narrow(_mm256_cmp_ps(v, v, _CMP_UNORD_Q));
        out = _mm_add_epi16(out, _mm_and_si128(odd, finite));  // one less
        out = _mm_or_si128(out, _mm_srli_epi16(none, 1));
    }
    return out;
}
// The same steps as in log2_of and exp2_of. What is not a number comes out as one that is not.
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 log2_eights(__m256 v) {
    const __m256 zero = _mm256_setzero_ps(), one = _mm256_set1_ps(1.0f);
    const __m256 small = _mm256_cmp_ps(v, _mm256_set1_ps(0x1p-126f), _CMP_LT_OQ);
    const __m256i bits = _mm256_castps_si256(_mm256_blendv_ps(v, _mm256_mul_ps(v, _mm256_set1_ps(0x1p24f)), small));
    const __m256i turns = _mm256_srai_epi32(_mm256_sub_epi32(bits, _mm256_set1_epi32(static_cast<int>(kRootOfHalf))), 23);
    const __m256 m = _mm256_castsi256_ps(_mm256_sub_epi32(bits, _mm256_slli_epi32(turns, 23)));
    const __m256 whole = _mm256_sub_ps(_mm256_cvtepi32_ps(turns), _mm256_and_ps(small, _mm256_set1_ps(24.0f)));
    const __m256 s = _mm256_div_ps(_mm256_sub_ps(m, one), _mm256_add_ps(m, one)), square = _mm256_mul_ps(s, s);
    __m256 sum = _mm256_set1_ps(kLog2[0]);
    for (unsigned n = 1; n < 5; n++)
        sum = _mm256_add_ps(_mm256_mul_ps(sum, square), _mm256_set1_ps(kLog2[n]));
    __m256 out = _mm256_add_ps(whole, _mm256_mul_ps(sum, s));
    out = _mm256_blendv_ps(out, _mm256_set1_ps(-kInfinite), _mm256_cmp_ps(v, zero, _CMP_EQ_OQ));
    out = _mm256_blendv_ps(out, v, _mm256_cmp_ps(v, _mm256_set1_ps(kInfinite), _CMP_EQ_OQ));
    return _mm256_or_ps(out, _mm256_cmp_ps(v, zero, _CMP_NGE_UQ));  // all ones is not a number either
}
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 exp2_eights(__m256 v) {
    const __m256 held = _mm256_max_ps(_mm256_set1_ps(kLeastExp2), _mm256_min_ps(_mm256_set1_ps(kMostExp2), v));  // not a number stays
    const __m256 whole = _mm256_floor_ps(_mm256_add_ps(held, _mm256_set1_ps(0.5f))), f = _mm256_sub_ps(held, whole);
    __m256 sum = _mm256_set1_ps(kExp2[0]);
    for (unsigned n = 1; n < 7; n++)
        sum = _mm256_add_ps(_mm256_mul_ps(sum, f), _mm256_set1_ps(kExp2[n]));
    sum = _mm256_add_ps(_mm256_mul_ps(sum, f), _mm256_set1_ps(1.0f));
    // In two steps, for what is smaller than a normal number
    const __m256i turns = _mm256_cvttps_epi32(whole), first = _mm256_srai_epi32(turns, 1), bias = _mm256_set1_epi32(127);
    const auto power = [&](__m256i n) VITAEMU_AVX2 { return _mm256_castsi256_ps(_mm256_slli_epi32(_mm256_add_epi32(n, bias), 23)); };
    return _mm256_mul_ps(_mm256_mul_ps(sum, power(first)), power(_mm256_sub_epi32(turns, first)));
}
#endif
}  // namespace lanes

}  // namespace vitaemu
