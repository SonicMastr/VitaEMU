// Textures read for eight pixels at a time, by the same steps as one is and as Texture::registers
// takes, so that every bit of what comes out is the same.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

#include "hw/gpu/lanes.h"
#include "hw/gpu/texture.h"

namespace vitaemu {

#if VITAEMU_EIGHTS
namespace {
// Where an address is in a texture of this size. The numbers are small enough for the quotient
// of two floats to be right.
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i inside(__m256i at, unsigned size, Texture::Outside mode) {
    using Outside = Texture::Outside;
    const __m256i last = _mm256_set1_epi32(static_cast<int>(size) - 1);
    if (mode == Outside::MirrorOnce)
        at = _mm256_xor_si256(at, _mm256_srai_epi32(at, 31));
    if (mode == Outside::Clamp || mode == Outside::MirrorOnce)
        return _mm256_min_epi32(_mm256_max_epi32(at, _mm256_setzero_si256()), last);
    const unsigned turn = mode == Outside::Mirror ? 2 * size : size;
    if (std::has_single_bit(turn)) {
        at = _mm256_and_si256(at, _mm256_set1_epi32(static_cast<int>(turn) - 1));
    } else {
        const __m256 turns =
            _mm256_floor_ps(_mm256_div_ps(_mm256_cvtepi32_ps(at), _mm256_set1_ps(static_cast<float>(turn))));
        at = _mm256_sub_epi32(
            at, _mm256_mullo_epi32(_mm256_cvttps_epi32(turns), _mm256_set1_epi32(static_cast<int>(turn))));
    }
    if (mode == Outside::Mirror) {
        at = _mm256_blendv_epi8(at, _mm256_sub_epi32(_mm256_set1_epi32(static_cast<int>(turn) - 1), at),
                                _mm256_cmpgt_epi32(at, last));
    }
    return at;
}

VITAEMU_AVX2 VITAEMU_ALWAYS __m256 held(__m256 v) {
    const __m256 far_out = _mm256_set1_ps(1e6f);
    const __m256 number = _mm256_cmp_ps(v, v, _CMP_ORD_Q);
    return _mm256_and_ps(_mm256_max_ps(_mm256_min_ps(v, far_out), _mm256_set1_ps(-1e6f)), number);
}

// The pixels that eight places need, by their numbers in the texture: one each, or four and how
// far each is from the first to the next, across and down, as pairs of what the first and the
// next one count, in bytes and of 64.
struct Picks {
    __m256i at[4];
    __m256i across, down;
};
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i shares(__m256 part) {
    const __m256i next = _mm256_cvttps_epi32(_mm256_mul_ps(part, _mm256_set1_ps(64.0f)));
    const __m256i pair = _mm256_or_si256(_mm256_sub_epi32(_mm256_set1_epi32(64), next), _mm256_slli_epi32(next, 8));
    return _mm256_or_si256(pair, _mm256_slli_epi32(pair, 16));
}
VITAEMU_AVX2 VITAEMU_ALWAYS Picks picks_of(const Texture& t, const float* at_u, const float* at_v, bool smooth) {
    const __m256i wide = _mm256_set1_epi32(static_cast<int>(t.width));
    const __m256i one = _mm256_set1_epi32(1);
    __m256 x = held(_mm256_mul_ps(_mm256_loadu_ps(at_u), _mm256_set1_ps(static_cast<float>(t.width))));
    __m256 y = held(_mm256_mul_ps(_mm256_loadu_ps(at_v), _mm256_set1_ps(static_cast<float>(t.height))));
    Picks out{};
    if (!smooth) {
        out.at[0] =
            _mm256_add_epi32(_mm256_mullo_epi32(inside(_mm256_cvttps_epi32(_mm256_floor_ps(y)), t.height, t.v), wide),
                             inside(_mm256_cvttps_epi32(_mm256_floor_ps(x)), t.width, t.u));
        return out;
    }
    const __m256 half = _mm256_set1_ps(0.5f);
    x = _mm256_sub_ps(x, half);
    y = _mm256_sub_ps(y, half);
    const __m256 left = _mm256_floor_ps(x);
    const __m256 top = _mm256_floor_ps(y);
    out.across = shares(_mm256_sub_ps(x, left));
    out.down = shares(_mm256_sub_ps(y, top));
    const __m256i x0 = _mm256_cvttps_epi32(left);
    const __m256i y0 = _mm256_cvttps_epi32(top);
    const __m256i row0 = _mm256_mullo_epi32(inside(y0, t.height, t.v), wide);
    const __m256i row1 = _mm256_mullo_epi32(inside(_mm256_add_epi32(y0, one), t.height, t.v), wide);
    const __m256i xa = inside(x0, t.width, t.u);
    const __m256i xb = inside(_mm256_add_epi32(x0, one), t.width, t.u);
    out.at[0] = _mm256_add_epi32(row0, xa);
    out.at[1] = _mm256_add_epi32(row0, xb);
    out.at[2] = _mm256_add_epi32(row1, xa);
    out.at[3] = _mm256_add_epi32(row1, xb);
    return out;
}

#ifndef __aarch64__
// Between two times the same number of bytes: the sums as 16 bits, rounded
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i between(__m256i pairs, __m256i shares_of_them) {
    return _mm256_srli_epi16(_mm256_add_epi16(_mm256_maddubs_epi16(pairs, shares_of_them), _mm256_set1_epi16(32)), 6);
}

// Eight times four pixels: a and b of the upper line, d and e of the lower one
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i mix(__m256i a, __m256i b, __m256i d, __m256i e, __m256i across, __m256i down) {
    const __m256i across_low = _mm256_unpacklo_epi32(across, across);
    const __m256i across_high = _mm256_unpackhi_epi32(across, across);
    const __m256i down_low = _mm256_unpacklo_epi32(down, down);
    const __m256i down_high = _mm256_unpackhi_epi32(down, down);
    const __m256i upper_low = between(_mm256_unpacklo_epi8(a, b), across_low);
    const __m256i upper_high = between(_mm256_unpackhi_epi8(a, b), across_high);
    const __m256i lower_low = between(_mm256_unpacklo_epi8(d, e), across_low);
    const __m256i lower_high = between(_mm256_unpackhi_epi8(d, e), across_high);
    return _mm256_packus_epi16(between(_mm256_or_si256(upper_low, _mm256_slli_epi16(lower_low, 8)), down_low),
                               between(_mm256_or_si256(upper_high, _mm256_slli_epi16(lower_high, 8)), down_high));
}
#endif

template <unsigned kChannel>
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 channel(__m256i pixels) {
    return _mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srli_epi32(pixels, 8 * kChannel), _mm256_set1_epi32(255)));
}

