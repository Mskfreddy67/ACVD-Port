// SPU instruction semantics shared by the interpreter and recompiled code.
//
// Each non-control instruction is a macro SPU_OP_<NAME> that expects these names in scope:
//   t (rt::spu::Thread&), g (ppu::v128* registers), pc (u32), w (u32 instruction word),
//   rt, ra, rb, rrr_t, rrr_c (u32), i7, i10, s16 (s32), i16, i18 (u32).
// Registers use the PPU VMX host layout (byte-reversed): host u32x[3] is the preferred slot.
// Control transfers, channels and stop are handled by the interpreter/emitter directly.
#pragma once
#include <immintrin.h>

#include <bit>
#include <cmath>
#include <cstring>

#include "runtime/spu/spu.h"

namespace rt::res {
extern bool g_writer_diag;
}

namespace spu::ops {

using ppu::v128;
using s16_t = int16_t;

inline u32 pref(const v128& r) { return r.u32x[3]; }
// 2^e for -1022 <= e <= 1023, built from its bits: folds to a constant when e is (std::ldexp
// is a library call per use).
inline double pow2(int e) {
  u64 b = u64(1023 + e) << 52;
  double d;
  std::memcpy(&d, &b, 8);
  return d;
}
inline v128 splat32(u32 v) {
  v128 r;
  r.vi = _mm_set1_epi32(s32(v));
  return r;
}
inline v128 scalar(u32 v) {
  v128 r;
  r.vi = _mm_setr_epi32(0, 0, 0, s32(v));
  return r;
}
inline unsigned __int128 q(const v128& v) {
  unsigned __int128 x;
  std::memcpy(&x, v.u8x, 16);
  return x;
}
inline v128 fromq(unsigned __int128 x) {
  v128 r;
  std::memcpy(r.u8x, &x, 16);
  return r;
}
// Bit-granular quadword shifts (0..7 bits).
inline v128 rotl128_bits(const v128& v, u32 bits) {
  bits &= 7;
  if (!bits) return v;
  unsigned __int128 x = q(v);
  return fromq((x << bits) | (x >> (128 - bits)));
}
inline v128 shl128_bits(const v128& v, u32 bits) { return fromq(q(v) << (bits & 7)); }
inline v128 shr128_bits(const v128& v, u32 bits) { return fromq(q(v) >> (bits & 7)); }

// pshufb masks for byte-granular quadword shifts/rotates (host byte order).
struct ByteMasks {
  __m128i rot[16], shl[16], shr[16];
  ByteMasks() {
    for (int n = 0; n < 16; ++n) {
      alignas(16) u8 r[16], l[16], s[16];
      for (int j = 0; j < 16; ++j) {
        r[j] = u8((j - n) & 15);                     // BE rotate left by n bytes
        l[j] = j - n >= 0 ? u8(j - n) : u8(0x80);    // BE shift left by n bytes
        s[j] = j + n < 16 ? u8(j + n) : u8(0x80);    // BE shift right by n bytes
      }
      rot[n] = _mm_load_si128(reinterpret_cast<const __m128i*>(r));
      shl[n] = _mm_load_si128(reinterpret_cast<const __m128i*>(l));
      shr[n] = _mm_load_si128(reinterpret_cast<const __m128i*>(s));
    }
  }
};
inline const ByteMasks g_byte_masks;

inline v128 rotqby(const v128& v, u32 n) {
  v128 r;
  r.vi = _mm_shuffle_epi8(v.vi, g_byte_masks.rot[n & 15]);
  return r;
}
inline v128 shlqby(const v128& v, u32 n) {  // n in 0..31 bytes
  v128 r;
  r.vi = n >= 16 ? _mm_setzero_si128() : _mm_shuffle_epi8(v.vi, g_byte_masks.shl[n]);
  return r;
}
inline v128 shrqby(const v128& v, u32 n) {  // n in 0..31 bytes
  v128 r;
  r.vi = n >= 16 ? _mm_setzero_si128() : _mm_shuffle_epi8(v.vi, g_byte_masks.shr[n]);
  return r;
}

inline __m128i rev_mask() { return _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15); }

inline v128 load_ls(rt::spu::Thread& t, u32 addr) {
  v128 r;
  r.vi = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(t.ls + (addr & 0x3fff0))), rev_mask());
  return r;
}
extern u32 g_lswatch_lo, g_lswatch_hi;  // W1 diag (round 13): ACVD_LS_WATCH=lo:hi (hex), defined in runtime/spu/spu_interp.cpp
void lswatch_hit(rt::spu::Thread& t, u32 addr, const v128& v);
// Recompiled code defines SPU_NO_LSWATCH (round 27): ACVD_LS_WATCH then covers the interpreter only. A
// call that takes the address of a cached register (lswatch_hit's reference) let g[] escape, so the
// compiler kept every chunk's 128 registers in a 2 KiB stack array instead of host registers.
inline void store_ls(rt::spu::Thread& t, u32 addr, const v128& v) {
  addr &= 0x3fff0;
#ifndef SPU_NO_LSWATCH
  if (__builtin_expect(g_lswatch_hi != 0, 0) && addr + 16 > g_lswatch_lo && addr < g_lswatch_hi) {
    const v128 copy = v;
    lswatch_hit(t, addr, copy);
  }
#endif
  const __m128i bytes = _mm_shuffle_epi8(v.vi, rev_mask());
  if (__builtin_expect(t.code_map[addr >> 7], 0)) {  // a line with cached code lookups
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(t.ls + addr)), bytes)) != 0xffff)
      rt::spu::invalidate_code_line(t, addr >> 7, addr, addr + 16);  // the store changes it
  }
  _mm_storeu_si128(reinterpret_cast<__m128i*>(t.ls + addr), bytes);
}

// shufb: per BE result byte, control c selects a byte of a||b (c & 0x1F) or a constant
// (10xxxxxx -> 0x00, 110xxxxx -> 0xFF, 111xxxxx -> 0x80).
// Round 28: 9 ops instead of 16. c ^ 0x0F is the host byte index and keeps bit 7, so pshufb already
// gives 0 for every constant byte; bit 4 (a or b) is moved to bit 7 for blendv by a 16-bit shift
// (bits shifted in from the neighbour byte land in bits 0-2); the constants come from a nibble table.
inline v128 shufb(const v128& a, const v128& b, const v128& c) {
  const __m128i cc = c.vi;
  const __m128i idx = _mm_xor_si128(cc, _mm_set1_epi8(0x0F));
  const __m128i lut = _mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, char(0xFF), char(0xFF), char(0x80), char(0x80));
  const __m128i special = _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(cc, 4), _mm_set1_epi8(0x0F)));
  v128 out;
#ifdef __AVX512VBMI__
  // AVX-512 VBMI: one vpermi2b selects from a||b (bit 4 of idx picks b; low nibble reversed for host
  // byte order), masked to zero where the control byte has bit 7 set (constant result).
  const __mmask16 keep = (__mmask16)~_mm_movepi8_mask(cc);
  const __m128i r = _mm_maskz_permutex2var_epi8(keep, a.vi, idx, b.vi);
  out.vi = _mm_or_si128(r, special);
#else
  const __m128i va = _mm_shuffle_epi8(a.vi, idx), vb = _mm_shuffle_epi8(b.vi, idx);
  const __m128i r = _mm_blendv_epi8(va, vb, _mm_slli_epi16(cc, 3));
  out.vi = _mm_or_si128(r, special);
#endif
  return out;
}

// Insertion controls for cbd/chd/cwd/cdd (BE byte offset, element size 1/2/4/8).
struct InsertTable {
  v128 v[4][16];
  InsertTable() {
    const u32 sizes[4] = {1, 2, 4, 8};
    for (int s = 0; s < 4; ++s)
      for (u32 off = 0; off < 16; ++off) {
        v128 r;
        for (int i = 0; i < 16; ++i) r.u8x[15 - i] = u8(0x10 + i);
        u32 n = sizes[s];
        if (off + n <= 16)
          for (u32 k = 0; k < n; ++k) r.u8x[15 - (off + k)] = u8(n == 1 ? 0x03 : n == 2 ? 0x02 + k : k);
        v[s][off] = r;
      }
  }
};
inline const InsertTable g_insert;
inline v128 insert_ctrl(u32 off, int size_index) { return g_insert.v[size_index][off & 15]; }

[[noreturn]] void halt(rt::spu::Thread& t, const char* why, u32 pc, u32 w);

template <typename F>
inline v128 map32(const v128& a, F f) {
  v128 r;
  for (int k = 0; k < 4; ++k) r.u32x[k] = f(a.u32x[k], k);
  return r;
}

