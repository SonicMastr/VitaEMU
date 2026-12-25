// Textures read for eight pixels at a time, by the same steps as one is and as Texture::registers
// takes, so that every bit of what comes out is the same.
#include <algorithm>
#include <bit>
#include <cstring>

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
        const __m256 turns = _mm256_floor_ps(_mm256_div_ps(_mm256_cvtepi32_ps(at), _mm256_set1_ps(static_cast<float>(turn))));
        at = _mm256_sub_epi32(at, _mm256_mullo_epi32(_mm256_cvttps_epi32(turns), _mm256_set1_epi32(static_cast<int>(turn))));
    }
    if (mode == Outside::Mirror)
        at = _mm256_blendv_epi8(at, _mm256_sub_epi32(_mm256_set1_epi32(static_cast<int>(turn) - 1), at), _mm256_cmpgt_epi32(at, last));
    return at;
}

VITAEMU_AVX2 VITAEMU_ALWAYS __m256 held(__m256 v) {
    const __m256 far_out = _mm256_set1_ps(1e6f), number = _mm256_cmp_ps(v, v, _CMP_ORD_Q);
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
    const __m256i wide = _mm256_set1_epi32(static_cast<int>(t.width)), one = _mm256_set1_epi32(1);
    __m256 x = held(_mm256_mul_ps(_mm256_loadu_ps(at_u), _mm256_set1_ps(static_cast<float>(t.width))));
    __m256 y = held(_mm256_mul_ps(_mm256_loadu_ps(at_v), _mm256_set1_ps(static_cast<float>(t.height))));
    Picks out;
    if (!smooth) {
        out.at[0] = _mm256_add_epi32(_mm256_mullo_epi32(inside(_mm256_cvttps_epi32(_mm256_floor_ps(y)), t.height, t.v), wide),
                                     inside(_mm256_cvttps_epi32(_mm256_floor_ps(x)), t.width, t.u));
        return out;
    }
    const __m256 half = _mm256_set1_ps(0.5f);
    x = _mm256_sub_ps(x, half);
    y = _mm256_sub_ps(y, half);
    const __m256 left = _mm256_floor_ps(x), top = _mm256_floor_ps(y);
    out.across = shares(_mm256_sub_ps(x, left));
    out.down = shares(_mm256_sub_ps(y, top));
    const __m256i x0 = _mm256_cvttps_epi32(left), y0 = _mm256_cvttps_epi32(top);
    const __m256i row0 = _mm256_mullo_epi32(inside(y0, t.height, t.v), wide), row1 = _mm256_mullo_epi32(inside(_mm256_add_epi32(y0, one), t.height, t.v), wide);
    const __m256i xa = inside(x0, t.width, t.u), xb = inside(_mm256_add_epi32(x0, one), t.width, t.u);
    out.at[0] = _mm256_add_epi32(row0, xa);
    out.at[1] = _mm256_add_epi32(row0, xb);
    out.at[2] = _mm256_add_epi32(row1, xa);
    out.at[3] = _mm256_add_epi32(row1, xb);
    return out;
}

// Between two times the same number of bytes: the sums as 16 bits, rounded
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i between(__m256i pairs, __m256i shares_of_them) {
    return _mm256_srli_epi16(_mm256_add_epi16(_mm256_maddubs_epi16(pairs, shares_of_them), _mm256_set1_epi16(32)), 6);
}

template <unsigned kChannel>
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 channel(__m256i pixels) {
    return _mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srli_epi32(pixels, 8 * kChannel), _mm256_set1_epi32(255)));
}

// Eight pixels beside each other on the screen mostly need no more than eight that lie together
// in the texture, and then one load and a turn are far quicker than eight loads.
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i gather(const std::vector<std::uint32_t>& pixels, __m256i at) {
    const auto first = static_cast<std::uint32_t>(
        std::min(_mm_cvtsi128_si32(_mm256_castsi256_si128(at)), _mm_extract_epi32(_mm256_extracti128_si256(at, 1), 3)));
    const __m256i from = _mm256_sub_epi32(at, _mm256_set1_epi32(static_cast<int>(first)));
    if (std::size_t{first} + 8 <= pixels.size() && _mm256_testz_si256(from, _mm256_set1_epi32(~7)))
        return _mm256_permutevar8x32_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(pixels.data() + first)), from);
    return _mm256_i32gather_epi32(reinterpret_cast<const int*>(pixels.data()), at, 4);
}

// The pixels of a texture of bytes, one or four mixed for each place
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i bytes_of(const Texture& t, const Picks& picks, bool smooth) {
    const __m256i a = gather(t.pixels, picks.at[0]);
    if (!smooth)
        return a;
    const __m256i b = gather(t.pixels, picks.at[1]), d = gather(t.pixels, picks.at[2]), e = gather(t.pixels, picks.at[3]);
    const __m256i across_low = _mm256_unpacklo_epi32(picks.across, picks.across), across_high = _mm256_unpackhi_epi32(picks.across, picks.across);
    const __m256i down_low = _mm256_unpacklo_epi32(picks.down, picks.down), down_high = _mm256_unpackhi_epi32(picks.down, picks.down);
    const __m256i upper_low = between(_mm256_unpacklo_epi8(a, b), across_low), upper_high = between(_mm256_unpackhi_epi8(a, b), across_high);
    const __m256i lower_low = between(_mm256_unpacklo_epi8(d, e), across_low), lower_high = between(_mm256_unpackhi_epi8(d, e), across_high);
    return _mm256_packus_epi16(between(_mm256_or_si256(upper_low, _mm256_slli_epi16(lower_low, 8)), down_low),
                               between(_mm256_or_si256(upper_high, _mm256_slli_epi16(lower_high, 8)), down_high));
}

