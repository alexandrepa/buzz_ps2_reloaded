// Compare the SIMD fast-path guards to independent IEEE exponent/mantissa
// classification, including both signs, all exponents and random mantissas.
#include "ps2_vu1_jit.h"
#include <cstdio>

int main()
{
    uint64_t checked = 0;
    auto check = [&](const uint32_t (&bits)[4]) {
        const __m128 value = _mm_castsi128_ps(_mm_loadu_si128(reinterpret_cast<const __m128i *>(bits)));
        int operand = 0, result = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned exponent = (bits[i] >> 23) & 255u;
            const unsigned mantissa = bits[i] & 0x7fffffu;
            if ((exponent == 0u && mantissa != 0u) || exponent == 255u) operand |= 1 << i;
            if (exponent < 2u || exponent > 253u) result |= 1 << i;
        }
        checked += 4;
        return vu1fast::abnormalOperandLanes(value) == operand && vu1fast::outOfRangeLanes(value) == result;
    };
    for (unsigned exponent = 0; exponent < 256u; ++exponent)
        for (unsigned mantissa : {0u, 1u, 0x3fffffu, 0x7ffffeu, 0x7fffffu}) {
            const uint32_t magnitude = (exponent << 23) | mantissa;
            const uint32_t bits[] = {magnitude, magnitude | 0x80000000u, 0u, 0x80000000u};
            if (!check(bits)) { std::fprintf(stderr, "boundary failure: %08x\n", magnitude); return 1; }
        }
    uint32_t seed = 0x55386u;
    for (unsigned n = 0; n < 262144u; ++n) {
        uint32_t bits[4];
        for (auto &word : bits) { seed = seed * 1664525u + 1013904223u; word = seed; }
        if (!check(bits)) { std::fprintf(stderr, "random failure at %u\n", n); return 1; }
    }
    std::printf("VU SIMD guards: %llu lane classifications match\n", (unsigned long long)checked);
}
