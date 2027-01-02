// says whether the processor this runs on, real or emulated, lacks everything v2 code may not use
#include <cpuid.h>
#include <cstdio>

int main() {
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return 3;
    const bool v2 = c & bit_SSE4_2 && c & bit_POPCNT && c & bit_SSSE3 && c & bit_CMPXCHG16B;
    bool newer = c & (bit_AVX | bit_FMA | bit_MOVBE | bit_F16C);
    if (__get_cpuid_count(7, 0, &a, &b, &c, &d)) newer |= (b & (bit_AVX2 | bit_BMI | bit_BMI2)) != 0;
    if (__get_cpuid(0x80000001, &a, &b, &c, &d)) newer |= (c & (1u << 5)) != 0;
    std::printf("%s\n", !v2 ? "older than v2" : newer ? "newer than v2" : "exactly v2");
    return v2 && !newer ? 0 : 1;
}