// The least of eight numbers that go up or down
VITAEMU_AVX2 VITAEMU_ALWAYS std::uint32_t first_of(__m256i at) {
    return static_cast<std::uint32_t>(
        std::min(_mm_cvtsi128_si32(_mm256_castsi256_si128(at)), _mm_extract_epi32(_mm256_extracti128_si256(at, 1), 3)));
}

// Eight pixels beside each other on the screen mostly need no more than eight that lie together
// in the texture, and then one load and a turn are far quicker than eight loads.
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i gather(const std::vector<std::uint32_t>& pixels, __m256i at) {
    const std::uint32_t first = first_of(at);
    const __m256i from = _mm256_sub_epi32(at, _mm256_set1_epi32(static_cast<int>(first)));
    if (std::size_t{first} + 8 <= pixels.size() && _mm256_testz_si256(from, _mm256_set1_epi32(~7))) {
#ifdef __aarch64__
        const uint8x16x2_t near = vld1q_u8_x2(reinterpret_cast<const std::uint8_t*>(pixels.data() + first));
        const auto turned = [&](__m128i by) {  // the four bytes of each number
            return simde__m128i_from_neon_u8(
                vqtbl2q_u8(near, vreinterpretq_u8_u32(vmlaq_n_u32(vdupq_n_u32(0x0302'0100),
                                                                  simde__m128i_to_neon_u32(by), 0x0404'0404))));
        };
        return _mm256_set_m128i(turned(_mm256_extracti128_si256(from, 1)), turned(_mm256_castsi256_si128(from)));
#else
        return _mm256_permutevar8x32_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(pixels.data() + first)),
                                           from);
#endif
    }
    return _mm256_i32gather_epi32(reinterpret_cast<const int*>(pixels.data()), at, 4);
}

#ifdef __aarch64__
// Between the bytes of four pixels and four others, rounded
VITAEMU_ALWAYS uint8x16_t between(uint8x16_t a, uint8x16_t b, uint8x16_t shares_of_them) {
    const uint8x16_t of_a = vtrn1q_u8(shares_of_them, shares_of_them);
    const uint8x16_t of_b = vtrn2q_u8(shares_of_them, shares_of_them);
    const uint16x8_t low = vmlal_u8(vmull_u8(vget_low_u8(a), vget_low_u8(of_a)), vget_low_u8(b), vget_low_u8(of_b));
    return vrshrn_high_n_u16(vrshrn_n_u16(low, 6), vmlal_high_u8(vmull_high_u8(a, of_a), b, of_b), 6);
}
#endif

// The pixels of a texture of bytes, one or four mixed for each place
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i bytes_of(const Texture& t, const Picks& picks, bool smooth) {
    const __m256i a = gather(t.pixels, picks.at[0]);
    if (!smooth)
        return a;
    const __m256i b = gather(t.pixels, picks.at[1]);
    const __m256i d = gather(t.pixels, picks.at[2]);
    const __m256i e = gather(t.pixels, picks.at[3]);
#ifdef __aarch64__
    const auto half = [&](auto part) {
        const auto of = [&](__m256i v) { return simde__m128i_to_neon_u8(part(v)); };
        const uint8x16_t across = of(picks.across);
        return simde__m128i_from_neon_u8(
            between(between(of(a), of(b), across), between(of(d), of(e), across), of(picks.down)));
    };
    return _mm256_set_m128i(half([](__m256i v) { return _mm256_extracti128_si256(v, 1); }),
                            half([](__m256i v) { return _mm256_castsi256_si128(v); }));
#else
    return mix(a, b, d, e, picks.across, picks.down);
#endif
}

struct Channels {
    __m256 at[4];  // of eight pixels each
};

VITAEMU_AVX2 VITAEMU_ALWAYS Channels channels_of(const Texture& t, __m256i pixels) {
    const __m256 most =
        _mm256_loadu_ps((std::array{t.most[0], t.most[1], t.most[2], t.most[3], 1.0f, 1.0f, 1.0f, 1.0f}.data()));
    return {{_mm256_div_ps(channel<0>(pixels), _mm256_permutevar8x32_ps(most, _mm256_set1_epi32(0))),
             _mm256_div_ps(channel<1>(pixels), _mm256_permutevar8x32_ps(most, _mm256_set1_epi32(1))),
             _mm256_div_ps(channel<2>(pixels), _mm256_permutevar8x32_ps(most, _mm256_set1_epi32(2))),
             _mm256_div_ps(channel<3>(pixels), _mm256_permutevar8x32_ps(most, _mm256_set1_epi32(3)))}};
}

VITAEMU_AVX2 VITAEMU_ALWAYS __m256 size_of(__m256 v) { return _mm256_andnot_ps(_mm256_set1_ps(-0.0f), v); }

// The four channels of the pixels at two places, both mixed with those at two others: 16-bit floats, by the same steps
// as one pair of them takes in texture.cpp. How many of 64 parts are of the others is a float for each value.
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 between_halves(__m256 a, __m256 b, __m256 steps) {
    const __m256 infinite = _mm256_set1_ps(std::numeric_limits<float>::infinity());
    const __m256 rest = _mm256_sub_ps(_mm256_set1_ps(64.0f), steps);
    const __m256 size_a = size_of(a);
    const __m256 size_b = size_of(b);
    const auto mixed = [&](__m256 first, __m256 second) VITAEMU_AVX2 {
        return _mm256_add_ps(_mm256_mul_ps(first, rest), _mm256_mul_ps(second, steps));
    };
    // In units of the last bit of the larger one
    const __m256 power = _mm256_and_ps(_mm256_max_ps(size_b, size_a), infinite);
    const __m256 unit = _mm256_max_ps(_mm256_set1_ps(0x1p-24f), _mm256_mul_ps(power, _mm256_set1_ps(0x1p-10f)));
    const auto units = [&](__m256 v) VITAEMU_AVX2 {
        return _mm256_round_ps(_mm256_div_ps(v, unit), _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    };
    const __m256i sum = _mm256_castps_si256(mixed(units(a), units(b)));
    const __m256i rounded =
        _mm256_and_si256(_mm256_add_epi32(sum, _mm256_set1_epi32(0x1000)), _mm256_set1_epi32(~0x1FFF));
    const __m256 whole = _mm256_mul_ps(_mm256_castsi256_ps(rounded), _mm256_mul_ps(unit, _mm256_set1_ps(1.0f / 64.0f)));
    // Below the least one with all its bits they are multiples of the least there is.
    const __m256 half = _mm256_or_ps(_mm256_set1_ps(0.5f), _mm256_and_ps(whole, _mm256_set1_ps(-0.0f)));
    const __m256 multiple = _mm256_round_ps(_mm256_add_ps(_mm256_mul_ps(whole, _mm256_set1_ps(0x1p24f)), half),
                                            _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    const __m256 small = _mm256_cmp_ps(size_of(whole), _mm256_set1_ps(0x1p-14f), _CMP_LT_OQ);
    const __m256 number = _mm256_blendv_ps(whole, _mm256_mul_ps(multiple, _mm256_set1_ps(0x1p-24f)), small);
    // What is infinite or no number
    const __m256 other = mixed(a, b);
    const __m256 none = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFF'E000));
    const __m256 of_infinite = _mm256_blendv_ps(other, none, _mm256_cmp_ps(other, other, _CMP_UNORD_Q));
    const __m256 finite =
        _mm256_and_ps(_mm256_cmp_ps(size_a, infinite, _CMP_LT_OQ), _mm256_cmp_ps(size_b, infinite, _CMP_LT_OQ));
    return _mm256_blendv_ps(_mm256_blendv_ps(of_infinite, number, finite), a,
                            _mm256_cmp_ps(steps, _mm256_setzero_ps(), _CMP_EQ_OQ));
}

// Eight places of a texture of 16-bit floats, the four nearest pixels of each mixed
VITAEMU_AVX2 void mix_halves(const Texture& t, const Picks& picks, float (*out)[8]) {
    alignas(32) std::uint32_t at[4][8];
    alignas(32) float across[8];
    alignas(32) float down[8];
    for (unsigned k = 0; k < 4; k++)
        _mm256_store_si256(reinterpret_cast<__m256i*>(at[k]), picks.at[k]);
    const auto of_second = [](__m256i pairs) VITAEMU_AVX2 {
        return _mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srli_epi32(pairs, 8), _mm256_set1_epi32(255)));
    };
    _mm256_store_ps(across, of_second(picks.across));
    _mm256_store_ps(down, of_second(picks.down));
    __m256 values[4];  // of the places n and n + 4
    for (unsigned n = 0; n < 4; n++) {
        const auto pixels = [&](const std::uint32_t* from) VITAEMU_AVX2 {
            return _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(t.floats[from[n]].data())),
                                        _mm_loadu_ps(t.floats[from[n + 4]].data()), 1);
        };
        const auto steps = [&](const float* from) VITAEMU_AVX2 {
            return _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_set1_ps(from[n])), _mm_set1_ps(from[n + 4]), 1);
        };
        const __m256 beside = steps(across);
        values[n] = between_halves(between_halves(pixels(at[0]), pixels(at[1]), beside),
                                   between_halves(pixels(at[2]), pixels(at[3]), beside), steps(down));
    }
    constexpr int kFirstHalves = _MM_SHUFFLE(1, 0, 1, 0);
    constexpr int kSecondHalves = _MM_SHUFFLE(3, 2, 3, 2);
    const __m256 low_a = _mm256_unpacklo_ps(values[0], values[1]);
    const __m256 low_b = _mm256_unpacklo_ps(values[2], values[3]);
    const __m256 high_a = _mm256_unpackhi_ps(values[0], values[1]);
    const __m256 high_b = _mm256_unpackhi_ps(values[2], values[3]);
    _mm256_storeu_ps(out[0], _mm256_shuffle_ps(low_a, low_b, kFirstHalves));
    _mm256_storeu_ps(out[1], _mm256_shuffle_ps(low_a, low_b, kSecondHalves));
    _mm256_storeu_ps(out[2], _mm256_shuffle_ps(high_a, high_b, kFirstHalves));
    _mm256_storeu_ps(out[3], _mm256_shuffle_ps(high_a, high_b, kSecondHalves));
}

