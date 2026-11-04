#ifndef PS2_SIMD_H
#define PS2_SIMD_H
// x86 SSE/SSE4.1/FMA intrinsics, or their NEON translation (sse2neon) on ARM.
#if defined(USE_SSE2NEON)
#include "sse2neon.h"
// sse2neon has no FMA3: fused like the x86 instructions (acc + a * b and acc - a * b, a single rounding)
#ifndef PS2_SIMD_HAS_FMA3
#define PS2_SIMD_HAS_FMA3
static inline __m128 _mm_fmadd_ps(__m128 a, __m128 b, __m128 c)
{
    return vreinterpretq_m128_f32(vfmaq_f32(vreinterpretq_f32_m128(c), vreinterpretq_f32_m128(a), vreinterpretq_f32_m128(b)));
}
static inline __m128 _mm_fnmadd_ps(__m128 a, __m128 b, __m128 c)
{
    return vreinterpretq_m128_f32(vfmsq_f32(vreinterpretq_f32_m128(c), vreinterpretq_f32_m128(a), vreinterpretq_f32_m128(b)));
}
#endif
#else
#include <immintrin.h>
#endif
#endif