// SPU single precision has no Inf/NaN: exponent 255 is an ordinary (extended-range) number and
// results saturate. On x86 the inputs go through xf() (exponent-255 lanes become +-FLT_MAX, sign
// kept), so x86 never sees Inf/NaN operands; add/mul/fma overflow already saturates to +-FLT_MAX
// under the RZ rounding mode the SPU threads run with, and the 1/0 of frest/frsqest is clamped by
// xf() on the result. Without this, Inf*0 / Inf-Inf made NaN that failed every compare (round 18).
inline __m128 xf(__m128 v) {
  const __m128 sign = _mm_set1_ps(-0.0f);
  // minps returns its second operand when the first is NaN: NaN and Inf magnitudes become FLT_MAX.
  const __m128 mag = _mm_min_ps(_mm_andnot_ps(sign, v), _mm_castsi128_ps(_mm_set1_epi32(0x7f7fffff)));
  return _mm_or_ps(mag, _mm_and_ps(sign, v));
}
// Any lane with exponent 255 (Inf/NaN).
inline bool nonfinite(__m128 v) {
#if defined(__AVX512DQ__) && defined(__AVX512VL__)
  // One vfpclassps + kortest: SNaN, QNaN, +Inf, -Inf (denormals are not exponent 255).
  return _mm_fpclass_ps_mask(v, 0x99) != 0;
#else
  const __m128i e = _mm_set1_epi32(0x7f800000);
  return !_mm_testz_si128(_mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(v), e), e), _mm_set1_epi32(-1));
#endif
}
// Exact powers of two for the convert instructions' scale (was std::ldexp: a library call per
// instruction, 5-7 % of the SPURS kernels in round 25). e < -126 gives 0 (a denormal scale is
// read as 0 under DAZ anyway); the callers' ranges never overflow (float e <= 100, double -82..173).
constexpr float pow2f(int e) { return e < -126 ? 0.0f : std::bit_cast<float>(u32(e + 127) << 23); }
constexpr double pow2d(int e) { return std::bit_cast<double>(u64(e + 1023) << 52); }
// Compare keys (exact for every SPU bit pattern): denormals count as 0, +0 == -0, sign-magnitude
// ordering mapped to two's complement.
inline __m128i fmag(__m128 v) {
  const __m128i m = _mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7fffffff));
  return _mm_and_si128(m, _mm_cmpgt_epi32(m, _mm_set1_epi32(0x007fffff)));
}
inline __m128i fkey(__m128 v) {
  const __m128i m = fmag(v), s = _mm_srai_epi32(_mm_castps_si128(v), 31);
  return _mm_sub_epi32(_mm_xor_si128(m, s), s);
}

// ---- round 28: vector forms of ops that were per-element loops (clang left several of them scalar:
// vpextrd/rorx/vpinsrd per element). Each is exact for every input; build/w1-harness/r28/optest compares
// them with the round-27 forms. Counts: element shifts give 0 (logical) or sign fill (arithmetic) for
// counts past the element width, which is what x86 psll/psrl/psra (and the AVX2 per-element forms)
// do for any count >= the width, so the SPU count masks map directly.
inline __m128i cnt(u32 n) { return _mm_cvtsi32_si128(int(n)); }
inline __m128i shl32(__m128i a, u32 n) { return _mm_sll_epi32(a, cnt(n & 0x3f)); }
inline __m128i rot32(__m128i a, u32 n) {
  n &= 31;  // n = 0: the right shift by 32 gives 0
  return _mm_or_si128(_mm_sll_epi32(a, cnt(n)), _mm_srl_epi32(a, cnt(32 - n)));
}
inline __m128i rotm32(__m128i a, u32 n) { return _mm_srl_epi32(a, cnt((0u - n) & 0x3f)); }
inline __m128i rotma32(__m128i a, u32 n) { return _mm_sra_epi32(a, cnt((0u - n) & 0x3f)); }
inline __m128i shl16(__m128i a, u32 n) { return _mm_sll_epi16(a, cnt(n & 0x1f)); }
inline __m128i rot16(__m128i a, u32 n) {
  n &= 15;
  return _mm_or_si128(_mm_sll_epi16(a, cnt(n)), _mm_srl_epi16(a, cnt(16 - n)));
}
inline __m128i rotm16(__m128i a, u32 n) { return _mm_srl_epi16(a, cnt((0u - n) & 0x1f)); }
inline __m128i rotma16(__m128i a, u32 n) { return _mm_sra_epi16(a, cnt((0u - n) & 0x1f)); }
// Per-element counts (register forms).
inline __m128i shlv32(__m128i a, __m128i b) { return _mm_sllv_epi32(a, _mm_and_si128(b, _mm_set1_epi32(0x3f))); }
inline __m128i rotv32(__m128i a, __m128i b) {
  const __m128i n = _mm_and_si128(b, _mm_set1_epi32(31));
  return _mm_or_si128(_mm_sllv_epi32(a, n), _mm_srlv_epi32(a, _mm_sub_epi32(_mm_set1_epi32(32), n)));
}
inline __m128i rotmv32(__m128i a, __m128i b) {
  return _mm_srlv_epi32(a, _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), b), _mm_set1_epi32(0x3f)));
}
inline __m128i rotmav32(__m128i a, __m128i b) {
  return _mm_srav_epi32(a, _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), b), _mm_set1_epi32(0x3f)));
}
// 16-bit per-element counts: AVX2 has no per-halfword shifts, so each half of a word is shifted as a
// 32-bit lane (counts up to 31 move every bit past bit 15 / out of the lane) and masked.
inline __m128i lo16(__m128i v) { return _mm_and_si128(v, _mm_set1_epi32(0xffff)); }
inline __m128i hi16(__m128i v) { return _mm_srli_epi32(v, 16); }
inline __m128i join16(__m128i lo, __m128i hi) { return _mm_or_si128(lo16(lo), _mm_slli_epi32(hi, 16)); }
inline __m128i shlv16(__m128i a, __m128i b) {
  const __m128i m = _mm_set1_epi32(0x1f);
  return join16(_mm_sllv_epi32(lo16(a), _mm_and_si128(b, m)), _mm_sllv_epi32(hi16(a), _mm_and_si128(hi16(b), m)));
}
inline __m128i rotv16(__m128i a, __m128i b) {
  const __m128i m = _mm_set1_epi32(0xf), w = _mm_set1_epi32(16);
  const __m128i nl = _mm_and_si128(b, m), nh = _mm_and_si128(hi16(b), m);
  const __m128i al = lo16(a), ah = hi16(a);
  const __m128i rl = _mm_or_si128(_mm_sllv_epi32(al, nl), _mm_srlv_epi32(al, _mm_sub_epi32(w, nl)));
  const __m128i rh = _mm_or_si128(_mm_sllv_epi32(ah, nh), _mm_srlv_epi32(ah, _mm_sub_epi32(w, nh)));
  return join16(rl, rh);
}
inline __m128i rotmv16(__m128i a, __m128i b) {
  const __m128i m = _mm_set1_epi32(0x1f), z = _mm_setzero_si128();
  const __m128i nl = _mm_and_si128(_mm_sub_epi32(z, b), m), nh = _mm_and_si128(_mm_sub_epi32(z, hi16(b)), m);
  return join16(_mm_srlv_epi32(lo16(a), nl), _mm_srlv_epi32(hi16(a), nh));
}
inline __m128i rotmav16(__m128i a, __m128i b) {
  const __m128i m = _mm_set1_epi32(0x1f), z = _mm_setzero_si128();
  const __m128i nl = _mm_and_si128(_mm_sub_epi32(z, b), m), nh = _mm_and_si128(_mm_sub_epi32(z, hi16(b)), m);
  // sign-extended halves as 32-bit lanes; arithmetic shifts by up to 31 fill with the sign
  const __m128i al = _mm_srai_epi32(_mm_slli_epi32(a, 16), 16), ah = _mm_srai_epi32(a, 16);
  return join16(_mm_srav_epi32(al, nl), _mm_srav_epi32(ah, nh));
}
// Carry out of a + b + cin (cin per lane 0/1, already added into sum): bit 31 of (a&b) | ((a|b) & ~sum).
inline __m128i carry32(__m128i a, __m128i b, __m128i sum) {
  return _mm_srli_epi32(_mm_or_si128(_mm_and_si128(a, b), _mm_andnot_si128(sum, _mm_or_si128(a, b))), 31);
}
inline __m128i ones32() { return _mm_set1_epi32(-1); }
// Form select masks: host element j takes bit j of the mask (BE element 0 = the mask's MSB).
inline __m128i fsmb(u32 m) {
  const __m128i v = _mm_shuffle_epi8(_mm_cvtsi32_si128(int(m)), _mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1));
  const __m128i bits = _mm_setr_epi8(1, 2, 4, 8, 16, 32, 64, char(128), 1, 2, 4, 8, 16, 32, 64, char(128));
  return _mm_cmpeq_epi8(_mm_and_si128(v, bits), bits);
}
inline __m128i fsmh(u32 m) {
  const __m128i bits = _mm_setr_epi16(1, 2, 4, 8, 16, 32, 64, 128);
  return _mm_cmpeq_epi16(_mm_and_si128(_mm_set1_epi16(int16_t(m)), bits), bits);
}
inline __m128i fsm(u32 m) {
  const __m128i bits = _mm_setr_epi32(1, 2, 4, 8);
  return _mm_cmpeq_epi32(_mm_and_si128(_mm_set1_epi32(int(m)), bits), bits);
}
inline __m128i cntb(__m128i a) {
  const __m128i lut = _mm_setr_epi8(0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4), lo = _mm_set1_epi8(0x0f);
  return _mm_add_epi8(_mm_shuffle_epi8(lut, _mm_and_si128(a, lo)), _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(a, 4), lo)));
}
inline __m128i sum4b(__m128i a) { return _mm_madd_epi16(_mm_maddubs_epi16(a, _mm_set1_epi8(1)), _mm_set1_epi16(1)); }
// u32 -> float with one rounding (MXCSR mode), as float(u32) does via a 64-bit cvtsi2ss: both 16-bit
// halves convert exactly, hi * 65536 is exact, the add rounds the exact sum once.
inline __m128 u32_to_ps(__m128i a) {
  const __m128 hi = _mm_mul_ps(_mm_cvtepi32_ps(_mm_srli_epi32(a, 16)), _mm_set1_ps(65536.0f));
  return _mm_add_ps(hi, _mm_cvtepi32_ps(_mm_and_si128(a, _mm_set1_epi32(0xffff))));
}
// cflts/cfltu: x = double(f) * 2^s (exact), saturated to s32/u32, NaN by sign, truncated.
inline __m128i cflts(__m128 f, double sc) {
  const __m256d x = _mm256_mul_pd(_mm256_cvtps_pd(f), _mm256_set1_pd(sc));
  const __m128i r = _mm256_cvttpd_epi32(x);  // INT32_MIN for NaN and out-of-range
  // INT32_MIN with the sign bit of x clear (x >= 2^31 or +NaN) -> INT32_MAX; the sign of x is that of f
  const __m128i fix = _mm_andnot_si128(_mm_srai_epi32(_mm_castps_si128(f), 31), _mm_cmpeq_epi32(r, _mm_set1_epi32(INT32_MIN)));
  return _mm_xor_si128(r, fix);
}
inline __m128i cfltu(__m128 f, double sc) {
  const __m256d x = _mm256_mul_pd(_mm256_cvtps_pd(f), _mm256_set1_pd(sc));
  // x is NaN exactly when f is (the scale is a finite power of two); +NaN -> UINT32_MAX
  const __m128i posnan = _mm_andnot_si128(_mm_srai_epi32(_mm_castps_si128(f), 31), _mm_castps_si128(_mm_cmpunord_ps(f, f)));
  // maxpd returns its second operand (0) for NaN; then [0, 2^32-1], floor (= truncation for x >= 0)
  const __m256d c = _mm256_floor_pd(_mm256_min_pd(_mm256_max_pd(x, _mm256_setzero_pd()), _mm256_set1_pd(4294967295.0)));
  const __m128i r = _mm_add_epi32(_mm256_cvttpd_epi32(_mm256_sub_pd(c, _mm256_set1_pd(2147483648.0))), _mm_set1_epi32(INT32_MIN));
  return _mm_or_si128(r, posnan);
}