// The next three: what Texture::level_between does (texture.cpp), eight times
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 cut(__m256 value, __m256 larger, int bits) {
    const auto exponent = [](__m256 v) VITAEMU_AVX2 {
        return _mm256_and_si256(_mm256_srli_epi32(_mm256_castps_si256(v), 23), _mm256_set1_epi32(255));
    };
    const __m256i lower = _mm256_sub_epi32(exponent(larger), exponent(value));
    const __m256i counts = _mm256_cmpeq_epi32(_mm256_min_epu32(lower, _mm256_set1_epi32(bits)), lower);
    const __m256i kept = _mm256_sllv_epi32(counts, _mm256_add_epi32(lower, _mm256_set1_epi32(23 - bits)));
    return _mm256_and_ps(value, _mm256_castsi256_ps(kept));
}
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 way(__m256 from, __m256 to) {
    from = cut(from, from, 13);
    to = cut(to, to, 13);
    return _mm256_blendv_ps(_mm256_sub_ps(cut(to, from, 14), from), _mm256_sub_ps(to, cut(from, to, 14)),
                            _mm256_cmp_ps(size_of(to), size_of(from), _CMP_GE_OQ));
}
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 length(__m256 across, __m256 down) {
    const __m256 a = size_of(across);
    const __m256 b = size_of(down);
    const __m256 longer = _mm256_max_ps(b, a);
    return _mm256_add_ps(longer, cut(_mm256_mul_ps(_mm256_min_ps(b, a), _mm256_set1_ps(0.5f)), longer, 10));
}