VITAEMU_AVX2 VITAEMU_ALWAYS void channels_of(const Texture& t, __m256i pixels, __m256 (&out)[4]) {
    const __m256 most = _mm256_loadu_ps(std::array{t.most[0], t.most[1], t.most[2], t.most[3], 1.0f, 1.0f, 1.0f, 1.0f}.data());
    out[0] = _mm256_div_ps(channel<0>(pixels), _mm256_permutevar8x32_ps(most, _mm256_set1_epi32(0)));
    out[1] = _mm256_div_ps(channel<1>(pixels), _mm256_permutevar8x32_ps(most, _mm256_set1_epi32(1)));
    out[2] = _mm256_div_ps(channel<2>(pixels), _mm256_permutevar8x32_ps(most, _mm256_set1_epi32(2)));
    out[3] = _mm256_div_ps(channel<3>(pixels), _mm256_permutevar8x32_ps(most, _mm256_set1_epi32(3)));
}

VITAEMU_AVX2 void sample_floats(const Texture& t, const Picks& picks, float (*out)[8]) {
    for (unsigned c = 0; c < 4; c++) {
        __m256 value = _mm256_i32gather_ps(t.floats[0].data() + c, _mm256_slli_epi32(picks.at[0], 2), 4);
        if (t.kind == Texture::Kind::Whole && t.most[c] != 1.0f)
            value = _mm256_max_ps(_mm256_div_ps(value, _mm256_set1_ps(t.most[c])), _mm256_set1_ps(-1.0f));
        _mm256_storeu_ps(out[c], value);
    }
}

VITAEMU_AVX2 VITAEMU_ALWAYS void store(std::uint32_t* to, __m256i words) { _mm256_storeu_si256(reinterpret_cast<__m256i*>(to), words); }

VITAEMU_AVX2 VITAEMU_ALWAYS __m256i halves(__m256 low, __m256 high) {
    const __m128i a = _mm256_cvtps_ph(low, 0), b = _mm256_cvtps_ph(high, 0);
    return _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_unpacklo_epi16(a, b)), _mm_unpackhi_epi16(a, b), 1);
}

VITAEMU_AVX2 unsigned from_level_on(const float* levels, float from) {
    return static_cast<unsigned>(_mm256_movemask_ps(_mm256_cmp_ps(_mm256_loadu_ps(levels), _mm256_set1_ps(from), _CMP_GE_OQ)));
}
}  // namespace

bool Texture::eight_alike(const float* levels, bool& smooth) const {
    if (!eights() || least != 0.0f || !rim.empty())
        return false;
    const unsigned small = levels ? from_level_on(levels, shown_small()) : 0;
    smooth = (small ? smooth_small : smooth_large) && kind != Kind::Words;
    if ((small && small != 255) || (smooth && !floats.empty()))
        return false;
    // The first copy comes in a step of 1/64 above 0, or half way to it.
    return !small || smaller.empty() || !from_level_on(levels, mixes_levels() ? 1.0f / 64 : 0.5f);
}

VITAEMU_AVX2 void Texture::sample_eight(const float* at_u, const float* at_v, bool smooth, float (*out)[8]) const {
    const Picks picks = picks_of(*this, at_u, at_v, smooth);
    if (!floats.empty()) {
        sample_floats(*this, picks, out);
    } else {
        __m256 values[4];
        channels_of(*this, bytes_of(*this, picks, smooth), values);
        for (unsigned c = 0; c < 4; c++)
            _mm256_storeu_ps(out[c], values[c]);
    }
    _mm256_zeroupper();
}

VITAEMU_AVX2 void Texture::read_eight(As as, const Share& share, const float* at_u, const float* at_v, bool smooth, std::uint32_t (*out)[64], unsigned lane) const {
    const Picks picks = picks_of(*this, at_u, at_v, smooth);
    const __m256i bytes = bytes_of(*this, picks, smooth);
    __m256 of[4];
    if (as != As::Stored)
        channels_of(*this, bytes, of);
    if (as == As::Half) {
        for (unsigned c = 0; c < share.count; c += 2)
            store(out[c / 2] + lane, halves(of[share.of[c]], c + 1 < share.count ? of[share.of[c + 1]] : _mm256_setzero_ps()));
    } else if (as == As::Float) {
        for (unsigned c = 0; c < share.count; c++)
            store(out[c] + lane, _mm256_castps_si256(of[share.of[c]]));
    } else {
        store(out[0] + lane, bytes);
    }
    _mm256_zeroupper();
}
#else
bool Texture::eight_alike(const float*, bool&) const { return false; }
void Texture::sample_eight(const float*, const float*, bool, float (*)[8]) const {}
void Texture::read_eight(As, const Share&, const float*, const float*, bool, std::uint32_t (*)[64], unsigned) const {}
#endif

unsigned Texture::read(As as, const Share& share, const float* at_u, const float* at_v, const float* levels, std::uint32_t (*out)[64], unsigned count) const {
    const bool plain = floats.empty() && sides.empty() && (as != As::Stored || raw == Raw::Byte);
    const unsigned words = registers(as, share.count);
    for (unsigned n = 0; n < count; n += 8) {
        const float* const level = levels ? levels + n : nullptr;
        if (bool smooth; plain && n + 8 <= count && eight_alike(level, smooth)) {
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