// Extended-range (SPU xfloat) helpers used by the native Edge geometry path and its selftest.
inline double xf_dec(u32 b) {
  const u32 e = (b >> 23) & 0xff;
  if (e == 0) return 0.0;
  const u64 d = (u64(b >> 31) << 63) | (u64(e - 127 + 1023) << 52) | (u64(b & 0x7fffff) << 29);
  double r;
  std::memcpy(&r, &d, 8);
  return r;
}
inline u32 xf_enc(double v) {
  u64 d;
  std::memcpy(&d, &v, 8);
  const u32 s = u32(d >> 63) << 31;
  const int e = int((d >> 52) & 0x7ff) - 1023 + 127;
  if (e >= 256) return s | 0x7fffffffu;
  if (e <= 0) return 0;
  return s | (u32(e) << 23) | u32((d >> 29) & 0x7fffff);
}
// op: 0 a+b, 1 a-b, 2 a*b, 3 a*b+c, 4 a*b-c, 5 c-a*b.
[[gnu::noinline]] inline __m128 xf_slow(int op, __m128 a, __m128 b, __m128 c, __m128 r) {
  v128 va, vb, vc, vr;
  va.vf = a, vb.vf = b, vc.vf = c, vr.vf = r;
  for (int k = 0; k < 4; ++k) {
    const auto big = [](u32 x) { return (x & 0x7f800000u) == 0x7f800000u; };
    if (!big(va.u32x[k]) && !big(vb.u32x[k]) && !big(vc.u32x[k]) && !big(vr.u32x[k])) continue;
    const double x = xf_dec(va.u32x[k]), y = xf_dec(vb.u32x[k]), z = xf_dec(vc.u32x[k]);
    const double v = op == 0 ? x + y : op == 1 ? x - y : op == 2 ? x * y : op == 3 ? x * y + z : op == 4 ? x * y - z : z - x * y;
    vr.u32x[k] = xf_enc(v);
  }
  return vr.vf;
}
inline __m128 xf_fix(int op, __m128 a, __m128 b, __m128 c, __m128 r) {
  const __m128i e = _mm_set1_epi32(0x7f800000);
  const auto big = [&](__m128 x) { return _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(x), e), e); };
  const __m128i m = _mm_or_si128(_mm_or_si128(big(a), big(b)), _mm_or_si128(big(c), big(r)));
  if (__builtin_expect(_mm_movemask_epi8(m) == 0, 1)) return r;
  return xf_slow(op, a, b, c, r);
}
inline __m128i xf_mag(__m128 x) {
  const __m128i b = _mm_castps_si128(x);
  const __m128i z = _mm_cmpeq_epi32(_mm_and_si128(b, _mm_set1_epi32(0x7f800000)), _mm_setzero_si128());
  return _mm_andnot_si128(z, _mm_and_si128(b, _mm_set1_epi32(0x7fffffff)));
}
inline __m128i xf_key(__m128 x) {
  const __m128i n = _mm_srai_epi32(_mm_castps_si128(x), 31);
  return _mm_sub_epi32(_mm_xor_si128(xf_mag(x), n), n);
}

}  // namespace spu::ops

inline constexpr unsigned __int128 spu_xclean_ = 0;  // see SPU_XF

// ---- per-instruction semantics ----
#define SPU_PREF(r) (::spu::ops::pref(g[r]))
#define SPU_SET(r, expr) (g[r] = (expr))

#define SPU_OP_SELB g[rrr_t].vi = _mm_or_si128(_mm_andnot_si128(g[rrr_c].vi, g[ra].vi), _mm_and_si128(g[rrr_c].vi, g[rb].vi))
#define SPU_OP_SHUFB g[rrr_t] = ::spu::ops::shufb(g[ra], g[rb], g[rrr_c])
// mpy family (round 28): pmaddwd with one operand's other halfword zeroed is the signed 16x16 product.
#define SPU_OP_MPYA \
  g[rrr_t].vi = _mm_add_epi32(_mm_madd_epi16(::spu::ops::lo16(g[ra].vi), g[rb].vi), g[rrr_c].vi)
// Round 28: recompiled code may declare a local `spu_xclean_` (bit r set = register r holds the result
// of a float op of this chunk on every path, so it is finite and not denormal and xf() is the
// identity on it: spurecomp's xclean analysis). Everywhere else the global 0 applies.
#define SPU_XF(r) (((spu_xclean_ >> (r)) & 1) ? g[r].vf : ::spu::ops::xf(g[r].vf))
// fa/fs/fm/fma/fms/fnms (round 28): the operation runs on the raw operands first. Under RZ (overflow
// saturates) a lane's result has exponent 255 (Inf/NaN) exactly when one of that lane's operands has,
// and on operands without exponent 255 xf() changes nothing the operation can see (denormals are read
// as 0 under DAZ either way). So a result without exponent-255 lanes is the xf() result; otherwise the
// op is redone on xf() operands. Operands all known clean (spu_xclean_) skip the check.
#define SPU_FOP2(dst, OP, a, b)                                                                            \
  {                                                                                                        \
    __m128 r_;                                                                                             \
    if (((spu_xclean_ >> (a)) & (spu_xclean_ >> (b)) & 1) != 0) {                                          \
      r_ = OP(g[a].vf, g[b].vf);                                                                           \
    } else {                                                                                               \
      r_ = OP(g[a].vf, g[b].vf);                                                                           \
      if (__builtin_expect(::spu::ops::nonfinite(r_), 0)) r_ = OP(SPU_XF(a), SPU_XF(b));                   \
    }                                                                                                      \
    g[dst].vf = r_;                                                                                        \
  }