VITAEMU_AVX2 void sample_floats(const Texture& t, const Picks& picks, float (*out)[8]) {
    for (unsigned c = 0; c < 4; c++) {
        __m256 value = _mm256_i32gather_ps(t.floats[0].data() + c, _mm256_slli_epi32(picks.at[0], 2), 4);
        if (t.kind == Texture::Kind::Whole && t.most[c] != 1.0f)
            value = _mm256_max_ps(_mm256_div_ps(value, _mm256_set1_ps(t.most[c])), _mm256_set1_ps(-1.0f));
        _mm256_storeu_ps(out[c], value);
    }
}

VITAEMU_AVX2 VITAEMU_ALWAYS void store(std::uint32_t* to, __m256i words) {
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(to), words);
}

VITAEMU_AVX2 VITAEMU_ALWAYS __m256i halves(__m256 low, __m256 high) {
    const __m128i a = _mm256_cvtps_ph(low, 0);
    const __m128i b = _mm256_cvtps_ph(high, 0);
    return _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_unpacklo_epi16(a, b)), _mm_unpackhi_epi16(a, b), 1);
}

VITAEMU_AVX2 unsigned from_level_on(const float* levels, float from) {
    return static_cast<unsigned>(
        _mm256_movemask_ps(_mm256_cmp_ps(_mm256_loadu_ps(levels), _mm256_set1_ps(from), _CMP_GE_OQ)));
}

