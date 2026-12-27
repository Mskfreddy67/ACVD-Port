#include "common/cpu_check.h"

#include <cpuid.h>

namespace ac4 {

bool cpu_x86_64_v3() {
  unsigned a = 0, b = 0, c = 0, d = 0;
  if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
  const bool sse42 = c & bit_SSE4_2, popcnt = c & bit_POPCNT, fma = c & bit_FMA, avx = c & bit_AVX,
             osxsave = c & bit_OSXSAVE, movbe = c & bit_MOVBE, f16c = c & bit_F16C;
  if (!(sse42 && popcnt && fma && avx && osxsave && movbe && f16c)) return false;
  // The OS saves the AVX state (XMM and YMM) on a thread switch.
  unsigned lo = 0, hi = 0;
  __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
  if ((lo & 6) != 6) return false;
  if (__get_cpuid_max(0, nullptr) < 7) return false;
  __cpuid_count(7, 0, a, b, c, d);
  if (!((b & bit_AVX2) && (b & bit_BMI) && (b & bit_BMI2))) return false;
  if (!__get_cpuid(0x80000001, &a, &b, &c, &d)) return false;
  return c & bit_LZCNT;
}

const char* cpu_requirement_text() {
  return "This CPU lacks AVX2, FMA3 or BMI2 (x86-64-v3): ARMORED CORE VERDICT DAY PC port needs an "
         "Intel Core 4th generation (Haswell, 2013) or AMD Ryzen (or Excavator) CPU or newer.";
}

}  // namespace ac4