#define SPU_FOP3(dst, OP, a, b, c)                                                                         \
  {                                                                                                        \
    __m128 r_;                                                                                             \
    if (((spu_xclean_ >> (a)) & (spu_xclean_ >> (b)) & (spu_xclean_ >> (c)) & 1) != 0) {                   \
      r_ = OP(g[a].vf, g[b].vf, g[c].vf);                                                                  \
    } else {                                                                                               \
      r_ = OP(g[a].vf, g[b].vf, g[c].vf);                                                                  \
      if (__builtin_expect(::spu::ops::nonfinite(r_), 0)) r_ = OP(SPU_XF(a), SPU_XF(b), SPU_XF(c));        \
    }                                                                                                      \
    g[dst].vf = r_;                                                                                        \
  }
#define SPU_OP_FMA SPU_FOP3(rrr_t, _mm_fmadd_ps, ra, rb, rrr_c)
#define SPU_OP_FMS SPU_FOP3(rrr_t, _mm_fmsub_ps, ra, rb, rrr_c)
#define SPU_OP_FNMS SPU_FOP3(rrr_t, _mm_fnmadd_ps, ra, rb, rrr_c)

#define SPU_OP_ILA g[rt] = ::spu::ops::splat32(i18)
#define SPU_OP_IL g[rt] = ::spu::ops::splat32(u32(s16))
#define SPU_OP_ILH g[rt].vi = _mm_set1_epi16(int16_t(i16))
#define SPU_OP_ILHU g[rt] = ::spu::ops::splat32(i16 << 16)
#define SPU_OP_IOHL g[rt].vi = _mm_or_si128(g[rt].vi, _mm_set1_epi32(s32(i16)))
#define SPU_OP_FSMBI g[rt].vi = ::spu::ops::fsmb(i16)
#define SPU_OP_HBRA
#define SPU_OP_HBRR
#define SPU_OP_HBR
#define SPU_OP_LNOP
#define SPU_OP_NOP
#define SPU_OP_SYNC std::atomic_thread_fence(std::memory_order_seq_cst)
#define SPU_OP_DSYNC std::atomic_thread_fence(std::memory_order_seq_cst)

#define SPU_OP_LQD g[rt] = ::spu::ops::load_ls(t, SPU_PREF(ra) + u32(i10 << 4))
#define SPU_OP_LQX g[rt] = ::spu::ops::load_ls(t, SPU_PREF(ra) + SPU_PREF(rb))
#define SPU_OP_LQA g[rt] = ::spu::ops::load_ls(t, u32(s16 << 2))
#define SPU_OP_LQR g[rt] = ::spu::ops::load_ls(t, pc + u32(s16 << 2))
#define SPU_OP_STQD ::spu::ops::store_ls(t, SPU_PREF(ra) + u32(i10 << 4), g[rt])
#define SPU_OP_STQX ::spu::ops::store_ls(t, SPU_PREF(ra) + SPU_PREF(rb), g[rt])
#define SPU_OP_STQA ::spu::ops::store_ls(t, u32(s16 << 2), g[rt])
#define SPU_OP_STQR ::spu::ops::store_ls(t, pc + u32(s16 << 2), g[rt])
#define SPU_OP_CBD g[rt] = ::spu::ops::insert_ctrl((SPU_PREF(ra) + u32(i7)) & 0xF, 0)
#define SPU_OP_CHD g[rt] = ::spu::ops::insert_ctrl((SPU_PREF(ra) + u32(i7)) & 0xE, 1)
#define SPU_OP_CWD g[rt] = ::spu::ops::insert_ctrl((SPU_PREF(ra) + u32(i7)) & 0xC, 2)
#define SPU_OP_CDD g[rt] = ::spu::ops::insert_ctrl((SPU_PREF(ra) + u32(i7)) & 0x8, 3)
#define SPU_OP_CBX g[rt] = ::spu::ops::insert_ctrl((SPU_PREF(ra) + SPU_PREF(rb)) & 0xF, 0)
#define SPU_OP_CHX g[rt] = ::spu::ops::insert_ctrl((SPU_PREF(ra) + SPU_PREF(rb)) & 0xE, 1)
#define SPU_OP_CWX g[rt] = ::spu::ops::insert_ctrl((SPU_PREF(ra) + SPU_PREF(rb)) & 0xC, 2)
#define SPU_OP_CDX g[rt] = ::spu::ops::insert_ctrl((SPU_PREF(ra) + SPU_PREF(rb)) & 0x8, 3)

#define SPU_OP_A g[rt].vi = _mm_add_epi32(g[ra].vi, g[rb].vi)
#define SPU_OP_AH g[rt].vi = _mm_add_epi16(g[ra].vi, g[rb].vi)
#define SPU_OP_AI g[rt].vi = _mm_add_epi32(g[ra].vi, _mm_set1_epi32(i10))
#define SPU_OP_AHI g[rt].vi = _mm_add_epi16(g[ra].vi, _mm_set1_epi16(int16_t(i10)))
#define SPU_OP_SF g[rt].vi = _mm_sub_epi32(g[rb].vi, g[ra].vi)
#define SPU_OP_SFH g[rt].vi = _mm_sub_epi16(g[rb].vi, g[ra].vi)
#define SPU_OP_SFI g[rt].vi = _mm_sub_epi32(_mm_set1_epi32(i10), g[ra].vi)
#define SPU_OP_SFHI g[rt].vi = _mm_sub_epi16(_mm_set1_epi16(int16_t(i10)), g[ra].vi)
#define SPU_LOOP4(expr)                          \
  {                                              \
    ppu::v128 r_;                                \
    for (int k = 0; k < 4; ++k) r_.u32x[k] = (expr); \
    g[rt] = r_;                                  \
  }
#define SPU_LOOP4S(expr)                         \
  {                                              \
    ppu::v128 r_;                                \
    for (int k = 0; k < 4; ++k) r_.s32x[k] = (expr); \
    g[rt] = r_;                                  \
  }
// Carry/borrow (round 28, vector): borrow-free b - a - (1 - cin) is the carry out of b + ~a + cin.
#define SPU_OP_CG \
  g[rt].vi = ::spu::ops::carry32(g[ra].vi, g[rb].vi, _mm_add_epi32(g[ra].vi, g[rb].vi))
#define SPU_OP_BG \
  g[rt].vi = _mm_srli_epi32(_mm_cmpeq_epi32(_mm_max_epu32(g[rb].vi, g[ra].vi), g[rb].vi), 31)
#define SPU_OP_ADDX \
  g[rt].vi = _mm_add_epi32(_mm_add_epi32(g[ra].vi, g[rb].vi), _mm_and_si128(g[rt].vi, _mm_set1_epi32(1)))
#define SPU_OP_SFX                                                                                       \
  g[rt].vi = _mm_add_epi32(_mm_add_epi32(g[rb].vi, _mm_xor_si128(g[ra].vi, ::spu::ops::ones32())),        \
                           _mm_and_si128(g[rt].vi, _mm_set1_epi32(1)))
#define SPU_OP_CGX                                                                                       \
  g[rt].vi = ::spu::ops::carry32(                                                                        \
      g[ra].vi, g[rb].vi,                                                                                \
      _mm_add_epi32(_mm_add_epi32(g[ra].vi, g[rb].vi), _mm_and_si128(g[rt].vi, _mm_set1_epi32(1))))
#define SPU_OP_BGX                                                                                       \
  {                                                                                                      \
    const __m128i na_ = _mm_xor_si128(g[ra].vi, ::spu::ops::ones32());                                   \
    g[rt].vi = ::spu::ops::carry32(                                                                      \
        g[rb].vi, na_, _mm_add_epi32(_mm_add_epi32(g[rb].vi, na_), _mm_and_si128(g[rt].vi, _mm_set1_epi32(1)))); \
  }
