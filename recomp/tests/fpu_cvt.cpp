// Unit test of the R5900 cvt.w.s translation (FPU_CVT_W_S): truncation toward zero, saturation from 2^31 on
// (Inf/NaN included), as on the EE and in PCSX2. Build/run: tests/run_fpu_cvt.sh
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <limits>

#include "ps2_runtime_macros.h"

static int g_fail = 0;
static void check(float in, int32_t want)
{
    const int32_t got = FPU_CVT_W_S(in);
    if (got != want)
    {
        ++g_fail;
        std::printf("FAIL cvt.w.s(%g) = %d, want %d\n", in, got, want);
    }
}

static float bitsToFloat(uint32_t bits)
{
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

int main()
{
    check(206.83f / 52.5f, 3); // Buzz text box: 3.94 free lines are 3 whole lines
    check(3.9999f, 3);
    check(2.5f, 2);
    check(0.5f, 0);
    check(-0.5f, 0);
    check(-2.5f, -2);
    check(-3.9999f, -3);
    check(2147483520.0f, 2147483520);    // largest float below 2^31
    check(2147483648.0f, INT32_MAX);     // 2^31 saturates
    check(-2147483648.0f, INT32_MIN);
    check(-1e30f, INT32_MIN);
    check(1e30f, INT32_MAX);
    check(std::numeric_limits<float>::infinity(), INT32_MAX);
    check(-std::numeric_limits<float>::infinity(), INT32_MIN);
    check(bitsToFloat(0x7FC00000u), INT32_MAX); // NaN with the sign bit clear
    check(bitsToFloat(0xFFC00000u), INT32_MIN);
    check(bitsToFloat(0x00000001u), 0);         // denormal
    std::printf(g_fail ? "%d failures\n" : "fpu_cvt: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
