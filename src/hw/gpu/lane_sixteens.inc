// For lanes.cpp in a build with VITAEMU_AVX512: what it does eight at a time with AVX2, sixteen at a time.

// Those of sixteen lanes from `first` on that there are
inline __mmask16 lanes_from(unsigned first, unsigned lanes) {
    const unsigned left = lanes - std::min(first, lanes);
    return static_cast<__mmask16>(left < 16 ? (1u << left) - 1 : 0xFFFF);
}

inline __m512 short_sixteen(__m512 v) {
    const __m512 kept = _mm512_and_ps(v, _mm512_castsi512_ps(_mm512_set1_epi32(~0xFF)));
    return _mm512_mask_mov_ps(kept, _mm512_cmp_ps_mask(v, v, _CMP_UNORD_Q),
                              _mm512_castsi512_ps(_mm512_set1_epi32(0x7FFF'FF00)));
}

// Whether an exponent is none of an ordinary number: below 1 or above 254
inline __mmask16 outside(__m512i exponent) {
    return _mm512_cmpge_epu32_mask(_mm512_sub_epi32(exponent, _mm512_set1_epi32(1)), _mm512_set1_epi32(254));
}

inline __m512 both_halves(__m256 low, __m256 high) { return _mm512_insertf32x8(_mm512_castps256_ps512(low), high, 1); }

void interpolate_eights(const TilePlane& value, const float* x, const float* y, float* out, unsigned lanes) {
    const __m512d start = _mm512_set1_pd(value.start);
    const __m512d across = _mm512_set1_pd(value.across);
    const __m512d down = _mm512_set1_pd(value.down);
    const __m512d kept = _mm512_castsi512_pd(_mm512_set1_epi64(~((1ll << 37) - 1)));
    const auto eight = [&](unsigned at) {
        const __m512d v =
            _mm512_add_pd(_mm512_add_pd(start, _mm512_mul_pd(across, _mm512_cvtps_pd(_mm256_loadu_ps(x + at)))),
                          _mm512_mul_pd(down, _mm512_cvtps_pd(_mm256_loadu_ps(y + at))));
        return _mm512_cvtpd_ps(_mm512_and_pd(v, kept));
    };
    for (unsigned n = 0; n < lanes; n += 16) {
        const __mmask16 there = lanes_from(n, lanes);
        const __m256 first = eight(n);
        _mm512_mask_storeu_ps(out + n, there, short_sixteen(both_halves(first, there > 0xFF ? eight(n + 8) : first)));
    }
}

void divisors_eights(const float* w, Divisors& out, unsigned lanes) {
    const __m512i least = _mm512_set1_epi32(0x8000);
    const auto coefficient = [](const std::int32_t* all, __m512i n) {
        return _mm512_permutexvar_epi32(n, _mm512_loadu_si512(all));
    };
    for (unsigned n = 0; n < lanes; n += 32) {
        __m512i both = _mm512_setzero_si512();
        for (unsigned half = 0; half < 2; half++) {
            const unsigned at = n + 16 * half;
            const __m512 v = _mm512_maskz_loadu_ps(lanes_from(at, lanes), w + at);
            const __m512i bits = _mm512_castps_si512(v);
            const __m512i up = _mm512_and_si512(_mm512_srli_epi32(bits, 23), _mm512_set1_epi32(255));
            const __m512i rest = _mm512_and_si512(_mm512_srli_epi32(bits, 8), _mm512_set1_epi32(0x7FFF));
            const __m512i piece = _mm512_srli_epi32(rest, 11);
            const __m512i t =
                _mm512_sub_epi32(_mm512_and_si512(rest, _mm512_set1_epi32(2047)), _mm512_set1_epi32(1024));
            const __m512i first = _mm512_srai_epi32(_mm512_mullo_epi32(coefficient(kReciprocal[1], piece), t), 6);
            const __m512i second =
                _mm512_srai_epi32(_mm512_mullo_epi32(coefficient(kReciprocal[2], piece), _mm512_mullo_epi32(t, t)), 12);
            const __m512i sum = _mm512_srai_epi32(
                _mm512_add_epi32(coefficient(kReciprocal[0], piece), _mm512_add_epi32(first, second)), 12);
            const __mmask16 one = _mm512_testn_epi32_mask(rest, rest);
            const __m512i by = _mm512_mask_mov_epi32(sum, one, least);
            const __m512i below = _mm512_sub_epi32(_mm512_set1_epi32(126), up);
            const __m512i more = _mm512_mask_add_epi32(below, one, below, _mm512_set1_epi32(1));
            _mm512_store_si512(out.by + at, by);
            _mm512_store_si512(out.up + at, _mm512_mask_mov_epi32(more, outside(up), _mm512_set1_epi32(kNoDivisor)));
            _mm512_store_ps(out.plain + at, _mm512_div_ps(_mm512_set1_ps(1.0f), v));
            both = half ? _mm512_inserti64x4(both, _mm512_cvtepi32_epi16(by), 1)
                        : _mm512_castsi256_si512(_mm512_cvtepi32_epi16(by));
        }
        for (unsigned k = 0; k < 11; k++) {
            _mm512_store_si512(out.parts[k] + n,
                               _mm512_and_si512(_mm512_slli_epi16(both, k), _mm512_set1_epi16(0x7FF)));
        }
    }
}

void divide_eights(float* v, const Divisors& by, unsigned lanes) {
    for (unsigned n = 0; n < lanes; n += 32) {
        __m512 values[2];
        __m512i whole[2];
        for (unsigned half = 0; half < 2; half++) {
            const unsigned at = n + 16 * half;
            values[half] = _mm512_maskz_loadu_ps(lanes_from(at, lanes), v + at);
            whole[half] = _mm512_or_si512(
                _mm512_and_si512(_mm512_srli_epi32(_mm512_castps_si512(values[half]), 8), _mm512_set1_epi32(0x7FFF)),
                _mm512_set1_epi32(0x8000));
        }
        const __m512i both = _mm512_inserti64x4(_mm512_castsi256_si512(_mm512_cvtepi32_epi16(whole[0])),
                                                _mm512_cvtepi32_epi16(whole[1]), 1);
        __m512i dropped = _mm512_setzero_si512();
        for (unsigned k = 0; k < 11; k++) {
            const __mmask32 there = _mm512_test_epi16_mask(both, _mm512_set1_epi16(static_cast<short>(1 << k)));
            dropped = _mm512_mask_add_epi16(dropped, there, dropped, _mm512_load_si512(by.parts[k] + n));
        }
        const __m256i less[2] = {_mm512_castsi512_si256(dropped), _mm512_extracti64x4_epi64(dropped, 1)};
        for (unsigned half = 0; half < 2; half++) {
            const unsigned at = n + 16 * half;
            const __m512i bits = _mm512_castps_si512(values[half]);
            const __m512i up = _mm512_and_si512(_mm512_srli_epi32(bits, 23), _mm512_set1_epi32(255));
            const __m512i product =
                _mm512_add_epi32(_mm512_sub_epi32(_mm512_mullo_epi32(whole[half], _mm512_load_si512(by.by + at)),
                                                  _mm512_cvtepu16_epi32(less[half])),
                                 _mm512_set1_epi32(0x7000));
            const __m512i large = _mm512_srli_epi32(product, 31);
            const __m512i rest = _mm512_and_si512(
                _mm512_srlv_epi32(product, _mm512_add_epi32(large, _mm512_set1_epi32(15))), _mm512_set1_epi32(0x7FFF));
            const __m512i now = _mm512_add_epi32(_mm512_add_epi32(up, large), _mm512_load_si512(by.up + at));
            const __m512 plain = _mm512_load_ps(by.plain + at);
            const __m512i sign = _mm512_and_si512(_mm512_xor_si512(bits, _mm512_castps_si512(plain)),
                                                  _mm512_set1_epi32(static_cast<int>(0x8000'0000)));
            const __m512 usual = _mm512_castsi512_ps(
                _mm512_or_si512(sign, _mm512_or_si512(_mm512_slli_epi32(now, 23), _mm512_slli_epi32(rest, 8))));
            const auto odd = static_cast<__mmask16>(outside(up) | outside(now));
            _mm512_mask_storeu_ps(v + at, lanes_from(at, lanes),
                                  _mm512_mask_mov_ps(usual, odd, short_sixteen(_mm512_mul_ps(values[half], plain))));
        }
    }
}

std::uint32_t depth_eights(const DepthRow& row, std::uint32_t bits, float* kept) {
    const __m512d start = _mm512_set1_pd(row.plane.start + row.plane.down * row.y);
    const __m512d across = _mm512_set1_pd(row.plane.across);
    const __m512d in = _mm512_set1_pd(row.x);
    const __m512d kept_bits = _mm512_castsi512_pd(_mm512_set1_epi64(~((1ll << 29) - 1)));
    const auto eight = [&](unsigned at) {
        const __m512d x = _mm512_add_pd(_mm512_add_pd(_mm512_setr_pd(0, 1, 2, 3, 4, 5, 6, 7), _mm512_set1_pd(at)), in);
        return _mm512_cvtpd_ps(_mm512_and_pd(_mm512_add_pd(start, _mm512_mul_pd(across, x)), kept_bits));
    };
    std::uint32_t out = 0;
    for (unsigned n = 0; n < 32; n += 16) {
        const auto here = static_cast<__mmask16>(bits >> n);
        if (!here)
            continue;
        // Not a number stays what it is.
        const __m512 z = _mm512_max_ps(_mm512_setzero_ps(), both_halves(eight(n), eight(n + 8)));
        const __m512 there = _mm512_loadu_ps(kept + n);
        unsigned passes = 0;
        if (row.compare & 1)
            passes = _mm512_mask_cmp_ps_mask(here, z, there, _CMP_LT_OQ);
        if (row.compare & 2)
            passes |= _mm512_mask_cmp_ps_mask(here, z, there, _CMP_EQ_OQ);
        if (row.compare & 4)
            passes |= _mm512_mask_cmp_ps_mask(here, z, there, _CMP_GT_OQ);
        out |= passes << n;
        if (!row.stays)
            _mm512_storeu_ps(kept + n, _mm512_mask_mov_ps(there, static_cast<__mmask16>(passes), z));
    }
    return out;
}

void inside_lines_eights(const Sides& sides, unsigned first, unsigned last, std::uint32_t columns,
                         std::uint32_t* lines) {
    const auto whole = [](std::int64_t v) { return _mm512_set1_epi32(static_cast<int>(v)); };
    const __m512i each = _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    const __m512i down[3] = {whole(sides.down[0]), whole(sides.down[1]), whole(sides.down[2])};
    std::fill(lines + first, lines + last + 1, 0u);
    for (unsigned x = 0; x < 32; x += 16) {
        if (!(columns >> x & 0xFFFF))
            continue;
        __m512i side[3];
        for (unsigned n = 0; n < 3; n++) {
            side[n] = _mm512_add_epi32(whole(sides.start[n] + sides.down[n] * first + sides.across[n] * x),
                                       _mm512_mullo_epi32(whole(sides.across[n]), each));
        }
        for (unsigned y = first; y <= last; y++) {
            const __m512i any = _mm512_or_si512(_mm512_or_si512(side[0], side[1]), side[2]);
            lines[y] |= static_cast<std::uint32_t>(_knot_mask16(_mm512_movepi32_mask(any))) << x;
            for (unsigned n = 0; n < 3; n++)
                side[n] = _mm512_add_epi32(side[n], down[n]);
        }
    }
}

void colour_eights(std::uint32_t* to, std::uint32_t colour, std::uint32_t bits) {
    const __m512i now = _mm512_set1_epi32(static_cast<int>(colour));
    for (unsigned x = 0; x < 32; x += 16) {
        const auto here = static_cast<__mmask16>(bits >> x);
        _mm512_storeu_si512(to + x, _mm512_mask_mov_epi32(_mm512_loadu_si512(to + x), here, now));
    }
}

void place_eights(std::uint32_t* to, const std::uint32_t* from, unsigned bits) {
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(to),
                        _mm256_mask_loadu_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(to)),
                                                static_cast<__mmask8>(bits), from));
}