#define SPU_OP_MPY g[rt].vi = _mm_madd_epi16(::spu::ops::lo16(g[ra].vi), g[rb].vi)
#define SPU_OP_MPYU g[rt].vi = _mm_mullo_epi32(::spu::ops::lo16(g[ra].vi), ::spu::ops::lo16(g[rb].vi))
#define SPU_OP_MPYI g[rt].vi = _mm_madd_epi16(g[ra].vi, _mm_set1_epi32(i10 & 0xffff))
#define SPU_OP_MPYUI g[rt].vi = _mm_mullo_epi32(::spu::ops::lo16(g[ra].vi), _mm_set1_epi32(i10 & 0xffff))
#define SPU_OP_MPYH \
  g[rt].vi = _mm_slli_epi32(_mm_mullo_epi16(::spu::ops::hi16(g[ra].vi), g[rb].vi), 16)
#define SPU_OP_MPYS g[rt].vi = _mm_srai_epi32(_mm_madd_epi16(::spu::ops::lo16(g[ra].vi), g[rb].vi), 16)
#define SPU_OP_MPYHH \
  g[rt].vi = _mm_madd_epi16(_mm_andnot_si128(_mm_set1_epi32(0xffff), g[ra].vi), g[rb].vi)
#define SPU_OP_MPYHHU g[rt].vi = _mm_mullo_epi32(::spu::ops::hi16(g[ra].vi), ::spu::ops::hi16(g[rb].vi))
#define SPU_OP_MPYHHA \
  g[rt].vi = _mm_add_epi32(g[rt].vi, _mm_madd_epi16(_mm_andnot_si128(_mm_set1_epi32(0xffff), g[ra].vi), g[rb].vi))
#define SPU_OP_MPYHHAU \
  g[rt].vi = _mm_add_epi32(g[rt].vi, _mm_mullo_epi32(::spu::ops::hi16(g[ra].vi), ::spu::ops::hi16(g[rb].vi)))
#define SPU_OP_CLZ SPU_LOOP4(g[ra].u32x[k] ? u32(__builtin_clz(g[ra].u32x[k])) : 32u)
#define SPU_OP_CNTB g[rt].vi = ::spu::ops::cntb(g[ra].vi)
#define SPU_OP_FSMB g[rt].vi = ::spu::ops::fsmb(SPU_PREF(ra) & 0xffff)
#define SPU_OP_FSMH g[rt].vi = ::spu::ops::fsmh(SPU_PREF(ra) & 0xff)
#define SPU_OP_FSM g[rt].vi = ::spu::ops::fsm(SPU_PREF(ra) & 0xf)
#define SPU_OP_GBB                                                                        \
  {                                                                                       \
    /* LSB of host byte k (BE byte 15-k) -> bit k: BE byte 0 lands in bit 15 */           \
    u32 m_ = u32(_mm_movemask_epi8(_mm_slli_epi16(g[ra].vi, 7))) & 0xffff;                 \
    g[rt] = ::spu::ops::scalar(m_);                                                       \
  }
// gbh/gb: bit j of the result = LSB of host element j (packsswb keeps 0x8000 -> 0x80).
#define SPU_OP_GBH \
  g[rt] = ::spu::ops::scalar(u32(_mm_movemask_epi8(_mm_packs_epi16(_mm_slli_epi16(g[ra].vi, 15), _mm_setzero_si128()))))
#define SPU_OP_GB g[rt] = ::spu::ops::scalar(u32(_mm_movemask_ps(_mm_castsi128_ps(_mm_slli_epi32(g[ra].vi, 31)))))
#define SPU_OP_AVGB g[rt].vi = _mm_avg_epu8(g[ra].vi, g[rb].vi)
#define SPU_OP_ABSDB g[rt].vi = _mm_sub_epi8(_mm_max_epu8(g[ra].vi, g[rb].vi), _mm_min_epu8(g[ra].vi, g[rb].vi))
#define SPU_OP_SUMB \
  g[rt].vi = _mm_or_si128(_mm_slli_epi32(::spu::ops::sum4b(g[rb].vi), 16), ::spu::ops::sum4b(g[ra].vi))
#define SPU_OP_XSBH g[rt].vi = _mm_srai_epi16(_mm_slli_epi16(g[ra].vi, 8), 8)
#define SPU_OP_XSHW g[rt].vi = _mm_srai_epi32(_mm_slli_epi32(g[ra].vi, 16), 16)
// xswd: host u64 k = sign-extended host u32 2k (sign word copied into lane 2k+1)
#define SPU_OP_XSWD \
  g[rt].vi = _mm_blend_epi32(g[ra].vi, _mm_shuffle_epi32(_mm_srai_epi32(g[ra].vi, 31), 0xa0), 0xa)

#define SPU_OP_AND g[rt].vi = _mm_and_si128(g[ra].vi, g[rb].vi)
#define SPU_OP_ANDC g[rt].vi = _mm_andnot_si128(g[rb].vi, g[ra].vi)
#define SPU_OP_OR g[rt].vi = _mm_or_si128(g[ra].vi, g[rb].vi)
#define SPU_OP_ORC g[rt].vi = _mm_or_si128(g[ra].vi, _mm_xor_si128(g[rb].vi, _mm_set1_epi32(-1)))
#define SPU_OP_XOR g[rt].vi = _mm_xor_si128(g[ra].vi, g[rb].vi)
#define SPU_OP_NAND g[rt].vi = _mm_xor_si128(_mm_and_si128(g[ra].vi, g[rb].vi), _mm_set1_epi32(-1))
#define SPU_OP_NOR g[rt].vi = _mm_xor_si128(_mm_or_si128(g[ra].vi, g[rb].vi), _mm_set1_epi32(-1))
#define SPU_OP_EQV g[rt].vi = _mm_xor_si128(_mm_xor_si128(g[ra].vi, g[rb].vi), _mm_set1_epi32(-1))
#define SPU_OP_ORX \
  g[rt] = ::spu::ops::scalar(g[ra].u32x[0] | g[ra].u32x[1] | g[ra].u32x[2] | g[ra].u32x[3])
#define SPU_OP_ANDI g[rt].vi = _mm_and_si128(g[ra].vi, _mm_set1_epi32(i10))
#define SPU_OP_ANDHI g[rt].vi = _mm_and_si128(g[ra].vi, _mm_set1_epi16(int16_t(i10)))
#define SPU_OP_ANDBI g[rt].vi = _mm_and_si128(g[ra].vi, _mm_set1_epi8(s8(i10)))
#define SPU_OP_ORI g[rt].vi = _mm_or_si128(g[ra].vi, _mm_set1_epi32(i10))
#define SPU_OP_ORHI g[rt].vi = _mm_or_si128(g[ra].vi, _mm_set1_epi16(int16_t(i10)))
#define SPU_OP_ORBI g[rt].vi = _mm_or_si128(g[ra].vi, _mm_set1_epi8(s8(i10)))
#define SPU_OP_XORI g[rt].vi = _mm_xor_si128(g[ra].vi, _mm_set1_epi32(i10))
#define SPU_OP_XORHI g[rt].vi = _mm_xor_si128(g[ra].vi, _mm_set1_epi16(int16_t(i10)))
#define SPU_OP_XORBI g[rt].vi = _mm_xor_si128(g[ra].vi, _mm_set1_epi8(s8(i10)))

// Element shifts/rotates: count from rb elements (register form) or i7 (immediate form).
// Round 28: vector forms (were per-element loops; ROTI/ROTMI compiled to vpextrd + rorx + vpinsrd).
#define SPU_OP_SHL g[rt].vi = ::spu::ops::shlv32(g[ra].vi, g[rb].vi)
#define SPU_OP_SHLI g[rt].vi = ::spu::ops::shl32(g[ra].vi, u32(i7))
#define SPU_OP_SHLH g[rt].vi = ::spu::ops::shlv16(g[ra].vi, g[rb].vi)
#define SPU_OP_SHLHI g[rt].vi = ::spu::ops::shl16(g[ra].vi, u32(i7))
#define SPU_OP_ROT g[rt].vi = ::spu::ops::rotv32(g[ra].vi, g[rb].vi)
#define SPU_OP_ROTI g[rt].vi = ::spu::ops::rot32(g[ra].vi, u32(i7))
#define SPU_OP_ROTH g[rt].vi = ::spu::ops::rotv16(g[ra].vi, g[rb].vi)
#define SPU_OP_ROTHI g[rt].vi = ::spu::ops::rot16(g[ra].vi, u32(i7))
#define SPU_OP_ROTM g[rt].vi = ::spu::ops::rotmv32(g[ra].vi, g[rb].vi)
#define SPU_OP_ROTMI g[rt].vi = ::spu::ops::rotm32(g[ra].vi, u32(i7))
#define SPU_OP_ROTHM g[rt].vi = ::spu::ops::rotmv16(g[ra].vi, g[rb].vi)
#define SPU_OP_ROTHMI g[rt].vi = ::spu::ops::rotm16(g[ra].vi, u32(i7))
#define SPU_OP_ROTMA g[rt].vi = ::spu::ops::rotmav32(g[ra].vi, g[rb].vi)
#define SPU_OP_ROTMAI g[rt].vi = ::spu::ops::rotma32(g[ra].vi, u32(i7))
#define SPU_OP_ROTMAH g[rt].vi = ::spu::ops::rotmav16(g[ra].vi, g[rb].vi)
#define SPU_OP_ROTMAHI g[rt].vi = ::spu::ops::rotma16(g[ra].vi, u32(i7))