#ifndef __aarch64__
#define VITAEMU_NEAR_TEXTURES 1
// The same for most textures, bytes that end or begin again at the edges: what the texture alone decides is found once
// for all places, and two pixels beside each other are looked for together.
class Near {
public:
    Near(const Texture& t, Texture::As as, const Texture::Share& share)
        : pixels_(&t.pixels),
          wide_(static_cast<float>(t.width)),
          high_(static_cast<float>(t.height)),
          width_(static_cast<std::int32_t>(t.width)),
          as_(as),
          count_(share.count) {
        good_ = as != Texture::As::Float && turns(t.width, t.u, across_) && turns(t.height, t.v, down_);
        for (unsigned c = 0; c < count_ && as == Texture::As::Half; c++) {
            const float most = t.most[share.of[c]];
            shift_[c] = 8 * share.of[c];
            part_[c] = 1.0f / most;
            // For all these a byte times the part is the same 16-bit float as the byte divided by the whole.
            good_ &= most >= 1.0f && most < 1024.0f && most == std::floor(most);
        }
    }
    explicit operator bool() const { return good_; }
    // false: nothing is done, for one of them is at an edge of the texture
    VITAEMU_AVX2 bool read(const float* at_u, const float* at_v, bool smooth, std::uint32_t (*out)[64],
                           unsigned lane) const {
        const __m256 x = place(at_u, wide_);
        const __m256 y = place(at_v, high_);
        __m256i bytes = _mm256_setzero_si256();
        if (!smooth) {
            bytes = gather(*pixels_, _mm256_add_epi32(line(floor(y)), inside(floor(x), across_)));
        } else if (!mixed(x, y, bytes)) {
            _mm256_zeroupper();
            return false;
        }
        if (as_ == Texture::As::Stored) {
            store(out[0] + lane, bytes);
        } else {
            for (unsigned c = 0; c < count_; c += 2) {
                store(out[c / 2] + lane,
                      halves(channel(bytes, c), c + 1 < count_ ? channel(bytes, c + 1) : _mm256_setzero_ps()));
            }
        }
        _mm256_zeroupper();
        return true;
    }

private:
    struct Turn {
        std::int32_t mask, last;
    };
    static bool turns(unsigned size, Texture::Outside mode, Turn& turn) {
        const auto last = static_cast<std::int32_t>(size) - 1;
        turn = {mode == Texture::Outside::Clamp ? -1 : last, last};
        return mode == Texture::Outside::Clamp || (mode == Texture::Outside::Repeat && std::has_single_bit(size));
    }
    VITAEMU_AVX2 VITAEMU_ALWAYS static __m256i inside(__m256i at, const Turn& turn) {
        const __m256i turned = _mm256_and_si256(at, _mm256_set1_epi32(turn.mask));
        return _mm256_min_epi32(_mm256_max_epi32(turned, _mm256_setzero_si256()), _mm256_set1_epi32(turn.last));
    }
    VITAEMU_AVX2 VITAEMU_ALWAYS static __m256 place(const float* at, float size) {
        return held(_mm256_mul_ps(_mm256_loadu_ps(at), _mm256_set1_ps(size)));
    }
    VITAEMU_AVX2 VITAEMU_ALWAYS static __m256i floor(__m256 v) { return _mm256_cvttps_epi32(_mm256_floor_ps(v)); }
    VITAEMU_AVX2 VITAEMU_ALWAYS __m256i line(__m256i y) const {
        return _mm256_mullo_epi32(inside(y, down_), _mm256_set1_epi32(width_));
    }
    VITAEMU_AVX2 VITAEMU_ALWAYS __m256 channel(__m256i bytes, unsigned c) const {
        const __m256i one = _mm256_srl_epi32(bytes, _mm_cvtsi32_si128(static_cast<int>(shift_[c])));
        return _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_and_si256(one, _mm256_set1_epi32(255))),
                             _mm256_set1_ps(part_[c]));
    }
    // The pixels at eight places, and those beside them
    struct Pairs {
        __m256i left, right;
    };
    VITAEMU_AVX2 VITAEMU_ALWAYS Pairs pairs(__m256i at) const {
        const std::uint32_t first = first_of(at);
        const __m256i from = _mm256_sub_epi32(at, _mm256_set1_epi32(static_cast<int>(first)));
        const std::uint32_t* const pixels = pixels_->data();
        if (std::size_t{first} + 9 <= pixels_->size() && _mm256_testz_si256(from, _mm256_set1_epi32(~7))) {
            const auto eight = [&](const std::uint32_t* of) VITAEMU_AVX2 {
                return _mm256_permutevar8x32_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(of)), from);
            };
            return {eight(pixels + first), eight(pixels + first + 1)};
        }
        return {_mm256_i32gather_epi32(reinterpret_cast<const int*>(pixels), at, 4),
                _mm256_i32gather_epi32(reinterpret_cast<const int*>(pixels + 1), at, 4)};
    }
    // The four pixels around each place mixed. false: for one place two of them are not beside each other.
    VITAEMU_AVX2 VITAEMU_ALWAYS bool mixed(__m256 x, __m256 y, __m256i& bytes) const {
        const __m256i one = _mm256_set1_epi32(1);
        const __m256 half = _mm256_set1_ps(0.5f);
        x = _mm256_sub_ps(x, half);
        y = _mm256_sub_ps(y, half);
        const __m256 left = _mm256_floor_ps(x);
        const __m256 top = _mm256_floor_ps(y);
        const __m256i x0 = _mm256_cvttps_epi32(left);
        const __m256i y0 = _mm256_cvttps_epi32(top);
        const __m256i first = inside(x0, across_);
        const __m256i beside =
            _mm256_cmpeq_epi32(inside(_mm256_add_epi32(x0, one), across_), _mm256_add_epi32(first, one));
        if (_mm256_movemask_epi8(beside) != -1)
            return false;
        const Pairs upper = pairs(_mm256_add_epi32(line(y0), first));
        const Pairs lower = pairs(_mm256_add_epi32(line(_mm256_add_epi32(y0, one)), first));
        bytes = mix(upper.left, upper.right, lower.left, lower.right, shares(_mm256_sub_ps(x, left)),
                    shares(_mm256_sub_ps(y, top)));
        return true;
    }

    const std::vector<std::uint32_t>* pixels_;
    float wide_, high_;
    std::int32_t width_;
    Turn across_{}, down_{};
    Texture::As as_;
    unsigned count_;
    bool good_;
    std::array<unsigned, 4> shift_{};  // of the channels that are asked for
    std::array<float, 4> part_{};
};
#elif defined(__ARM_FEATURE_FP16_VECTOR_ARITHMETIC)
#define VITAEMU_NEAR_TEXTURES 1
// The same for most textures, bytes that end or begin again at the edges, with what only ARM64 has. The general way
// took a fifth of the drawing threads' time.
class Near {
public:
    Near(const Texture& t, Texture::As as, const Texture::Share& share)
        : pixels_(t.pixels.data()),
          wide_(static_cast<float>(t.width)),
          high_(static_cast<float>(t.height)),
          width_(t.width),
          as_(as),
          words_(as == Texture::As::Float ? share.count : (share.count + 1u) / 2) {
        good_ = turns(t.width, t.u, across_) && turns(t.height, t.v, down_);
        for (unsigned c = 0; c < words_ && as == Texture::As::Float; c++) {
            for (unsigned n = 0; n < 16; n++)  // a byte of four pixels each, as whole numbers
                bytes_[c][n] = n % 4 ? 255 : static_cast<std::uint8_t>(share.of[c] + n);
            whole_[c] = t.most[share.of[c]];
        }
        // Which bytes of eight pixels a register has, two for each, and what stands for 1
        for (unsigned w = 0; w < words_ && as == Texture::As::Half; w++) {
            for (unsigned n = 0; n < 16; n++) {
                const unsigned c = 2 * w + n % 2;
                bytes_[w][n] = c < share.count ? static_cast<std::uint8_t>(share.of[c] + n / 2 * 4) : 255;
                const float most = c < share.count ? t.most[share.of[c]] : 1.0f;
                good_ &= most >= 1.0f && most <= 1024.0f &&
                         most == std::floor(most);  // then the quotient is not rounded twice
                if (n < 8)
                    most_[w][n] = static_cast<float16_t>(most);
            }
        }
    }
    explicit operator bool() const { return good_; }
    // false: nothing is done, for one of them is at an edge of the texture
    VITAEMU_ALWAYS bool read(const float* at_u, const float* at_v, bool smooth, std::uint32_t (*out)[64],
                             unsigned lane) const {
        uint8x16x2_t eight;
        if (smooth) {
            const Places low(*this, at_u, at_v);
            const Places high(*this, at_u + 4, at_v + 4);
            if (vminvq_u32(vandq_u32(low.beside, high.beside)) == 0)
                return false;
            eight = {mixed(low), mixed(high)};
        } else {
            eight = {nearest(at_u, at_v), nearest(at_u + 4, at_v + 4)};
        }
        if (as_ == Texture::As::Stored) {
            vst1q_u8_x2(reinterpret_cast<std::uint8_t*>(out[0] + lane), eight);
            return true;
        }
        if (as_ == Texture::As::Float) {
            for (unsigned c = 0; c < words_; c++) {
                const uint8x16_t bytes = vld1q_u8(bytes_[c]);
                const float32x4_t whole = vdupq_n_f32(whole_[c]);
                const auto four = [&](uint8x16_t pixels) {
                    return vdivq_f32(vcvtq_f32_u32(vreinterpretq_u32_u8(vqtbl1q_u8(pixels, bytes))), whole);
                };
                const float32x4x2_t values{four(eight.val[0]), four(eight.val[1])};
                vst1q_f32_x2(reinterpret_cast<float*>(out[c] + lane), values);
            }
            return true;
        }
        for (unsigned w = 0; w < words_; w++) {
            const uint8x16_t bytes = vqtbl2q_u8(eight, vld1q_u8(bytes_[w]));
            const float16x8_t most = vld1q_f16(most_[w]);
            const float16x8x2_t halves{vdivq_f16(vcvtq_f16_u16(vmovl_u8(vget_low_u8(bytes))), most),
                                       vdivq_f16(vcvtq_f16_u16(vmovl_high_u8(bytes)), most)};
            vst1q_f16_x2(reinterpret_cast<float16_t*>(out[w] + lane), halves);
        }
        return true;
    }

private:
    struct Turn {
        std::int32_t mask, last;
    };
    static bool turns(unsigned size, Texture::Outside mode, Turn& turn) {
        turn = {mode == Texture::Outside::Clamp ? -1 : static_cast<std::int32_t>(size) - 1,
                static_cast<std::int32_t>(size) - 1};
        return mode == Texture::Outside::Clamp || (mode == Texture::Outside::Repeat && std::has_single_bit(size));
    }
    VITAEMU_ALWAYS static int32x4_t inside(int32x4_t at, const Turn& turn) {
        return vminq_s32(vmaxq_s32(vandq_s32(at, vdupq_n_s32(turn.mask)), vdupq_n_s32(0)), vdupq_n_s32(turn.last));
    }
    VITAEMU_ALWAYS static float32x4_t place(const float* at, float size) {
        const float32x4_t v = vmulq_n_f32(vld1q_f32(at), size);
        const float32x4_t held = vmaxq_f32(vminq_f32(v, vdupq_n_f32(1e6f)), vdupq_n_f32(-1e6f));
        return vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(held), vceqq_f32(v, v)));
    }
    // Four places: the first of the pixels to be mixed in the upper and the lower line, whether the second one
    // is beside it, and how many of 64 parts are of the second one and of the lower line, for each byte
    struct Places {
        VITAEMU_ALWAYS Places(const Near& t, const float* at_u, const float* at_v) {
            const float32x4_t half = vdupq_n_f32(0.5f);
            const float32x4_t x = vsubq_f32(place(at_u, t.wide_), half);
            const float32x4_t y = vsubq_f32(place(at_v, t.high_), half);
            const float32x4_t left = vrndmq_f32(x);
            const float32x4_t top = vrndmq_f32(y);
            const int32x4_t one = vdupq_n_s32(1);
            const int32x4_t x0 = vcvtq_s32_f32(left);
            const int32x4_t y0 = vcvtq_s32_f32(top);
            const int32x4_t first = inside(x0, t.across_);
            beside = vceqq_s32(inside(vaddq_s32(x0, one), t.across_), vaddq_s32(first, one));
            upper = vmlaq_n_u32(vreinterpretq_u32_s32(first), vreinterpretq_u32_s32(inside(y0, t.down_)), t.width_);
            lower = vmlaq_n_u32(vreinterpretq_u32_s32(first),
                                vreinterpretq_u32_s32(inside(vaddq_s32(y0, one), t.down_)), t.width_);
            across = parts(vsubq_f32(x, left));
            down = parts(vsubq_f32(y, top));
        }
        VITAEMU_ALWAYS static uint8x16_t parts(float32x4_t of) {
            return vreinterpretq_u8_u32(vmulq_n_u32(vreinterpretq_u32_s32(vcvtq_n_s32_f32(of, 6)), 0x0101'0101));
        }
        uint32x4_t upper, lower, beside;
        uint8x16_t across, down;
    };
    VITAEMU_ALWAYS static uint8x16_t mix(uint8x16_t a, uint8x16_t b, uint8x16_t of_a, uint8x16_t of_b) {
        const uint16x8_t low = vmlal_u8(vmull_u8(vget_low_u8(a), vget_low_u8(of_a)), vget_low_u8(b), vget_low_u8(of_b));
        return vrshrn_high_n_u16(vrshrn_n_u16(low, 6), vmlal_high_u8(vmull_high_u8(a, of_a), b, of_b), 6);
    }
    VITAEMU_ALWAYS uint8x16_t line(uint32x4_t at, uint8x16_t across) const {
        const auto two = [&](std::uint64_t both) {  // the pixels at two places, and those beside them
            const uint32x2_t one = vld1_u32(pixels_ + static_cast<std::uint32_t>(both));
            const uint32x2_t other = vld1_u32(pixels_ + (both >> 32));
            return vcombine_u32(one, other);
        };
        const uint64x2_t places = vreinterpretq_u64_u32(at);
        const uint32x4_t a = two(vgetq_lane_u64(places, 0));
        const uint32x4_t b = two(vgetq_lane_u64(places, 1));
        return mix(vreinterpretq_u8_u32(vuzp1q_u32(a, b)), vreinterpretq_u8_u32(vuzp2q_u32(a, b)),
                   vsubq_u8(vdupq_n_u8(64), across), across);
    }
    VITAEMU_ALWAYS uint8x16_t mixed(const Places& at) const {
        return mix(line(at.upper, at.across), line(at.lower, at.across), vsubq_u8(vdupq_n_u8(64), at.down), at.down);
    }
    VITAEMU_ALWAYS uint8x16_t nearest(const float* at_u, const float* at_v) const {
        const int32x4_t x = inside(vcvtmq_s32_f32(place(at_u, wide_)), across_);
        const int32x4_t y = inside(vcvtmq_s32_f32(place(at_v, high_)), down_);
        const uint64x2_t at =
            vreinterpretq_u64_u32(vmlaq_n_u32(vreinterpretq_u32_s32(x), vreinterpretq_u32_s32(y), width_));
        const std::uint64_t low = vgetq_lane_u64(at, 0);
        const std::uint64_t high = vgetq_lane_u64(at, 1);
        uint32x4_t out = vld1q_dup_u32(pixels_ + static_cast<std::uint32_t>(low));
        out = vld1q_lane_u32(pixels_ + (low >> 32), out, 1);
        out = vld1q_lane_u32(pixels_ + static_cast<std::uint32_t>(high), out, 2);
        return vreinterpretq_u8_u32(vld1q_lane_u32(pixels_ + (high >> 32), out, 3));
    }

    const std::uint32_t* pixels_;
    float wide_, high_;
    std::uint32_t width_;
    Turn across_{}, down_{};
    Texture::As as_;
    unsigned words_;
    bool good_;
    alignas(16) std::uint8_t bytes_[4][16];
    alignas(16) float16_t most_[2][8];
    float whole_[4];
};
#endif
}  // namespace

