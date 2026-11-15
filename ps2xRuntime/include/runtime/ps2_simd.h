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
#if !defined(__aarch64__)
// AArch32 NEON has no vector divide or square root: sse2neon gives estimates refined by Newton steps, not the
// correctly rounded x86 results. Done lane by lane on the VFP instead (IEEE, like divps and sqrtps).
static inline __m128 ps2_div_ps_exact(__m128 a, __m128 b)
{
    float x[4], y[4];
    vst1q_f32(x, vreinterpretq_f32_m128(a));
    vst1q_f32(y, vreinterpretq_f32_m128(b));
    for (int i = 0; i < 4; ++i)
        x[i] /= y[i];
    return vreinterpretq_m128_f32(vld1q_f32(x));
}
static inline __m128 ps2_div_ss_exact(__m128 a, __m128 b)
{
    const float r = vgetq_lane_f32(vreinterpretq_f32_m128(a), 0) / vgetq_lane_f32(vreinterpretq_f32_m128(b), 0);
    return vreinterpretq_m128_f32(vsetq_lane_f32(r, vreinterpretq_f32_m128(a), 0));
}
static inline __m128 ps2_sqrt_ps_exact(__m128 a)
{
    float x[4];
    vst1q_f32(x, vreinterpretq_f32_m128(a));
    for (int i = 0; i < 4; ++i)
        x[i] = __builtin_sqrtf(x[i]);
    return vreinterpretq_m128_f32(vld1q_f32(x));
}
static inline __m128 ps2_sqrt_ss_exact(__m128 a)
{
    const float r = __builtin_sqrtf(vgetq_lane_f32(vreinterpretq_f32_m128(a), 0));
    return vreinterpretq_m128_f32(vsetq_lane_f32(r, vreinterpretq_f32_m128(a), 0));
}
#define _mm_div_ps ps2_div_ps_exact
#define _mm_div_ss ps2_div_ss_exact
#define _mm_sqrt_ps ps2_sqrt_ps_exact
#define _mm_sqrt_ss ps2_sqrt_ss_exact
#endif
#else
#include <immintrin.h>
#endif
#endif