// Quadword shifts/rotates.
#define SPU_OP_ROTQBY g[rt] = ::spu::ops::rotqby(g[ra], SPU_PREF(rb) & 0xf)
#define SPU_OP_ROTQBYI g[rt] = ::spu::ops::rotqby(g[ra], u32(i7) & 0xf)
#define SPU_OP_ROTQBYBI g[rt] = ::spu::ops::rotqby(g[ra], (SPU_PREF(rb) >> 3) & 0xf)
#define SPU_OP_ROTQBI g[rt] = ::spu::ops::rotl128_bits(g[ra], SPU_PREF(rb) & 7)
#define SPU_OP_ROTQBII g[rt] = ::spu::ops::rotl128_bits(g[ra], u32(i7) & 7)
#define SPU_OP_SHLQBY g[rt] = ::spu::ops::shlqby(g[ra], SPU_PREF(rb) & 0x1f)
#define SPU_OP_SHLQBYI g[rt] = ::spu::ops::shlqby(g[ra], u32(i7) & 0x1f)
#define SPU_OP_SHLQBYBI g[rt] = ::spu::ops::shlqby(g[ra], (SPU_PREF(rb) >> 3) & 0x1f)
#define SPU_OP_SHLQBI g[rt] = ::spu::ops::shl128_bits(g[ra], SPU_PREF(rb) & 7)
#define SPU_OP_SHLQBII g[rt] = ::spu::ops::shl128_bits(g[ra], u32(i7) & 7)
#define SPU_OP_ROTQMBY g[rt] = ::spu::ops::shrqby(g[ra], (0u - SPU_PREF(rb)) & 0x1f)
#define SPU_OP_ROTQMBYI g[rt] = ::spu::ops::shrqby(g[ra], (0u - u32(i7)) & 0x1f)
#define SPU_OP_ROTQMBYBI g[rt] = ::spu::ops::shrqby(g[ra], (0u - (SPU_PREF(rb) >> 3)) & 0x1f)
#define SPU_OP_ROTQMBI g[rt] = ::spu::ops::shr128_bits(g[ra], (0u - SPU_PREF(rb)) & 7)
#define SPU_OP_ROTQMBII g[rt] = ::spu::ops::shr128_bits(g[ra], (0u - u32(i7)) & 7)

// Compares.
#define SPU_OP_CEQ g[rt].vi = _mm_cmpeq_epi32(g[ra].vi, g[rb].vi)
#define SPU_OP_CEQH g[rt].vi = _mm_cmpeq_epi16(g[ra].vi, g[rb].vi)
#define SPU_OP_CEQB g[rt].vi = _mm_cmpeq_epi8(g[ra].vi, g[rb].vi)
#define SPU_OP_CEQI g[rt].vi = _mm_cmpeq_epi32(g[ra].vi, _mm_set1_epi32(i10))
#define SPU_OP_CEQHI g[rt].vi = _mm_cmpeq_epi16(g[ra].vi, _mm_set1_epi16(int16_t(i10)))
#define SPU_OP_CEQBI g[rt].vi = _mm_cmpeq_epi8(g[ra].vi, _mm_set1_epi8(s8(i10)))
#define SPU_OP_CGT g[rt].vi = _mm_cmpgt_epi32(g[ra].vi, g[rb].vi)
#define SPU_OP_CGTH g[rt].vi = _mm_cmpgt_epi16(g[ra].vi, g[rb].vi)
#define SPU_OP_CGTB g[rt].vi = _mm_cmpgt_epi8(g[ra].vi, g[rb].vi)
#define SPU_OP_CGTI g[rt].vi = _mm_cmpgt_epi32(g[ra].vi, _mm_set1_epi32(i10))
#define SPU_OP_CGTHI g[rt].vi = _mm_cmpgt_epi16(g[ra].vi, _mm_set1_epi16(int16_t(i10)))
#define SPU_OP_CGTBI g[rt].vi = _mm_cmpgt_epi8(g[ra].vi, _mm_set1_epi8(s8(i10)))
#define SPU_CLGT(cmp, set1, x, y) g[rt].vi = cmp(_mm_xor_si128(x, set1), _mm_xor_si128(y, set1))
#define SPU_OP_CLGT SPU_CLGT(_mm_cmpgt_epi32, _mm_set1_epi32(INT32_MIN), g[ra].vi, g[rb].vi)
#define SPU_OP_CLGTH SPU_CLGT(_mm_cmpgt_epi16, _mm_set1_epi16(-32768), g[ra].vi, g[rb].vi)
#define SPU_OP_CLGTB SPU_CLGT(_mm_cmpgt_epi8, _mm_set1_epi8(-128), g[ra].vi, g[rb].vi)
#define SPU_OP_CLGTI SPU_CLGT(_mm_cmpgt_epi32, _mm_set1_epi32(INT32_MIN), g[ra].vi, _mm_set1_epi32(i10))
#define SPU_OP_CLGTHI SPU_CLGT(_mm_cmpgt_epi16, _mm_set1_epi16(-32768), g[ra].vi, _mm_set1_epi16(int16_t(i10)))
#define SPU_OP_CLGTBI SPU_CLGT(_mm_cmpgt_epi8, _mm_set1_epi8(-128), g[ra].vi, _mm_set1_epi8(s8(i10)))

// Halts (SPU threads treat a halt as a fatal emulation error).
#define SPU_OP_HEQ if (SPU_PREF(ra) == SPU_PREF(rb)) ::spu::ops::halt(t, "heq", pc, w)
#define SPU_OP_HGT if (s32(SPU_PREF(ra)) > s32(SPU_PREF(rb))) ::spu::ops::halt(t, "hgt", pc, w)
#define SPU_OP_HLGT if (SPU_PREF(ra) > SPU_PREF(rb)) ::spu::ops::halt(t, "hlgt", pc, w)
#define SPU_OP_HEQI if (s32(SPU_PREF(ra)) == i10) ::spu::ops::halt(t, "heqi", pc, w)
#define SPU_OP_HGTI if (s32(SPU_PREF(ra)) > i10) ::spu::ops::halt(t, "hgti", pc, w)
#define SPU_OP_HLGTI if (SPU_PREF(ra) > u32(i10)) ::spu::ops::halt(t, "hlgti", pc, w)

// Floating point (single precision runs under RZ + FTZ/DAZ set by the SPU host thread; SPU_XF
// maps exponent-255 operands to +-FLT_MAX, see xf()).
#define SPU_OP_FA SPU_FOP2(rt, _mm_add_ps, ra, rb)
#define SPU_OP_FS SPU_FOP2(rt, _mm_sub_ps, ra, rb)
#define SPU_OP_FM SPU_FOP2(rt, _mm_mul_ps, ra, rb)
// SPU frest/frsqest of 0 (or a denormal) give the maximum magnitude, not Inf.
#define SPU_OP_FREST g[rt].vf = ::spu::ops::xf(_mm_div_ps(_mm_set1_ps(1.0f), SPU_XF(ra)))
#define SPU_OP_FRSQEST \
  g[rt].vf = ::spu::ops::xf(_mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(_mm_andnot_ps(_mm_set1_ps(-0.0f), SPU_XF(ra)))))