bool Texture::eight_alike(const float* levels, bool& smooth) const {
    if (!eights() || least != 0.0f || !rim.empty())
        return false;
    const unsigned small = levels ? from_level_on(levels, shown_small()) : 0;
    smooth = (small ? smooth_small : smooth_large) && kind != Kind::Words;
    if ((small && small != 255) || (smooth && !floats.empty() && kind != Kind::Halves))
        return false;
    // The first copy comes in a step of 1/64 above 0, or half way to it.
    return !small || smaller.empty() || !from_level_on(levels, mixes_levels() ? 1.0f / 64 : 0.5f);
}

VITAEMU_AVX2 bool Texture::levels_of_piece(const float* at_u, const float* at_v, float* levels) const {
    if (!eights())
        return false;
    const __m256 wide = _mm256_set1_ps(static_cast<float>(width));
    const __m256 high = _mm256_set1_ps(static_cast<float>(height));
    const __m256 upper_u = _mm256_loadu_ps(at_u);
    const __m256 upper_v = _mm256_loadu_ps(at_v);
    // The first pixel of each square, that beside it and that below it, twice each
    const __m256 from_u = _mm256_moveldup_ps(upper_u);
    const __m256 from_v = _mm256_moveldup_ps(upper_v);
    const auto length_to = [&](__m256 to_u, __m256 to_v) VITAEMU_AVX2 {
        return length(_mm256_mul_ps(way(from_u, to_u), wide), _mm256_mul_ps(way(from_v, to_v), high));
    };
    const __m256 across = length_to(_mm256_movehdup_ps(upper_u), _mm256_movehdup_ps(upper_v));
    const __m256 down = length_to(_mm256_moveldup_ps(_mm256_loadu_ps(at_u + kBelow)),
                                  _mm256_moveldup_ps(_mm256_loadu_ps(at_v + kBelow)));
    const __m256 longest = _mm256_max_ps(down, across);
    const __m256i logarithm =
        _mm256_srai_epi32(_mm256_sub_epi32(_mm256_castps_si256(longest), _mm256_set1_epi32(0x3F80'0000)), 17);
    const __m256 some = _mm256_cmp_ps(longest, _mm256_setzero_ps(), _CMP_GT_OQ);
    const __m256i steps = _mm256_blendv_epi8(_mm256_set1_epi32(-127 * 64), logarithm, _mm256_castps_si256(some));
    const __m256 of_squares =
        _mm256_add_ps(_mm256_mul_ps(_mm256_cvtepi32_ps(steps), _mm256_set1_ps(1.0f / 64.0f)), _mm256_set1_ps(bias));
    _mm256_storeu_ps(levels, of_squares);
    _mm256_storeu_ps(levels + kBelow, of_squares);
    _mm256_zeroupper();
    return true;
}

VITAEMU_AVX2 void Texture::sample_eight(const float* at_u, const float* at_v, bool smooth, float (*out)[8]) const {
    const Picks picks = picks_of(*this, at_u, at_v, smooth);
    if (!floats.empty() && smooth) {
        mix_halves(*this, picks, out);
    } else if (!floats.empty()) {
        sample_floats(*this, picks, out);
    } else {
        const Channels values = channels_of(*this, bytes_of(*this, picks, smooth));
        for (unsigned c = 0; c < 4; c++)
            _mm256_storeu_ps(out[c], values.at[c]);
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void Texture::read_eight(As as, const Share& share, const float* at_u, const float* at_v, bool smooth,
                                      std::uint32_t (*out)[64], unsigned lane) const {
    const Picks picks = picks_of(*this, at_u, at_v, smooth);
    const __m256i bytes = bytes_of(*this, picks, smooth);
    if (as == As::Stored) {
        store(out[0] + lane, bytes);
        _mm256_zeroupper();
        return;
    }
    const Channels channels = channels_of(*this, bytes);
    if (as == As::Half) {
        for (unsigned c = 0; c < share.count; c += 2) {
            store(out[c / 2] + lane, halves(channels.at[share.of[c]],
                                            c + 1 < share.count ? channels.at[share.of[c + 1]] : _mm256_setzero_ps()));
        }
    } else {
        for (unsigned c = 0; c < share.count; c++)
            store(out[c] + lane, _mm256_castps_si256(channels.at[share.of[c]]));
    }
    _mm256_zeroupper();
}
#else
bool Texture::eight_alike(const float*, bool&) const { return false; }
bool Texture::levels_of_piece(const float*, const float*, float*) const { return false; }
void Texture::sample_eight(const float*, const float*, bool, float (*)[8]) const {}
void Texture::read_eight(As, const Share&, const float*, const float*, bool, std::uint32_t (*)[64], unsigned) const {}
#endif

unsigned Texture::read(As as, const Share& share, const float* at_u, const float* at_v, const float* levels,
                       std::uint32_t (*out)[64], unsigned count) const {
    const bool plain = floats.empty() && sides.empty() && (as != As::Stored || raw == Raw::Byte);
    const unsigned words = registers(as, share.count);
#ifdef VITAEMU_NEAR_TEXTURES
    const Near near(*this, as, share);
#endif
    for (unsigned n = 0; n < count; n += 8) {
        const float* const level = levels ? levels + n : nullptr;
        if (bool smooth; plain && n + 8 <= count && eight_alike(level, smooth)) {
#ifdef VITAEMU_NEAR_TEXTURES
            if (near && near.read(at_u + n, at_v + n, smooth, out, n))
                continue;
#endif
            read_eight(as, share, at_u + n, at_v + n, smooth, out, n);
            continue;
        }
        const unsigned lanes = plain ? std::min(8u, count - n) : count;  // all the rest at once
        float between[4][64];
        std::uint32_t given[4][64];
        sample(at_u + n, at_v + n, level, between, lanes);
        registers(as, share, between, given, lanes);
        for (unsigned w = 0; w < words; w++)
            std::memcpy(out[w] + n, given[w], lanes * sizeof given[w][0]);
        if (!plain)
            break;
    }
    return words;
}

}  // namespace vitaemu
