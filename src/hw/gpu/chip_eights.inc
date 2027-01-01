// Included by chip_floats.h, and by eight_recorder.cpp, where the same names note down what is to be
// done instead of doing it. So whatever is here may not decide by the numbers, but with `rarely`.
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i all(std::int32_t v) { return _mm256_set1_epi32(v); }
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i pick(__m256i a, __m256i b, __m256i which) {
    return _mm256_blendv_epi8(a, b, which);
}
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 settled(__m256 v) {
    return _mm256_blendv_ps(v, _mm256_castsi256_ps(all(0x7FFF'FFFF)), _mm256_cmp_ps(v, v, _CMP_UNORD_Q));
}

struct Parts {
    __m256i bits, exponent, mantissa;  // the mantissa with its first bit
};
VITAEMU_AVX2 VITAEMU_ALWAYS Parts parts_of(__m256 v) {
    const __m256i bits = _mm256_castps_si256(v);
    return {bits, _mm256_and_si256(_mm256_srli_epi32(bits, 23), all(255)),
            _mm256_or_si256(_mm256_and_si256(bits, all(0x7F'FFFF)), all(0x80'0000))};
}
// Those of which one is 0, has no end or is no number
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i special(const Parts& a, const Parts& b) {
    return _mm256_or_si256(_mm256_cmpeq_epi32(_mm256_min_epi32(a.exponent, b.exponent), _mm256_setzero_si256()),
                           _mm256_cmpeq_epi32(_mm256_max_epi32(a.exponent, b.exponent), all(255)));
}
// 0 where the exponent has got below 1, no end where it is above 254; with the sign of `bits`
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i held(__m256i out, __m256i exponent, __m256i bits) {
    const __m256i sign = _mm256_and_si256(bits, all(INT32_MIN));
    out = pick(out, sign, _mm256_cmpgt_epi32(all(1), exponent));
    return pick(out, _mm256_or_si256(sign, all(0x7F80'0000)), _mm256_cmpgt_epi32(exponent, all(254)));
}
// Without what lies below the first 24 bits
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i cut(__m256i size) {
    __m256i low = _mm256_srli_epi32(size, 24);
    low = _mm256_or_si256(low, _mm256_srli_epi32(low, 1));
    low = _mm256_or_si256(low, _mm256_srli_epi32(low, 2));
    low = _mm256_or_si256(low, _mm256_srli_epi32(low, 4));
    return _mm256_andnot_si256(low, size);
}

// A product of two mantissas over 2^18, of which the chip does without the lower columns: every
// row is rounded to a multiple of 2^18 by itself. That is the whole product without its low part,
// less what the rows' low parts would have carried over; and how much that is follows from how
// many bits meet in the four columns below.
#if defined(VITAEMU_NOTED)
#elif defined(__aarch64__)
VITAEMU_ALWAYS uint32x4_t columns(uint32x4_t a, uint32x4_t b) {  // ARM counts and turns bits by itself
    const uint32x4_t high =
        vshrn_high_n_u64(vshrn_n_u64(vmull_u32(vget_low_u32(a), vget_low_u32(b)), 18), vmull_high_u32(a, b), 18);
    const uint32x4_t low = vandq_u32(vmulq_u32(a, b), vdupq_n_u32(0x3'FFFF));
    const uint32x4_t back = vshrq_n_u32(vreinterpretq_u32_u8(vrev32q_u8(vrbitq_u8(vreinterpretq_u8_u32(b)))),
                                        14);  // the low 18 bits of b, the last one first
    const auto meet = [&](uint32x4_t with) {
        return vreinterpretq_s8_u8(vcntq_u8(vreinterpretq_u8_u32(vandq_u32(a, with))));
    };
    // How many meet in columns 17, 16, 15 and 14, times -8, 4, 2 and 1
    const int8x16_t sums = vaddq_s8(vsubq_s8(vshlq_n_s8(meet(vshrq_n_u32(back, 1)), 2), vshlq_n_s8(meet(back), 3)),
                                    vaddq_s8(vshlq_n_s8(meet(vshrq_n_u32(back, 2)), 1), meet(vshrq_n_u32(back, 3))));
    const int32x4_t all_of = vpaddlq_s16(vpaddlq_s8(sums));
    const int32x4_t carried = vshrq_n_s32(
        vaddq_s32(vsubq_s32(vshlq_n_s32(all_of, 14), vreinterpretq_s32_u32(low)), vdupq_n_s32(0x3'FFFF)), 18);
    return vsubq_u32(high, vreinterpretq_u32_s32(carried));
}
VITAEMU_ALWAYS __m256i columns(__m256i a, __m256i b) {
    const auto half = [&](__m128i x, __m128i y) {
        return simde__m128i_from_neon_u32(columns(simde__m128i_to_neon_u32(x), simde__m128i_to_neon_u32(y)));
    };
    return _mm256_set_m128i(half(_mm256_extracti128_si256(a, 1), _mm256_extracti128_si256(b, 1)),
                            half(_mm256_castsi256_si128(a), _mm256_castsi256_si128(b)));
}
// What there is for this besides, each of which is one of its instructions
template <class Work>
VITAEMU_ALWAYS __m256i by_fours(__m256i a, __m256i b, const Work& work) {
    const auto half = [&](__m128i x, __m128i y) {
        return simde__m128i_from_neon_u32(work(simde__m128i_to_neon_u32(x), simde__m128i_to_neon_u32(y)));
    };
    return _mm256_set_m128i(half(_mm256_extracti128_si256(a, 1), _mm256_extracti128_si256(b, 1)),
                            half(_mm256_castsi256_si128(a), _mm256_castsi256_si128(b)));
}
VITAEMU_ALWAYS __m256i move_each(__m256i v, __m256i by) {  // to the left, or to the right where that is below 0
    return by_fours(v, by, [](uint32x4_t x, uint32x4_t y) { return vshlq_u32(x, vreinterpretq_s32_u32(y)); });
}
VITAEMU_ALWAYS __m256i most_unsigned(__m256i a, __m256i b) {
    return by_fours(a, b, [](uint32x4_t x, uint32x4_t y) { return vmaxq_u32(x, y); });
}
VITAEMU_ALWAYS __m256i above_unsigned(__m256i a, __m256i b) {
    return by_fours(a, b, [](uint32x4_t x, uint32x4_t y) { return vcgtq_u32(x, y); });
}
VITAEMU_ALWAYS __m256i choose_bits(__m256i a, __m256i b, __m256i which) {
    return _mm256_or_si256(_mm256_andnot_si256(which, a), _mm256_and_si256(b, which));
}
#else
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i columns(__m256i a, __m256i b) {
    better_order(a, b);  // it is the same both ways
    const __m256i even = _mm256_mul_epu32(a, b);
    const __m256i odd = _mm256_mul_epu32(_mm256_srli_epi64(a, 32), _mm256_srli_epi64(b, 32));
    const __m256i high = _mm256_blend_epi32(_mm256_srli_epi64(even, 18), _mm256_slli_epi64(odd, 14), 0xAA);
    const __m256i low = _mm256_and_si256(_mm256_blend_epi32(even, _mm256_slli_epi64(odd, 32), 0xAA), all(0x3'FFFF));
    const __m256i nibble = _mm256_set1_epi8(15);
    const auto look_up = [&](__m128i table, __m256i at) VITAEMU_AVX2 {
        return _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(table), _mm256_and_si256(at, nibble));
    };
    // The low 18 bits of b, the last one first
    const __m128i turned = _mm_setr_epi8(0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15);
    const __m256i bytes = _mm256_shuffle_epi8(
        b, _mm256_broadcastsi128_si256(_mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)));
    const __m256i back = _mm256_srli_epi32(
        _mm256_or_si256(_mm256_slli_epi32(look_up(turned, bytes), 4), look_up(turned, _mm256_srli_epi32(bytes, 4))),
        14);
    // How many meet in columns 17, 16, 15 and 14, times -8, 4, 2 and 1
    const auto meet = [&](__m256i with, __m128i counts) VITAEMU_AVX2 {
        const __m256i both = _mm256_and_si256(a, with);
        return _mm256_add_epi8(look_up(counts, both), look_up(counts, _mm256_srli_epi32(both, 4)));
    };
    const __m128i counts = _mm_setr_epi8(0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4);
    const __m128i twice = _mm_add_epi8(counts, counts);
    const __m128i four = _mm_add_epi8(twice, twice);
    const __m128i less = _mm_sub_epi8(_mm_setzero_si128(), _mm_add_epi8(four, four));
    const __m256i sums = _mm256_add_epi8(
        _mm256_add_epi8(meet(back, less), meet(_mm256_srli_epi32(back, 1), four)),
        _mm256_add_epi8(meet(_mm256_srli_epi32(back, 2), twice), meet(_mm256_srli_epi32(back, 3), counts)));
    const __m256i all_of = _mm256_madd_epi16(_mm256_maddubs_epi16(_mm256_set1_epi8(1), sums), _mm256_set1_epi16(1));
    const __m256i carried =
        _mm256_srai_epi32(_mm256_add_epi32(_mm256_sub_epi32(_mm256_slli_epi32(all_of, 14), low), all(0x3'FFFF)), 18);
    return _mm256_sub_epi32(high, carried);
}
#endif
#ifndef VITAEMU_NOTED
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i columns_over(__m256i a, __m256i b, int by) {  // with 16 more, over 2^by
    return _mm256_srl_epi32(_mm256_add_epi32(columns(a, b), all(16)), _mm_cvtsi32_si128(by));
}
#endif

#ifdef __aarch64__
// The same as below in the order that suits ARM's instructions. An exponent is good if it is 1 to 254: one less, as a
// number without a sign, is not above 253, and so one comparison does for all of them.
VITAEMU_ALWAYS __m256i one_less(__m256i exponent) { return _mm256_add_epi32(exponent, all(-1)); }
VITAEMU_ALWAYS __m256i unusual(const Parts& x, const Parts& y, __m256i exponent_less) {
    return above_unsigned(most_unsigned(most_unsigned(one_less(x.exponent), one_less(y.exponent)), exponent_less),
                          all(253));
}

VITAEMU_ALWAYS __m256 product(__m256 a, __m256 b) {
    const Parts x = parts_of(a);
    const Parts y = parts_of(b);
    const __m256i whole = columns_over(x.mantissa, y.mantissa, 5);
    const __m256i up = _mm256_cmpgt_epi32(whole, all(0xFF'FFFF));  // -1 where it has a bit more
    const __m256i less = _mm256_sub_epi32(_mm256_add_epi32(_mm256_add_epi32(x.exponent, y.exponent), all(-128)), up);
    const __m256i sign = _mm256_xor_si256(x.bits, y.bits);
    // The mantissa's first bit is the one that the exponent lacks
    const __m256i out =
        choose_bits(_mm256_add_epi32(_mm256_slli_epi32(less, 23), move_each(whole, up)), sign, all(INT32_MIN));
    return _mm256_castsi256_ps(rarely(unusual(x, y, less), out, [&]() {
        return pick(held(out, _mm256_add_epi32(less, all(1)), sign), _mm256_castps_si256(settled(_mm256_mul_ps(a, b))),
                    special(x, y));
    }));
}

VITAEMU_ALWAYS __m256 sum(__m256 a, __m256 b) {
    const Parts x = parts_of(a);
    const Parts y = parts_of(b);
    const __m256i most = _mm256_max_epi32(x.exponent, y.exponent);
    const __m256i less = one_less(most);
    // With one bit more, and cut off where the larger one ends
    const auto placed = [&](const Parts& p) {
        return move_each(p.mantissa, _mm256_max_epi32(_mm256_sub_epi32(p.exponent, less), all(-32)));
    };
    // The second one counts as less than nothing if its sign is the other one, and the first one's sign is for both
    const __m256i minus = _mm256_srai_epi32(_mm256_xor_si256(x.bits, y.bits), 31);
    const __m256i total = _mm256_add_epi32(placed(x), _mm256_sub_epi32(_mm256_xor_si256(placed(y), minus), minus));
    const __m256i sign = _mm256_xor_si256(x.bits, total);
    __m256i size = _mm256_abs_epi32(total);
    size = _mm256_andnot_si256(_mm256_or_si256(_mm256_srli_epi32(size, 24), _mm256_srli_epi32(size, 25)), size);
    const __m256i as_float = _mm256_castps_si256(_mm256_cvtepi32_ps(size));
    const __m256i by = _mm256_add_epi32(most, all(-151));
    const __m256i exponent = _mm256_add_epi32(_mm256_srli_epi32(as_float, 23), by);
    const __m256i out = choose_bits(_mm256_add_epi32(as_float, _mm256_slli_epi32(by, 23)), sign, all(INT32_MIN));
    const __m256i none = _mm256_cmpeq_epi32(total, _mm256_setzero_si256());
    return _mm256_castsi256_ps(rarely(_mm256_or_si256(unusual(x, y, one_less(exponent)), none), out, [&]() {
        return pick(_mm256_andnot_si256(none, held(out, exponent, sign)),
                    _mm256_castps_si256(settled(_mm256_add_ps(a, b))), special(x, y));
    }));
}
#else
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 product(__m256 a, __m256 b) {
    const Parts x = parts_of(a);
    const Parts y = parts_of(b);
    const __m256i whole = columns_over(x.mantissa, y.mantissa, 5);
    const __m256i up = _mm256_srli_epi32(whole, 24);
    const __m256i sign = _mm256_xor_si256(x.bits, y.bits);
    const __m256i exponent = _mm256_add_epi32(_mm256_add_epi32(x.exponent, y.exponent), _mm256_sub_epi32(up, all(127)));
    __m256i out = _mm256_or_si256(_mm256_slli_epi32(exponent, 23),
                                  _mm256_and_si256(_mm256_srlv_epi32(whole, up), all(0x7F'FFFF)));
    out = _mm256_or_si256(out, _mm256_and_si256(sign, all(INT32_MIN)));
    const __m256i odd = special(x, y);
    return _mm256_castsi256_ps(
        rarely(_mm256_or_si256(
                   odd, _mm256_or_si256(_mm256_cmpgt_epi32(all(1), exponent), _mm256_cmpgt_epi32(exponent, all(254)))),
               out, [&]() VITAEMU_AVX2 {
                   return pick(held(out, exponent, sign), _mm256_castps_si256(settled(_mm256_mul_ps(a, b))), odd);
               }));
}

VITAEMU_AVX2 VITAEMU_ALWAYS __m256 sum(__m256 a, __m256 b) {
    const Parts x = parts_of(a);
    const Parts y = parts_of(b);
    const __m256i most = _mm256_max_epi32(x.exponent, y.exponent);
    // With one bit more, and cut off where the larger one ends
    const auto placed = [&](const Parts& p) VITAEMU_AVX2 {
        const __m256i size =
            _mm256_srlv_epi32(_mm256_add_epi32(p.mantissa, p.mantissa), _mm256_sub_epi32(most, p.exponent));
        const __m256i minus = _mm256_srai_epi32(p.bits, 31);
        return _mm256_sub_epi32(_mm256_xor_si256(size, minus), minus);
    };
    const __m256i total = _mm256_add_epi32(placed(x), placed(y));
    __m256i size = _mm256_abs_epi32(total);
    size = _mm256_andnot_si256(_mm256_or_si256(_mm256_srli_epi32(size, 24), _mm256_srli_epi32(size, 25)), size);
    const __m256i as_float = _mm256_castps_si256(_mm256_cvtepi32_ps(size));
    const __m256i by = _mm256_sub_epi32(most, all(151));
    const __m256i exponent = _mm256_add_epi32(_mm256_srli_epi32(as_float, 23), by);
    const __m256i out =
        _mm256_or_si256(_mm256_add_epi32(as_float, _mm256_slli_epi32(by, 23)), _mm256_and_si256(total, all(INT32_MIN)));
    const __m256i none = _mm256_cmpeq_epi32(total, _mm256_setzero_si256());
    const __m256i odd = special(x, y);
    return _mm256_castsi256_ps(rarely(
        _mm256_or_si256(_mm256_or_si256(odd, none),
                        _mm256_or_si256(_mm256_cmpgt_epi32(all(1), exponent), _mm256_cmpgt_epi32(exponent, all(254)))),
        out, [&]() VITAEMU_AVX2 {
            return pick(_mm256_andnot_si256(none, held(out, exponent, total)),
                        _mm256_castps_si256(settled(_mm256_add_ps(a, b))), odd);
        }));
}
#endif

VITAEMU_AVX2 VITAEMU_ALWAYS __m256 sum_of_products(const __m256* a, const __m256* b, unsigned count) {
    const __m256i zero = _mm256_setzero_si256();
    __m256i sizes[4];
    __m256i exponents[4];
    __m256i signs[4];
    __m256i most = all(-1000);
    __m256i endless = zero;
    __m256i minus = all(-1);
    for (unsigned n = 0; n < count; n++) {
        const Parts x = parts_of(a[n]);
        const Parts y = parts_of(b[n]);
        const __m256i none = _mm256_cmpeq_epi32(_mm256_min_epi32(x.exponent, y.exponent), zero);
        // Four bits more than a product has
        sizes[n] = _mm256_andnot_si256(none, columns_over(x.mantissa, y.mantissa, 1));
        exponents[n] = pick(_mm256_add_epi32(x.exponent, y.exponent), all(-1000), none);
        signs[n] = _mm256_srai_epi32(_mm256_xor_si256(x.bits, y.bits), 31);
        most = _mm256_max_epi32(most, exponents[n]);
        minus = _mm256_and_si256(minus, signs[n]);
        endless = _mm256_or_si256(endless, _mm256_cmpeq_epi32(_mm256_max_epi32(x.exponent, y.exponent), all(255)));
    }
    __m256i total = zero;
    for (unsigned n = 0; n < count; n++) {
        total = _mm256_add_epi32(
            total, _mm256_sub_epi32(
                       _mm256_xor_si256(_mm256_srlv_epi32(sizes[n], _mm256_sub_epi32(most, exponents[n])), signs[n]),
                       signs[n]));
    }
    const __m256i as_float = _mm256_castps_si256(_mm256_cvtepi32_ps(cut(_mm256_abs_epi32(total))));
    const __m256i by = _mm256_sub_epi32(most, all(281));
    const __m256i exponent = _mm256_add_epi32(_mm256_srli_epi32(as_float, 23), by);
    const __m256i out =
        _mm256_or_si256(_mm256_add_epi32(as_float, _mm256_slli_epi32(by, 23)), _mm256_and_si256(total, all(INT32_MIN)));
    const __m256i none = _mm256_cmpeq_epi32(total, zero);
    return _mm256_castsi256_ps(rarely(
        _mm256_or_si256(_mm256_or_si256(endless, none),
                        _mm256_or_si256(_mm256_cmpgt_epi32(all(1), exponent), _mm256_cmpgt_epi32(exponent, all(254)))),
        out, [&]() VITAEMU_AVX2 {
            const __m256i finite = pick(held(out, exponent, total), _mm256_and_si256(minus, all(INT32_MIN)), none);
            return rarely(
                endless, finite, [&]() VITAEMU_AVX2 {  // only what has no end or is no number counts, and the signs
                    __m256 rest = _mm256_setzero_ps();
                    const auto tame = [&](__m256 v) VITAEMU_AVX2 {
                        const Parts p = parts_of(v);
                        const __m256i one = _mm256_or_si256(
                            _mm256_and_si256(p.bits, all(INT32_MIN)),
                            _mm256_andnot_si256(_mm256_cmpeq_epi32(p.exponent, zero), all(0x3F80'0000)));
                        return _mm256_castsi256_ps(pick(one, p.bits, _mm256_cmpeq_epi32(p.exponent, all(255))));
                    };
                    for (unsigned n = 0; n < count; n++)
                        rest = _mm256_add_ps(rest, _mm256_mul_ps(tame(a[n]), tame(b[n])));
                    return pick(finite, _mm256_castps_si256(settled(rest)), endless);
                });
        }));
}

// The parabola of the stretch `number` at the place that the mantissa's lower bits give: 16 of them for
// the reciprocal, else 17. The slope's product is taken in two parts, so that 32 bits do.
template <bool kReciprocals>
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i parabola(const Parabola* table, __m256i number, __m256i mantissa) {
    constexpr int kPlaces = kReciprocals ? 16 : 17;
    constexpr int kDown = kReciprocals ? 18 : 16;
    constexpr int kPart = kReciprocals ? 3 : 2;
    constexpr int kSquareUp = kReciprocals ? 4 : 1;
    const __m256i at = _mm256_add_epi32(number, _mm256_add_epi32(number, number));
    const __m256i start = _mm256_i32gather_epi32(&table->start, at, 4);
    const __m256i slope = _mm256_i32gather_epi32(&table->slope, at, 4);
    const __m256i square = _mm256_i32gather_epi32(&table->square, at, 4);
    const __m256i place =
        _mm256_sub_epi32(_mm256_and_si256(mantissa, all((1 << kPlaces) - 1)), all(1 << (kPlaces - 1)));
    const __m256i quarter = _mm256_srai_epi32(place, 2);
    const __m256i squared = _mm256_srli_epi32(_mm256_mullo_epi32(quarter, quarter), 15);
    __m256i low = _mm256_add_epi32(_mm256_mullo_epi32(slope, _mm256_and_si256(place, all((1 << kPart) - 1))),
                                   _mm256_slli_epi32(_mm256_mullo_epi32(square, squared), kSquareUp));
    low = _mm256_srai_epi32(_mm256_add_epi32(low, all(1 << (kDown - 1))), kPart);
    const __m256i rest = _mm256_slli_epi32(_mm256_and_si256(start, all((1 << (kDown - 15)) - 1)), 15 - kPart);
    const __m256i sum =
        _mm256_add_epi32(_mm256_add_epi32(rest, low), _mm256_mullo_epi32(slope, _mm256_srai_epi32(place, kPart)));
    return _mm256_add_epi32(_mm256_srai_epi32(start, kDown - 15), _mm256_srai_epi32(sum, kDown - kPart));
}

VITAEMU_AVX2 VITAEMU_ALWAYS __m256 reciprocal(__m256 v) {
    const Parts x = parts_of(v);
    const __m256i mantissa = _mm256_and_si256(x.bits, all(0x7F'FFFF));
    const __m256i sign = _mm256_and_si256(x.bits, all(INT32_MIN));
    const __m256i value = pick(parabola<true>(kReciprocal, _mm256_srli_epi32(mantissa, 16), mantissa), all(1 << 24),
                               _mm256_cmpeq_epi32(mantissa, _mm256_setzero_si256()));
    const __m256i ordinary = _mm256_add_epi32(value, _mm256_slli_epi32(_mm256_sub_epi32(all(252), x.exponent), 23));
    const __m256i none = _mm256_cmpeq_epi32(x.exponent, _mm256_setzero_si256());
    const __m256i last = _mm256_cmpgt_epi32(x.exponent, all(252));
    return _mm256_castsi256_ps(rarely(_mm256_or_si256(none, last), _mm256_or_si256(ordinary, sign), [&]() VITAEMU_AVX2 {
        __m256i size = pick(ordinary, _mm256_setzero_si256(),
                            _mm256_and_si256(last, _mm256_cmpgt_epi32(all(0x80'0000), ordinary)));
        size =
            pick(pick(size, _mm256_setzero_si256(), _mm256_cmpeq_epi32(x.exponent, all(255))), all(0x7F80'0000), none);
        return _mm256_castps_si256(
            settled(_mm256_or_ps(_mm256_castsi256_ps(_mm256_or_si256(size, sign)), _mm256_cmp_ps(v, v, _CMP_UNORD_Q))));
    }));
}

VITAEMU_AVX2 VITAEMU_ALWAYS __m256 reciprocal_root(__m256 v) {
    const Parts x = parts_of(v);
    const __m256i zero = _mm256_setzero_si256();
    const __m256i mantissa = _mm256_and_si256(x.bits, all(0x7F'FFFF));
    const __m256i up = _mm256_sub_epi32(x.exponent, all(127));
    const __m256i odd = _mm256_and_si256(up, all(1));
    const __m256i number = _mm256_add_epi32(_mm256_srli_epi32(mantissa, 17), _mm256_slli_epi32(odd, 6));
    const __m256i value = pick(parabola<false>(kReciprocalRoot, number, mantissa), all(1 << 24),
                               _mm256_cmpeq_epi32(_mm256_or_si256(mantissa, odd), zero));
    const __m256i ordinary =
        _mm256_add_epi32(value, _mm256_slli_epi32(_mm256_sub_epi32(all(125), _mm256_srai_epi32(up, 1)), 23));
    const __m256i none = _mm256_cmpeq_epi32(x.exponent, zero);
    const __m256i last = _mm256_cmpeq_epi32(x.exponent, all(255));
    const __m256i below = _mm256_srai_epi32(x.bits, 31);
    return _mm256_castsi256_ps(
        rarely(_mm256_or_si256(below, _mm256_or_si256(none, last)), ordinary, [&]() VITAEMU_AVX2 {
            __m256i out =
                pick(ordinary, _mm256_andnot_si256(_mm256_cmpeq_epi32(mantissa, zero), all(0x7FFF'FFFF)), last);
            out = pick(out, all(0x7FFF'FFFF), below);
            return pick(out, _mm256_or_si256(_mm256_and_si256(x.bits, all(INT32_MIN)), all(0x7F80'0000)), none);
        }));
}

VITAEMU_AVX2 VITAEMU_ALWAYS __m256 log2(__m256 v) {
    const Parts x = parts_of(v);
    const __m256i zero = _mm256_setzero_si256();
    const __m256i mantissa = _mm256_and_si256(x.bits, all(0x7F'FFFF));
    const __m256i up = _mm256_sub_epi32(x.exponent, all(127));
    const __m256i part =
        _mm256_min_epi32(parabola<false>(kLog2, _mm256_srli_epi32(mantissa, 17), mantissa), all(0x7F'FFFF));
    // Times 2^23; below 0 all bits the other way round, one step short
    const __m256i whole = _mm256_add_epi32(_mm256_slli_epi32(up, 23), part);
    const __m256i below = _mm256_srai_epi32(whole, 31);
    const __m256i size = cut(_mm256_xor_si256(whole, below));
    const __m256i plain = _mm256_sub_epi32(_mm256_castps_si256(_mm256_cvtepi32_ps(size)), all(23 << 23));
    const __m256i none = _mm256_cmpeq_epi32(x.exponent, zero);
    const __m256i last = _mm256_cmpeq_epi32(x.exponent, all(255));
    const __m256i one = _mm256_cmpeq_epi32(x.bits, all(0x3F80'0000));
    const __m256i ordinary = _mm256_or_si256(plain, _mm256_and_si256(below, all(INT32_MIN)));
    const __m256i least = _mm256_cmpeq_epi32(size, zero);
    const __m256i minus = _mm256_srai_epi32(x.bits, 31);
    return _mm256_castsi256_ps(rarely(
        _mm256_or_si256(_mm256_or_si256(_mm256_or_si256(none, last), _mm256_or_si256(one, least)), minus), ordinary,
        [&]() VITAEMU_AVX2 {
            __m256i out = _mm256_andnot_si256(one, pick(ordinary, all(static_cast<std::int32_t>(0xB380'0000)), least));
            out = pick(out, pick(all(0x7FFF'FFFF), all(0x7F80'0000), _mm256_cmpeq_epi32(mantissa, zero)), last);
            out = pick(out, all(0x7FFF'FFFF), minus);
            return pick(out, all(static_cast<std::int32_t>(0xFF80'0000)), none);
        }));
}

VITAEMU_AVX2 VITAEMU_ALWAYS __m256 exp2(__m256 v) {
    const Parts x = parts_of(v);
    const __m256i zero = _mm256_setzero_si256();
    const __m256i up = _mm256_sub_epi32(x.exponent, all(127));
    const __m256i minus = _mm256_srai_epi32(x.bits, 31);
    // Times 2^23. Below 0 all bits the other way round, one step short, but for whole powers of 2; and what has none of
    // its first 25 places is 0.
    const __m256i size =
        _mm256_or_si256(_mm256_sllv_epi32(x.mantissa, up), _mm256_srlv_epi32(x.mantissa, _mm256_sub_epi32(zero, up)));
    const __m256i turned = _mm256_and_si256(minus, _mm256_cmpgt_epi32(up, all(-26)));
    const __m256i exact = _mm256_and_si256(
        turned, _mm256_and_si256(_mm256_cmpeq_epi32(x.mantissa, all(0x80'0000)), _mm256_cmpgt_epi32(up, all(-1))));
    const __m256i whole = _mm256_sub_epi32(_mm256_xor_si256(size, turned), exact);
    const __m256i power = _mm256_srai_epi32(whole, 23);
    const __m256i part = _mm256_and_si256(whole, all(0x7F'FFFF));
    const __m256i out = _mm256_add_epi32(parabola<false>(kExp2, _mm256_srli_epi32(part, 17), part),
                                         _mm256_slli_epi32(_mm256_add_epi32(power, all(126)), 23));
    const __m256i far = _mm256_cmpgt_epi32(up, all(7));
    const __m256i above = _mm256_cmpgt_epi32(power, all(127));
    const __m256i under = _mm256_cmpgt_epi32(all(-126), power);
    return _mm256_castsi256_ps(rarely(_mm256_or_si256(far, _mm256_or_si256(above, under)), out, [&]() VITAEMU_AVX2 {
        __m256i held = pick(pick(out, all(0x7F80'0000), above), zero, under);
        held = pick(held, all(0x80'0000),
                    _mm256_cmpeq_epi32(x.bits, all(static_cast<std::int32_t>(0xC2FC'0000))));  // -126
        held = pick(held, _mm256_andnot_si256(minus, all(0x7F80'0000)), far);
        return _mm256_castps_si256(settled(_mm256_or_ps(_mm256_castsi256_ps(held), _mm256_cmp_ps(v, v, _CMP_UNORD_Q))));
    }));
}