#define SPU_OP_FI g[rt] = g[rb]  // frest/frsqest already return the refined value
#define SPU_OP_FCEQ g[rt].vi = _mm_cmpeq_epi32(::spu::ops::fkey(g[ra].vf), ::spu::ops::fkey(g[rb].vf))
#define SPU_OP_FCGT g[rt].vi = _mm_cmpgt_epi32(::spu::ops::fkey(g[ra].vf), ::spu::ops::fkey(g[rb].vf))
#define SPU_OP_FCMEQ g[rt].vi = _mm_cmpeq_epi32(::spu::ops::fmag(g[ra].vf), ::spu::ops::fmag(g[rb].vf))
#define SPU_OP_FCMGT g[rt].vi = _mm_cmpgt_epi32(::spu::ops::fmag(g[ra].vf), ::spu::ops::fmag(g[rb].vf))
// Round 28: vector forms (were per-element loops with scalar double/float converts).
#define SPU_OP_CFLTS g[rt].vi = ::spu::ops::cflts(g[ra].vf, ::spu::ops::pow2d(int(173 - ((w >> 14) & 0xff))))
#define SPU_OP_CFLTU g[rt].vi = ::spu::ops::cfltu(g[ra].vf, ::spu::ops::pow2d(int(173 - ((w >> 14) & 0xff))))
#define SPU_OP_CSFLT \
  g[rt].vf = _mm_mul_ps(_mm_cvtepi32_ps(g[ra].vi), _mm_set1_ps(::spu::ops::pow2f(int((w >> 14) & 0xff) - 155)))
#define SPU_OP_CUFLT \
  g[rt].vf = _mm_mul_ps(::spu::ops::u32_to_ps(g[ra].vi), _mm_set1_ps(::spu::ops::pow2f(int((w >> 14) & 0xff) - 155)))
#define SPU_PD(r) _mm_castsi128_pd(g[r].vi)
#define SPU_OP_DFA g[rt].vi = _mm_castpd_si128(_mm_add_pd(SPU_PD(ra), SPU_PD(rb)))
#define SPU_OP_DFS g[rt].vi = _mm_castpd_si128(_mm_sub_pd(SPU_PD(ra), SPU_PD(rb)))
#define SPU_OP_DFM g[rt].vi = _mm_castpd_si128(_mm_mul_pd(SPU_PD(ra), SPU_PD(rb)))
#define SPU_OP_DFMA g[rt].vi = _mm_castpd_si128(_mm_fmadd_pd(SPU_PD(ra), SPU_PD(rb), SPU_PD(rt)))
#define SPU_OP_DFMS g[rt].vi = _mm_castpd_si128(_mm_fmsub_pd(SPU_PD(ra), SPU_PD(rb), SPU_PD(rt)))
#define SPU_OP_DFNMS g[rt].vi = _mm_castpd_si128(_mm_fnmadd_pd(SPU_PD(ra), SPU_PD(rb), SPU_PD(rt)))
#define SPU_OP_DFNMA \
  g[rt].vi = _mm_castpd_si128(_mm_xor_pd(_mm_fmadd_pd(SPU_PD(ra), SPU_PD(rb), SPU_PD(rt)), _mm_set1_pd(-0.0)))
#define SPU_OP_FESD                                                                         \
  {                                                                                         \
    ppu::v128 r_;                                                                           \
    ppu::v128 a_;                                                                           \
    a_.vf = SPU_XF(ra);                                                                     \
    double d0_ = double(a_.fx[3]), d1_ = double(a_.fx[1]);                            \
    std::memcpy(&r_.u64x[1], &d0_, 8);                                                      \
    std::memcpy(&r_.u64x[0], &d1_, 8);                                                      \
    g[rt] = r_;                                                                             \
  }
#define SPU_OP_FRDS                                                                         \
  {                                                                                         \
    ppu::v128 r_{};                                                                         \
    double d0_, d1_;                                                                        \
    std::memcpy(&d0_, &g[ra].u64x[1], 8);                                                   \
    std::memcpy(&d1_, &g[ra].u64x[0], 8);                                                   \
    r_.fx[3] = float(d0_);                                                                  \
    r_.fx[1] = float(d1_);                                                                  \
    g[rt] = r_;                                                                             \
  }
#define SPU_OP_DFCEQ g[rt].vi = _mm_castpd_si128(_mm_cmpeq_pd(SPU_PD(ra), SPU_PD(rb)))
#define SPU_OP_DFCGT g[rt].vi = _mm_castpd_si128(_mm_cmpgt_pd(SPU_PD(ra), SPU_PD(rb)))
#define SPU_OP_DFCMEQ \
  g[rt].vi = _mm_castpd_si128(_mm_cmpeq_pd(_mm_andnot_pd(_mm_set1_pd(-0.0), SPU_PD(ra)), _mm_andnot_pd(_mm_set1_pd(-0.0), SPU_PD(rb))))
#define SPU_OP_DFCMGT \
  g[rt].vi = _mm_castpd_si128(_mm_cmpgt_pd(_mm_andnot_pd(_mm_set1_pd(-0.0), SPU_PD(ra)), _mm_andnot_pd(_mm_set1_pd(-0.0), SPU_PD(rb))))
#define SPU_OP_DFTSV                                                                        \
  {                                                                                         \
    u32 sel_ = u32(i7) & 0x7f;                                                              \
    ppu::v128 r_;                                                                           \
    for (int k = 0; k < 2; ++k) {                                                           \
      double d_;                                                                            \
      std::memcpy(&d_, &g[ra].u64x[k], 8);                                                  \
      int c_ = std::fpclassify(d_);                                                         \
      bool neg_ = std::signbit(d_), m_ = false;                                             \
      if ((sel_ & 0x40) && c_ == FP_NAN) m_ = true;                                         \
      if ((sel_ & 0x20) && c_ == FP_INFINITE && !neg_) m_ = true;                           \
      if ((sel_ & 0x10) && c_ == FP_INFINITE && neg_) m_ = true;                            \
      if ((sel_ & 0x08) && c_ == FP_ZERO && !neg_) m_ = true;                               \
      if ((sel_ & 0x04) && c_ == FP_ZERO && neg_) m_ = true;                                \
      if ((sel_ & 0x02) && c_ == FP_SUBNORMAL && !neg_) m_ = true;                          \
      if ((sel_ & 0x01) && c_ == FP_SUBNORMAL && neg_) m_ = true;                           \
      r_.u64x[k] = m_ ? ~0ull : 0;                                                          \
    }                                                                                       \
    g[rt] = r_;                                                                             \
  }
#define SPU_OP_FSCRRD g[rt] = ppu::v128{}
#define SPU_OP_FSCRWR
#define SPU_OP_MFSPR g[rt] = ppu::v128{}
#define SPU_OP_MTSPR

// X-macro list of every instruction implemented by an SPU_OP_<NAME> macro.
#define SPU_SIMPLE_OPS(X)                                                                                   \
  X(SELB) X(SHUFB) X(MPYA) X(FMA) X(FMS) X(FNMS) X(ILA) X(IL) X(ILH) X(ILHU) X(IOHL) X(FSMBI) X(HBRA) X(HBRR)   \
  X(HBR) X(LNOP) X(NOP) X(SYNC) X(DSYNC) X(LQD) X(LQX) X(LQA) X(LQR) X(STQD) X(STQX) X(STQA) X(STQR) X(CBD)     \
  X(CHD) X(CWD) X(CDD) X(CBX) X(CHX) X(CWX) X(CDX) X(A) X(AH) X(AI) X(AHI) X(SF) X(SFH) X(SFI) X(SFHI) X(CG)    \
  X(BG) X(ADDX) X(SFX) X(CGX) X(BGX) X(MPY) X(MPYU) X(MPYI) X(MPYUI) X(MPYH) X(MPYS) X(MPYHH) X(MPYHHU)         \
  X(MPYHHA) X(MPYHHAU) X(CLZ) X(CNTB) X(FSMB) X(FSMH) X(FSM) X(GBB) X(GBH) X(GB) X(AVGB) X(ABSDB) X(SUMB)       \
  X(XSBH) X(XSHW) X(XSWD) X(AND) X(ANDC) X(OR) X(ORC) X(XOR) X(NAND) X(NOR) X(EQV) X(ORX) X(ANDI) X(ANDHI)      \
  X(ANDBI) X(ORI) X(ORHI) X(ORBI) X(XORI) X(XORHI) X(XORBI) X(SHL) X(SHLI) X(SHLH) X(SHLHI) X(ROT) X(ROTI)       \
  X(ROTH) X(ROTHI) X(ROTM) X(ROTMI) X(ROTHM) X(ROTHMI) X(ROTMA) X(ROTMAI) X(ROTMAH) X(ROTMAHI) X(ROTQBY)         \
  X(ROTQBYI) X(ROTQBYBI) X(ROTQBI) X(ROTQBII) X(SHLQBY) X(SHLQBYI) X(SHLQBYBI) X(SHLQBI) X(SHLQBII) X(ROTQMBY)   \
  X(ROTQMBYI) X(ROTQMBYBI) X(ROTQMBI) X(ROTQMBII) X(CEQ) X(CEQH) X(CEQB) X(CEQI) X(CEQHI) X(CEQBI) X(CGT)        \
  X(CGTH) X(CGTB) X(CGTI) X(CGTHI) X(CGTBI) X(CLGT) X(CLGTH) X(CLGTB) X(CLGTI) X(CLGTHI) X(CLGTBI) X(HEQ) X(HGT) \
  X(HLGT) X(HEQI) X(HGTI) X(HLGTI) X(FA) X(FS) X(FM) X(FREST) X(FRSQEST) X(FI) X(FCEQ) X(FCGT) X(FCMEQ)         \
  X(FCMGT) X(CFLTS) X(CFLTU) X(CSFLT) X(CUFLT) X(DFA) X(DFS) X(DFM) X(DFMA) X(DFMS) X(DFNMS) X(DFNMA) X(FESD)    \
  X(FRDS) X(DFCEQ) X(DFCGT) X(DFCMEQ) X(DFCMGT) X(DFTSV) X(FSCRRD) X(FSCRWR) X(MFSPR) X(MTSPR)

