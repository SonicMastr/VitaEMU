// The x86-64 instructions for several numbers at once, which this project's fast paths are written with: the
// processor's own, or on 64-bit ARM what SIMDe makes of them, with the same outcome.
#pragma once

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#define VITAEMU_SIMD 1
#ifdef _MSC_VER
#define VITAEMU_AVX2
#else
#define VITAEMU_AVX2 __attribute__((target("avx2,f16c")))
#endif
#elif defined(__aarch64__)
#define SIMDE_ENABLE_NATIVE_ALIASES
#include <simde/x86/avx2.h>
#include <simde/x86/f16c.h>
#define VITAEMU_SIMD 1
#define VITAEMU_AVX2
#ifndef _MM_FROUND_NO_EXC  // SIMDe has no alias of it
#define _MM_FROUND_NO_EXC SIMDE_MM_FROUND_NO_EXC
#endif
// 16-bit floats: SIMDe goes number by number, and leaves what is not a number as it is.
inline simde__m256 vitaemu_cvtph_ps(simde__m128i halves) {
    const float16x8_t from = vreinterpretq_f16_s64(simde__m128i_to_neon_i64(halves));
    return simde_mm256_set_m128(simde__m128_from_neon_f32(vcvt_high_f32_f16(from)),
                                simde__m128_from_neon_f32(vcvt_f32_f16(vget_low_f16(from))));
}
inline simde__m128i vitaemu_cvtps_ph(simde__m256 floats) {  // to the nearest, as all here want it
    const float16x4_t low = vcvt_f16_f32(simde__m128_to_neon_f32(simde_mm256_castps256_ps128(floats)));
    return simde__m128i_from_neon_i64(
        vreinterpretq_s64_f16(vcvt_high_f16_f32(low, simde__m128_to_neon_f32(simde_mm256_extractf128_ps(floats, 1)))));
}
// The smaller and the larger: the second, where either is not a number, and 0 for one too small to be normal while
// those are flushed (a comparison with 0 tells). The empty asm keeps the compiler from taking an instruction of ARM's
// for the two steps, which has another outcome for some that are not numbers.
inline float32x4_t vitaemu_flushed(float32x4_t v) {
    __asm__("" : "+w"(v));  // else the compiler may compare the bits, which no processor flushes
    uint32x4_t none = vceqzq_f32(v);
    __asm__("" : "+w"(none));  // or reason that what equals 0 is 0 already
    return vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(v), vandq_u32(none, vdupq_n_u32(0x7FFF'FFFF))));
}
inline float32x4_t vitaemu_picked(uint32x4_t first, float32x4_t a, float32x4_t b) {
    __asm__("" : "+w"(first));
    return vbslq_f32(first, a, b);
}
inline simde__m128 vitaemu_min_ps(simde__m128 a, simde__m128 b) {
    const float32x4_t x = vitaemu_flushed(simde__m128_to_neon_f32(a)), y = vitaemu_flushed(simde__m128_to_neon_f32(b));
    return simde__m128_from_neon_f32(vitaemu_picked(vcltq_f32(x, y), x, y));
}
inline simde__m128 vitaemu_max_ps(simde__m128 a, simde__m128 b) {
    const float32x4_t x = vitaemu_flushed(simde__m128_to_neon_f32(a)), y = vitaemu_flushed(simde__m128_to_neon_f32(b));
    return simde__m128_from_neon_f32(vitaemu_picked(vcgtq_f32(x, y), x, y));
}
inline simde__m256 vitaemu_min_ps(simde__m256 a, simde__m256 b) {
    return simde_mm256_set_m128(vitaemu_min_ps(simde_mm256_extractf128_ps(a, 1), simde_mm256_extractf128_ps(b, 1)),
                                vitaemu_min_ps(simde_mm256_castps256_ps128(a), simde_mm256_castps256_ps128(b)));
}
inline simde__m256 vitaemu_max_ps(simde__m256 a, simde__m256 b) {
    return simde_mm256_set_m128(vitaemu_max_ps(simde_mm256_extractf128_ps(a, 1), simde_mm256_extractf128_ps(b, 1)),
                                vitaemu_max_ps(simde_mm256_castps256_ps128(a), simde_mm256_castps256_ps128(b)));
}
// A number to compare: the compiler does not see that it comes from work on its bits, or it compares those with 0.
inline simde__m256 vitaemu_compared(simde__m256 v) {
    float32x4_t low = simde__m128_to_neon_f32(simde_mm256_castps256_ps128(v));
    float32x4_t high = simde__m128_to_neon_f32(simde_mm256_extractf128_ps(v, 1));
    __asm__("" : "+w"(low), "+w"(high));
    return simde_mm256_set_m128(simde__m128_from_neon_f32(high), simde__m128_from_neon_f32(low));
}
#undef _mm256_cmp_ps
#define _mm256_cmp_ps(a, b, how) simde_mm256_cmp_ps(vitaemu_compared(a), vitaemu_compared(b), how)
#undef _mm_min_ps
#undef _mm_max_ps
#undef _mm256_min_ps
#undef _mm256_max_ps
#define _mm_min_ps(a, b) vitaemu_min_ps(a, b)
#define _mm_max_ps(a, b) vitaemu_max_ps(a, b)
#define _mm256_min_ps(a, b) vitaemu_min_ps(a, b)
#define _mm256_max_ps(a, b) vitaemu_max_ps(a, b)
#undef _mm256_cvtph_ps
#undef _mm256_cvtps_ph
#define _mm256_cvtph_ps(halves) vitaemu_cvtph_ps(halves)
#define _mm256_cvtps_ph(floats, rounding) vitaemu_cvtps_ph(floats)
#ifndef _mm256_zeroupper
#define _mm256_zeroupper() ((void)0)  // for a state that only x86-64 has
#endif
#endif

namespace vitaemu {
// How many numbers of 32 bits the code that is written for shaders works on at a time (eight_code.h)
#ifdef VITAEMU_AVX512
inline constexpr unsigned kLanesAtOnce = 16;
#else
inline constexpr unsigned kLanesAtOnce = 8;
#endif
}  // namespace vitaemu