// ---- support for recompiled code ----
// Defines the decoded fields of instruction word W at address PC as constants.
#define SPU_FIELDS(PC, W)                                                                                  \
  constexpr u32 pc = (PC), w = (W), rt = (W) & 0x7f, ra = ((W) >> 7) & 0x7f, rb = ((W) >> 14) & 0x7f,      \
                rrr_t = ((W) >> 21) & 0x7f, rrr_c = (W) & 0x7f, i16 = ((W) >> 7) & 0xffff,                 \
                i18 = ((W) >> 7) & 0x3ffff;                                                                \
  constexpr s32 i7 = s32(u32(W) << 11) >> 25, i10 = s32(u32(W) << 8) >> 22,                                \
                s16 = s32(int16_t(u16(((W) >> 7) & 0xffff)));
// Leaves the chunk to continue at `target` (dispatcher picks the next chunk).
// SPU_WB(): generated code with register caching stores its written registers back to t.gpr.
#ifndef SPU_WB
#define SPU_WB() ((void)0)
#endif
// Write-back base (round 28): the exit's stores go through a copy of t.gpr that the compiler cannot
// see through, so they use base+offset addressing. Without it clang hoisted the ~60 addresses
// &t.gpr[r] of a big chunk to its entry and kept them in stack slots (3 instructions per stored register).
#define SPU_WB_BASE(p)       \
  ppu::v128* p = tg_;        \
  __asm__("" : "+r"(p))
namespace spu::ops {
// Channel access from recompiled code (round 27). The MFC parameter channels (LSA, EAH, EAL, size, tag)
// and the result reads that complete at once (atomic status, a tag status already computed) are done
// inline with exactly the state changes of rt::spu::write_channel / read_channel (diagnostic counters
// included); everything else calls those. A DMA or lock-line command is six channel writes and a read,
// and the DL manager kernel issues ~6 M of them a second: the out-of-line calls (large frames, Win64
// callee-saved XMM registers) were a quarter of its time.
inline void diag_ch(rt::spu::Thread& t, u32 ch, u32 v, bool write) {
  if (__builtin_expect(rt::res::g_writer_diag, 0)) {
    t.last_ch_op = ch;
    t.last_ch_is_write = write;
    if (write) ++t.ch_writes; else ++t.ch_reads;
    if (ch < 32) {
      auto& s = t.ch_stat[ch];
      if (write) s.writes.store(s.writes.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
      else s.reads.store(s.reads.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
      s.last_val.store(v, std::memory_order_relaxed);
    }
  }
}
inline void wrch(rt::spu::Thread& t, u32 ch, u32 v) {
  if ((ch >= rt::spu::MFC_LSA && ch <= rt::spu::MFC_TagID) && !t.traced) {
    diag_ch(t, ch, v, true);
    switch (ch) {
      case rt::spu::MFC_LSA: t.mfc_lsa = v; return;
      case rt::spu::MFC_EAH: t.mfc_eah = v; return;
      case rt::spu::MFC_EAL: t.mfc_eal = v; return;
      case rt::spu::MFC_Size: t.mfc_size = v < 0xFFFF ? v : 0xFFFF; return;
      default: t.mfc_tag = v & 0x1F; return;
    }
  }
  if (ch == rt::spu::MFC_Cmd && !t.traced) {  // skip write_channel's switch on the DMA/atomic path
    diag_ch(t, ch, v, true);
    rt::spu::mfc_command(t, v);
    return;
  }
  if (ch == rt::spu::MFC_WrTagMask && !t.traced) {  // tag-status polling: hot writes, same state as write_channel
    diag_ch(t, ch, v, true);
    t.tag_mask = v;
    rt::spu::update_tag_stat(t);
    return;
  }
  if (ch == rt::spu::MFC_WrTagUpdate && !t.traced && v <= 2) {
    diag_ch(t, ch, v, true);
    t.tag_stat_valid = false;
    t.tag_update = (v & 3) + 1;
    rt::spu::update_tag_stat(t);
    return;
  }
  rt::spu::write_channel(t, ch, v);
}
inline u32 rdch(rt::spu::Thread& t, u32 ch) {
  if (!t.traced && ch == rt::spu::MFC_RdTagStat && !t.tag_stat_valid) rt::spu::update_tag_stat(t);
  if (!t.traced && ((ch == rt::spu::MFC_RdAtomicStat && t.atomic_valid) || (ch == rt::spu::MFC_RdTagStat && t.tag_stat_valid))) {
    u32 v;
    if (ch == rt::spu::MFC_RdAtomicStat) {
      t.atomic_valid = false;
      v = t.atomic_stat;
    } else {
      t.tag_stat_valid = false;
      v = t.tag_stat;
    }
    diag_ch(t, ch, v, false);
    return v;
  }
  return rt::spu::read_channel(t, ch);
}
}  // namespace spu::ops

#ifdef SPU_CHAIN
#include "spu/spu_gen.h"
namespace spu::ops {
// Round 27 (recompiled code with SPU_CHAIN): a chunk exit continues straight into the next chunk when
// the dispatcher would run it anyway - its lookup is cached and valid for this thread, no stop is
// requested and interrupts are disabled (rt::spu::interpret's checks). Every 256th exit goes back to
// the dispatcher (sampled diagnostics, last-execution stamp), which also bounds the chain.
inline spu_gen::ChunkFn chain_next(rt::spu::Thread& t, u32 pc) {
  if (t.stop_request.load(std::memory_order_relaxed) || t.int_enabled || !t.dcache || rt::spu::g_no_chain) return nullptr;
  if ((++t.compiled_runs & 255) == 0) return nullptr;
  rt::spu::Thread::FastEnt& f = t.fast[(pc >> 2) & 127];
  if (__builtin_expect(f.pc == pc && f.c != nullptr && f.gen == t.code_gen, 1))
    return static_cast<const spu_gen::Chunk*>(f.c)->fn;
  const rt::spu::Thread::CacheEnt& e = t.dcache[(pc >> 2) & (rt::spu::kLsSize / 4 - 1)];
  if (e.gen != t.code_gen || !e.fn) return nullptr;
  f.pc = pc;
  f.c = e.fn;
  f.gen = t.code_gen;
  return static_cast<const spu_gen::Chunk*>(e.fn)->fn;
}
}  // namespace spu::ops
#define SPU_EXIT(target)                                                           \
  {                                                                                \
    const u32 next_pc_ = (target);                                                 \
    t.pc = next_pc_;                                                               \
    SPU_WB();                                                                      \
    if (const ::spu_gen::ChunkFn next_ = ::spu::ops::chain_next(t, next_pc_))      \
      [[clang::musttail]] return next_(t);                                         \
    return true;                                                                   \
  }
#else
#define SPU_EXIT(target) \
  {                      \
    t.pc = (target);     \
    SPU_WB();            \
    return true;         \
  }
#endif
// Taken backward branch inside a chunk: give the dispatcher a chance to stop or deliver
// interrupts before looping. A branch to itself with interrupts disabled can only end from
// outside (a stop): it sleeps briefly per pass (rt::spu::park_self_branch).
// SPU_TEST_BACKEDGE: host differential tests bound loops with it (round 28); empty in the game.
#ifndef SPU_TEST_BACKEDGE
#define SPU_TEST_BACKEDGE
#endif
#define SPU_BACKEDGE(target, label)                                                  \
  {                                                                                  \
    if (t.stop_request.load(std::memory_order_relaxed) || t.int_enabled SPU_TEST_BACKEDGE) SPU_EXIT(target) \
    if ((target) == pc) ::rt::spu::park_self_branch(t);                              \
    goto label;                                                                      \
  }
