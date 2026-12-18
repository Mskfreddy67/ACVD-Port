// Native versions of hot loops of FMOD's SPU mixer task.
//
// FMOD Ex's SPU mixer (EBOOT EA 0x1baaa00, loaded at LS 0x3000) mixes every voice into the 8
// output channels with an 8x8 level matrix: for each sample s and output j,
//   out[s][j] += sum over k = 0..7 of in[s][k] * mat[j][k].
// The SPU code (LS 0x4938-0x49dc) does it one float at a time: 64 dependent fma per sample, each
// operand rotated into the preferred slot first. In combat that loop was 15-34% of the FMOD SPU
// thread's time (run 20261213-112250), and the thread could not keep up with the 5.33 ms audio
// blocks. Here the same arithmetic runs four outputs at a time.
//
// The idea comes from OveredV, the Armored Core V port on the same engine
// (shameless-vibecoder/OveredV, port/acv_spu_hooks.c, acv_hook_fmod_mix8, MIT license); ACV's
// copy of the loop is at LS 0x5160. The code here is this port's own: it repeats the SPU code's
// order of operations (acc = 0; acc = fma(in[k], mat[j][k], acc) for k = 0..7; out + acc) with
// this runtime's SPU float helpers (spu/spu_ops.h: the SPU's extended range, round toward zero,
// denormals as zero), so the results are the recompiled code's, bit for bit. selftest() checks it.
// Inputs with exponent 255 (the SPU's extended range, NaN or infinity on the host) are left to the
// SPU code, as OveredV does, although the helpers would give the same result.
//
// After the loop the SPU code returns from its function (epilogue LS 0x45e0-0x4634: restore r80-r94
// and r0 from the stack, r3 = 0, bi r0). That is done here too; every other register is
// caller-saved (the SPU ABI) and dead there.
//
// ACVD_FMOD_NATIVE=0 turns it off.
#include "runtime/spu/fmod_native.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <random>
#include <vector>

#include <immintrin.h>

#include "runtime/ab_switch.h"
#include "runtime/log.h"
#include "spu/spu_ops.h"

namespace rt::spu {
bool run_to(Thread& t, u32 stop_pc, u64 max_blocks);  // spu_interp.cpp
}  // namespace rt::spu

namespace rt::spu::fmod {
namespace {

namespace ops = ::spu::ops;

constexpr u32 kLoopEnd = 0x49e0, kEpilogue = 0x45e0, kEpilogueEnd = 0x4638;
constexpr u64 kLoopHash = 0x68dd497cab31a52bull, kEpilogueHash = 0xe68126a1c6ee12e0ull;
constexpr u32 kMaxSamples = 4096;

// The same hash as edge_native.cpp's.
u64 code_hash(const u8* p, size_t n) {
  u64 h = 0xcbf29ce484222325ull;
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    u64 w;
    std::memcpy(&w, p + i, 8);
    h = (h ^ w) * 0x100000001b3ull;
    h ^= h >> 29;
  }
  for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}

bool enabled() {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_FMOD_NATIVE");
    return !(e && *e && std::atoi(e) == 0);
  }();
  return on && rt::ab::other_on();
}

// A routine whose code is checked by hash before the native version runs.
struct Routine {
  u32 lo, hi;  // the hashed LS range
  u64 hash;
};
constexpr Routine kMix8Loop{kMix8Pc, kLoopEnd, kLoopHash}, kMix8Epilogue{kEpilogue, kEpilogueEnd, kEpilogueHash};
// FMOD's lowpass_simple DSP plugin (EBOOT EA 0x1c4af80), loaded at LS 0x15ec0: its process
// function, 0x16110-0x16dd4.
constexpr Routine kLowpass{kLowpassPc, 0x16dd8, 0x108ca8d22be71569ull};

// Per SPU thread: whether the code is the expected one, as of code_gen.
struct Checked {
  u64 gen = ~0ull;
  bool ok = false;
};
thread_local Checked t_checked[2];

bool code_ok(Thread& t, int slot, std::initializer_list<Routine> rs) {
  Checked& c = t_checked[slot];
  if (c.gen == t.code_gen) return c.ok;
  bool ok = true;
  for (const Routine& r : rs) ok = ok && code_hash(t.ls + r.lo, r.hi - r.lo) == r.hash;
  // Mark the lines as code, so a load over them bumps code_gen.
  if (ok)
    for (const Routine& r : rs)
      for (u32 l = r.lo >> 7; l <= (r.hi - 1) >> 7; ++l) t.code_lines[l >> 6] |= 1ull << (l & 63);
  c = {t.code_gen, ok};
  return ok;
}

inline u32 rd32(const Thread& t, u32 a) {
  u32 v;
  std::memcpy(&v, t.ls + a, 4);
  return __builtin_bswap32(v);
}
inline void wr32(Thread& t, u32 a, u32 v) {
  v = __builtin_bswap32(v);
  std::memcpy(t.ls + a, &v, 4);
}
inline bool big(u32 b) { return (b & 0x7f800000u) == 0x7f800000u; }
inline __m128 bits4(u32 a, u32 b, u32 c, u32 d) { return _mm_castsi128_ps(_mm_setr_epi32(int(a), int(b), int(c), int(d))); }

// Loads 8 big-endian floats at LS a (4-aligned) into two vectors, lanes in order.
inline void load8(const Thread& t, u32 a, __m128& lo, __m128& hi) {
  const __m128i sw = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  lo = _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(t.ls + a)), sw));
  hi = _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(t.ls + a + 16)), sw));
}
inline void store8(Thread& t, u32 a, __m128 lo, __m128 hi) {
  const __m128i sw = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(t.ls + a), _mm_shuffle_epi8(_mm_castps_si128(lo), sw));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(t.ls + a + 16), _mm_shuffle_epi8(_mm_castps_si128(hi), sw));
}

// Stores and loads a quadword the way the SPU does (address & 0x3fff0, word 0 is u32x[3]).
inline ppu::v128 lq(const Thread& t, u32 a) {
  ppu::v128 v;
  a &= 0x3fff0;
  for (int w = 0; w < 4; ++w) v.u32x[3 - w] = rd32(t, a + 4 * w);
  return v;
}
inline void sq(Thread& t, u32 a, const ppu::v128& v) {
  a &= 0x3fff0;
  for (int w = 0; w < 4; ++w) wr32(t, a + 4 * w, v.u32x[3 - w]);
}
inline bool overlaps(u64 a, u64 a_end, u64 b, u64 b_end) { return a < b_end && b < a_end; }

bool g_force = false;  // selftest: run even with exponent-255 inputs

// The loop at 0x4938 (r81: input channels, r83: input, r84: output, r80: matrix, r86: samples,
// r3: the result of the call just made; 0 skips the loop) and the function's epilogue.
bool mix8(Thread& t) {
  const auto pref = [&](int r) { return t.gpr[r].u32x[3]; };
  if (pref(3) == 0) return false;  // the SPU code goes to 0x49e0
  const u32 n = pref(86), in = pref(83), out = pref(84), mat = pref(80), stride = pref(81) << 2;
  if (n == 0 || n > kMaxSamples) return false;
  if (((in | out | mat | stride) & 3) != 0) return false;
  const u64 in_end = u64(in) + u64(n - 1) * stride + 32, out_end = u64(out) + u64(n) * 32, mat_end = u64(mat) + 7 * 64 + 32;
  if (in_end > kLsSize || out_end > kLsSize || mat_end > kLsSize) return false;
  // The output is written while the inputs are read: no overlap, so the order does not matter.
  if ((out < in_end && in < out_end) || (out < mat_end && mat < out_end)) return false;
  // The stack frame the epilogue reads.
  const u32 sp = pref(1);
  if (u64(sp) + 0x340 + 16 > kLsSize || sp + 0x330 < 15 * 16) return false;

  // Matrix columns: col[k] = mat[j][k] for j = 0..3 (lo) and 4..7 (hi).
  __m128 col_lo[8], col_hi[8];
  u32 any = 0;
  for (int k = 0; k < 8; ++k) {
    u32 m[8];
    for (int j = 0; j < 8; ++j) m[j] = rd32(t, mat + 64 * j + 4 * k), any |= big(m[j]);
    col_lo[k] = bits4(m[0], m[1], m[2], m[3]);
    col_hi[k] = bits4(m[4], m[5], m[6], m[7]);
  }
  if (!g_force) {
    const __m128i e = _mm_set1_epi32(0x7f800000);
    __m128i bad = _mm_setzero_si128();
    for (u32 s = 0; s < n; ++s) {
      __m128 a, b, c, d;
      load8(t, in + s * stride, a, b);
      load8(t, out + s * 32, c, d);
      for (__m128 x : {a, b, c, d}) bad = _mm_or_si128(bad, _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(x), e), e));
    }
    if (any || _mm_movemask_epi8(bad)) return false;
  }

  for (u32 s = 0; s < n; ++s) {
    __m128 i_lo, i_hi, o_lo, o_hi;
    load8(t, in + s * stride, i_lo, i_hi);
    load8(t, out + s * 32, o_lo, o_hi);
    alignas(16) float iv[8];
    _mm_store_ps(iv, i_lo);
    _mm_store_ps(iv + 4, i_hi);
    __m128 acc_lo = _mm_setzero_ps(), acc_hi = _mm_setzero_ps();
    for (int k = 0; k < 8; ++k) {
      const __m128 x = _mm_set1_ps(iv[k]);
      acc_lo = ops::xf_fix(3, x, col_lo[k], acc_lo, _mm_fmadd_ps(x, col_lo[k], acc_lo));
      acc_hi = ops::xf_fix(3, x, col_hi[k], acc_hi, _mm_fmadd_ps(x, col_hi[k], acc_hi));
    }
    o_lo = ops::xf_fix(0, o_lo, acc_lo, acc_lo, _mm_add_ps(o_lo, acc_lo));
    o_hi = ops::xf_fix(0, o_hi, acc_hi, acc_hi, _mm_add_ps(o_hi, acc_hi));
    store8(t, out + s * 32, o_lo, o_hi);
  }

  // Epilogue: il r80,0x330; lqd r0,0x340(r1); il r3,0; a r1,r1,r80; lqd r80..r94,-16..-240(r1); bi r0.
  t.gpr[0] = lq(t, sp + 0x340);
  t.gpr[3] = ops::scalar(0);
  t.gpr[3].u32x[0] = t.gpr[3].u32x[1] = t.gpr[3].u32x[2] = 0;
  for (u32& w : t.gpr[1].u32x) w += 0x330;
  const u32 nsp = pref(1);
  for (int r = 80; r <= 94; ++r) t.gpr[r] = lq(t, nsp - 16 * u32(r - 79));
  t.pc = t.gpr[0].u32x[3] & 0x3fffc;
  return true;
}

// lowpass_simple's process function (r3: the DSP instance, r4: input, r5: output, r6: frames,
// r7: channels; the samples are interleaved). For every active channel it runs two one-pole
// stages with the coefficient c (instance + 512):
//   x' = d + x;  s1 = fma(c, x' - s1, s1);  s2 = fma(c, s1 - s2, s2);  out = s2
// with the stage states at instance + 384 + 8 * channel (s1, s2) and d (LS 0x16fd0, ~1e-20) an
// anti-denormal offset whose sign flips every frame. The native version takes the SPU code's
// specialised paths (1, 2, 6 and 8 channels, all of them active, the coefficient set and neither
// 0 nor 1) and repeats their operations in the same order; anything else goes to the SPU code.
bool lowpass(Thread& t) {
  const auto pref = [&](int r) { return t.gpr[r].u32x[3]; };
  const u32 inst = pref(3), in = pref(4), out = pref(5), n = pref(6), ch = pref(7), sp = pref(1);
  if (in == 0 || (ch != 1 && ch != 2 && ch != 6 && ch != 8)) return false;
  if ((inst & 15) != 0 || u64(inst) + 528 > kLsSize || n > kMaxSamples || ((in | out) & 3) != 0) return false;
  if (rd32(t, inst + 376) != rd32(t, inst + 380)) return false;  // the coefficient must be recomputed (0x15f90)
  const u32 full = (1u << ch) - 1;
  if (((rd32(t, inst + 36) >> 16) & full) != full) return false;
  const u32 cb = rd32(t, inst + 512);
  if (cb == 0x3f800000u || (cb & 0x7f800000u) == 0) return false;  // 1: copy; 0 or denormal: silence
  const u64 len = u64(n) * ch * 4;
  if (in + len > kLsSize || out + len > kLsSize) return false;
  if (in != out && overlaps(in, in + len, out, out + len)) return false;  // in place is fine: a frame is read before it is written
  if (sp < 128 || u64(sp) + 32 > kLsSize) return false;
  for (const auto& [lo, hi] : {std::pair<u64, u64>{inst + 368, inst + 528}, {0x16fd0, 0x16fe0}, {sp - 128, sp + 32}, {kLowpass.lo, kLowpass.hi}})
    if (overlaps(out, out + len, lo, hi)) return false;
  constexpr u32 kD = 0x16fd0;
  if (!g_force) {
    u32 any = u32(big(cb)) | u32(big(rd32(t, kD)));
    for (u32 k = 0; k < 2 * ch; ++k) any |= big(rd32(t, inst + 384 + 4 * k));
    for (u32 k = 0; k < n * ch; ++k) any |= big(rd32(t, in + 4 * k));
    if (any) return false;
  }

  // Prologue: save r80-r84 and the link register, the back chain at sp - 128.
  for (int r = 80; r <= 84; ++r) sq(t, sp - 16 * u32(r - 79), t.gpr[r]);
  sq(t, sp + 16, t.gpr[0]);
  sq(t, sp - 128, t.gpr[1]);

  // Channels 0-3 in lo, 4-7 in hi.
  u32 s1b[8] = {}, s2b[8] = {};
  for (u32 k = 0; k < ch; ++k) s1b[k] = rd32(t, inst + 384 + 8 * k), s2b[k] = rd32(t, inst + 388 + 8 * k);
  __m128 s1_lo = bits4(s1b[0], s1b[1], s1b[2], s1b[3]), s1_hi = bits4(s1b[4], s1b[5], s1b[6], s1b[7]);
  __m128 s2_lo = bits4(s2b[0], s2b[1], s2b[2], s2b[3]), s2_hi = bits4(s2b[4], s2b[5], s2b[6], s2b[7]);
  const u32 db = rd32(t, kD);
  __m128 d = bits4(db, db, db, db);
  const __m128 c = bits4(cb, cb, cb, cb), sign = _mm_castsi128_ps(_mm_set1_epi32(int(0x80000000u)));
  const auto stage = [&](__m128 x, __m128& s1, __m128& s2) {
    const __m128 a = ops::xf_fix(0, d, x, x, _mm_add_ps(d, x));
    const __m128 t1 = ops::xf_fix(1, a, s1, s1, _mm_sub_ps(a, s1));
    s1 = ops::xf_fix(3, c, t1, s1, _mm_fmadd_ps(c, t1, s1));
    const __m128 t2 = ops::xf_fix(1, s1, s2, s2, _mm_sub_ps(s1, s2));
    s2 = ops::xf_fix(3, c, t2, s2, _mm_fmadd_ps(c, t2, s2));
  };
  if (ch == 8) {
    for (u32 i = 0; i < n; ++i) {
      __m128 x_lo, x_hi;
      load8(t, in + 32 * i, x_lo, x_hi);
      stage(x_lo, s1_lo, s2_lo);
      stage(x_hi, s1_hi, s2_hi);
      store8(t, out + 32 * i, s2_lo, s2_hi);
      d = _mm_xor_ps(d, sign);
    }
  } else {
    for (u32 i = 0; i < n; ++i) {
      u32 xb[8] = {};
      for (u32 k = 0; k < ch; ++k) xb[k] = rd32(t, in + 4 * (ch * i + k));
      stage(bits4(xb[0], xb[1], xb[2], xb[3]), s1_lo, s2_lo);
      if (ch > 4) stage(bits4(xb[4], xb[5], xb[6], xb[7]), s1_hi, s2_hi);
      alignas(16) u32 o[8];
      _mm_store_ps(reinterpret_cast<float*>(o), s2_lo);
      _mm_store_ps(reinterpret_cast<float*>(o + 4), s2_hi);
      for (u32 k = 0; k < ch; ++k) wr32(t, out + 4 * (ch * i + k), o[k]);
      d = _mm_xor_ps(d, sign);
    }
  }
  alignas(16) u32 o1[8], o2[8];
  _mm_store_ps(reinterpret_cast<float*>(o1), s1_lo);
  _mm_store_ps(reinterpret_cast<float*>(o1 + 4), s1_hi);
  _mm_store_ps(reinterpret_cast<float*>(o2), s2_lo);
  _mm_store_ps(reinterpret_cast<float*>(o2 + 4), s2_hi);
  for (u32 k = 0; k < ch; ++k) wr32(t, inst + 384 + 8 * k, o1[k]), wr32(t, inst + 388 + 8 * k, o2[k]);
  if (n & 1)
    for (u32 w = 0; w < 4; ++w) wr32(t, kD + 4 * w, rd32(t, kD + 4 * w) ^ 0x80000000u);

  // Epilogue: r3 = 0; r0 and r80-r84 from the frame, r126 from sp - 96; bi r0.
  t.gpr[3] = ops::scalar(0);
  t.gpr[3].u32x[0] = t.gpr[3].u32x[1] = t.gpr[3].u32x[2] = 0;
  t.gpr[0] = lq(t, sp + 16);
  for (int r = 80; r <= 84; ++r) t.gpr[r] = lq(t, sp - 16 * u32(r - 79));
  t.gpr[126] = lq(t, sp - 96);
  t.pc = t.gpr[0].u32x[3] & 0x3fffc;
  return true;
}

}  // namespace

bool call(Thread& t) {
  if (!enabled()) return false;
  static bool logged_mix = false, logged_lp = false;  // once per process, to show in the log that they run
  if (t.pc == kMix8Pc) {
    if (!code_ok(t, 0, {kMix8Loop, kMix8Epilogue}) || !mix8(t)) return false;
    if (!logged_mix) {
      logged_mix = true;
      LOG_I("spu", "FMOD: native 8x8 mix loop in use (ACVD_FMOD_NATIVE=0 turns it off)");
    }
    return true;
  }
  if (t.pc == kLowpassPc) {
    if (!code_ok(t, 1, {kLowpass}) || !lowpass(t)) return false;
    if (!logged_lp) {
      logged_lp = true;
      LOG_I("spu", "FMOD: native lowpass_simple DSP in use (ACVD_FMOD_NATIVE=0 turns it off)");
    }
    return true;
  }
  return false;
}

// ---- self-test ----
namespace {

constexpr u32 kSentinel = 0x3ff00;  // return address of the test calls (never executed)

u32 be32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
u64 be64(const u8* p) { return (u64(be32(p)) << 32) | be32(p + 4); }

// An SPU ELF embedded in the EBOOT (a PPU ELF64) at EA ea, its segments placed at LS base + vaddr:
// FMOD's task (EA 0x1baaa00, base 0) and its DSP plugins (position-independent).
bool load_spu_elf(const std::string& eboot, u32 ea, u32 base, std::vector<u8>& ls) {
  std::ifstream f(eboot, std::ios::binary);
  if (!f) return false;
  std::vector<u8> e((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (e.size() < 64) return false;
  const u64 phoff = be64(&e[0x20]);
  const u32 phnum = (u32(e[0x38]) << 8) | e[0x39], phsz = (u32(e[0x36]) << 8) | e[0x37];
  u64 off = 0;
  for (u32 i = 0; i < phnum; ++i) {
    const u8* p = &e[phoff + u64(i) * phsz];
    const u64 o = be64(p + 8), va = be64(p + 16), fs = be64(p + 32);
    if (va <= ea && ea < va + fs) off = o + ea - va;
  }
  if (!off || off + 0x34 > e.size() || std::memcmp(&e[off], "\x7f" "ELF", 4) != 0) return false;
  const u8* s = &e[off];
  const u32 sph = be32(s + 0x1c), sn = (u32(s[0x2c]) << 8) | s[0x2d];
  for (u32 i = 0; i < sn; ++i) {
    const u8* p = s + sph + 32 * i;
    const u32 type = be32(p), o = be32(p + 4), va = be32(p + 8), fs = be32(p + 16);
    if (type == 1 && base + va + fs <= kLsSize && off + o + fs <= e.size()) std::memcpy(&ls[base + va], s + o, fs);
  }
  return true;
}

u32 fbits(float f) {
  u32 b;
  std::memcpy(&b, &f, 4);
  return b;
}
// Float bit patterns that exercise the edges: zeros, denormals, the extended range (exponent 255:
// NaN and infinity on the host), the largest normals, values whose products overflow or underflow.
u32 edge_float(std::mt19937& r) {
  static const u32 k[] = {0x00000000, 0x80000000, 0x00000001, 0x807fffff, 0x00800000, 0x3f800000, 0xbf800000,
                          0x7f7fffff, 0xff7fffff, 0x7f800000, 0xff800000, 0x7fffffff, 0x7fc00000, 0xffc00001,
                          0x5f800000, 0x1f800000, 0x20000000, 0x1e000000, 0x60000000, 0x3f3504f3, 0x34000000};
  return k[r() % (sizeof k / sizeof k[0])];
}

int selftest_mix8(const std::string& eboot) {
  std::vector<u8> img(kLsSize);
  if (!load_spu_elf(eboot, 0x1baaa00, 0, img)) {
    std::printf("cannot load FMOD's SPU task from %s\n", eboot.c_str());
    return 2;
  }
  if (code_hash(&img[kMix8Pc], kLoopEnd - kMix8Pc) != kLoopHash || code_hash(&img[kEpilogue], kEpilogueEnd - kEpilogue) != kEpilogueHash) {
    std::printf("FMOD's SPU task is not the expected one\n");
    return 2;
  }
  auto ref = std::make_unique<Thread>(), nat = std::make_unique<Thread>();
  std::mt19937 rng(4242);
  std::uniform_real_distribution<float> u(-1.0f, 1.0f);
  // Layout: matrix, input and output in the free area above the task, the stack frame at kSp.
  constexpr u32 kSp = 0x3c000, kMat = 0x2a000, kIn = 0x2b000, kOutMax = 0x3b000;
  u64 cases = 0, samples = 0, bad = 0, declined = 0, forced = 0;
  for (int round = 0; round < 2; ++round) {
    g_force = round == 1;  // round 1: exponent-255 values too, through the native code
    const u64 target = round == 0 ? 4000000 : 1000000;
    u64 done = 0;
    while (done < target) {
      const u32 n = cases < 64 ? u32(cases % 16 + 1) : 1 + rng() % (rng() % 4 == 0 ? 16 : 1024);
      // r81: the input stride in floats (8 are read per sample; strides below 8 overlap samples).
      const u32 r81 = rng() % 4 == 0 ? 8 : 1 + rng() % 16, stride = r81 * 4;
      const u32 mat_at = kMat + (rng() % 4) * 4, in_at = kIn + (rng() % 4) * 4;
      const u32 in_words = ((n - 1) * stride + 32) / 4 + 4;
      const u32 out = (in_at + in_words * 4 + 0x3f) / 0x40 * 0x40 + (rng() % 8) * 4;
      if (out + n * 32 > kOutMax) continue;
      // kind: 0 mixed edges, 1 normal audio, 2 zero volume, 3 tiny, 4 huge, 5 denormal-heavy
      const int kind = round == 1 ? 0 : cases < 64 ? int(cases % 6) : int(rng() % 6);
      auto val = [&](bool is_mat) -> u32 {
        switch (kind) {
          case 1: return fbits(u(rng) * (is_mat ? 1.0f : 0.8f));
          case 2: return is_mat ? (rng() % 2 ? 0x00000000u : 0x80000000u) : fbits(u(rng));
          case 3: return fbits(u(rng) * 1e-19f);
          case 4: return fbits(u(rng) * 3e19f);
          case 5: return rng() % 2 ? (rng() & 0x807fffffu) : fbits(u(rng) * 1e-30f);
          default: return rng() % 3 == 0 ? edge_float(rng) : fbits(u(rng));
        }
      };
      std::vector<u32> mat(8 * 16), in(in_words), outv(n * 8);
      for (u32& w : mat) w = val(true);
      for (u32& w : in) w = val(false);
      for (u32& w : outv) w = rng() % 4 == 0 ? val(false) : fbits(u(rng));
      if (round == 0 && kind == 0)  // keep exponent 255 out of round 0's mixed cases half the time
        if (rng() % 2)
          for (auto* v : {&mat, &in, &outv})
            for (u32& w : *v)
              if (big(w)) w = 0x3f000000;
      std::vector<u8> frame(0x400);
      for (u8& b : frame) b = u8(rng());
      for (Thread* t : {ref.get(), nat.get()}) {
        std::memcpy(t->ls, img.data(), kLsSize);
        for (u32 i = 0; i < mat.size(); ++i) wr32(*t, mat_at + 4 * i, mat[i]);
        for (u32 i = 0; i < in.size(); ++i) wr32(*t, in_at + 4 * i, in[i]);
        for (u32 i = 0; i < outv.size(); ++i) wr32(*t, out + 4 * i, outv[i]);
        std::memcpy(t->ls + kSp, frame.data(), frame.size());
        wr32(*t, kSp + 0x340, kSentinel);  // the saved link register
        for (int r = 0; r < 128; ++r)
          for (int w = 0; w < 4; ++w) t->gpr[r].u32x[w] = u32(rng());
        t->pc = kMix8Pc;
      }
      // Same random registers in both, then the loop's inputs.
      std::memcpy(nat->gpr, ref->gpr, sizeof ref->gpr);
      for (Thread* t : {ref.get(), nat.get()}) {
        t->gpr[1] = ops::scalar(kSp);
        t->gpr[3] = ops::scalar(1 + rng() % 7);
        t->gpr[80] = ops::scalar(mat_at);
        t->gpr[81] = ops::scalar(r81);
        t->gpr[83] = ops::scalar(in_at);
        t->gpr[84] = ops::scalar(out);
        t->gpr[86] = ops::scalar(n);
      }
      std::memcpy(nat->gpr, ref->gpr, sizeof ref->gpr);
      if (!run_to(*ref, kSentinel, 1u << 22)) {
        std::printf("the SPU code did not return (n %u)\n", n);
        return 1;
      }
      const bool ran = call(*nat);
      if (!ran) {
        ++declined;
        if (round == 1 || kind != 0) {
          std::printf("the native loop declined a valid case (round %d, kind %d, n %u, stride %u)\n", round, kind, n, stride);
          return 1;
        }
        nat->pc = kMix8Pc;
        if (!run_to(*nat, kSentinel, 1u << 22)) return 1;
      } else if (round == 1) {
        ++forced;
      }
      if (nat->pc != kSentinel) {
        std::printf("the native loop did not return to the caller\n");
        return 1;
      }
      bool same = std::memcmp(ref->ls, nat->ls, kLsSize) == 0;
      for (int r : {0, 1, 3})
        same = same && std::memcmp(&ref->gpr[r], &nat->gpr[r], 16) == 0;
      for (int r = 80; r < 128; ++r) same = same && std::memcmp(&ref->gpr[r], &nat->gpr[r], 16) == 0;
      if (!same && bad++ < 5) {
        std::printf("case %llu (round %d, kind %d, n %u, stride %u) differs:", (unsigned long long)cases, round, kind, n, stride);
        for (u32 a = 0; a < kLsSize; a += 4)
          if (std::memcmp(ref->ls + a, nat->ls + a, 4)) {
            std::printf(" LS %05x: SPU %08x, native %08x", a, rd32(*ref, a), rd32(*nat, a));
            break;
          }
        std::printf("\n");
      }
      done += n;
      samples += n;
      ++cases;
    }
  }
  std::printf("FMOD mix8: %llu calls, %llu samples (%llu outputs), %llu declined (exponent 255), %llu with exponent 255 forced through the native code, %llu differ\n",
              (unsigned long long)cases, (unsigned long long)samples, (unsigned long long)samples * 8, (unsigned long long)declined,
              (unsigned long long)forced, (unsigned long long)bad);
  return bad ? 1 : 0;
}

// lowpass_simple: the plugin loaded at LS 0x15ec0 as FMOD does, random instances and buffers.
int selftest_lowpass(const std::string& eboot) {
  std::vector<u8> img(kLsSize);
  if (!load_spu_elf(eboot, 0x1baaa00, 0, img) || !load_spu_elf(eboot, 0x1c4af80, 0x15ec0, img)) {
    std::printf("cannot load FMOD's lowpass_simple plugin from %s\n", eboot.c_str());
    return 2;
  }
  if (code_hash(&img[kLowpass.lo], kLowpass.hi - kLowpass.lo) != kLowpass.hash) {
    std::printf("FMOD's lowpass_simple plugin is not the expected one\n");
    return 2;
  }
  g_force = false;
  auto ref = std::make_unique<Thread>(), nat = std::make_unique<Thread>();
  std::mt19937 rng(777);
  std::uniform_real_distribution<float> u(-1.0f, 1.0f), cu(0.001f, 0.999f);
  constexpr u32 kSp = 0x3c000, kInst = 0x2a000, kIn = 0x2b000, kOutMax = 0x3b000;
  constexpr u32 kChans[] = {1, 2, 6, 8, 8, 8, 3, 4, 5, 7};
  u64 cases = 0, samples = 0, bad = 0, declined = 0, native = 0, forced = 0;
  for (int round = 0; round < 2; ++round) {
    g_force = round == 1;  // round 1: exponent-255 values too, through the native code
    const u64 target = round == 0 ? 3000000 : 600000;
    u64 done = 0;
    while (done < target) {
      const u32 ch = kChans[rng() % std::size(kChans)];
      const u32 n = cases < 64 ? u32(cases % 9) : rng() % (rng() % 4 == 0 ? 16 : 1025);
      const u32 len = n * ch * 4;
      const u32 in = kIn + (rng() % 4) * 4;
      const bool in_place = rng() % 5 == 0;
      const u32 out = in_place ? in : (in + len + 0x3f) / 0x40 * 0x40 + (rng() % 8) * 4;
      if (out + len + 16 > kOutMax) continue;
      // kind: 0 mixed edges, 1 normal audio, 2 tiny, 3 huge, 4 denormal-heavy
      const int kind = round == 1 ? 0 : int(rng() % 5);
      auto val = [&]() -> u32 {
        switch (kind) {
          case 1: return fbits(u(rng) * 0.8f);
          case 2: return fbits(u(rng) * 1e-19f);
          case 3: return fbits(u(rng) * 3e37f);
          case 4: return rng() % 2 ? (rng() & 0x807fffffu) : fbits(u(rng) * 1e-36f);
          default: return rng() % 3 == 0 ? edge_float(rng) : fbits(u(rng));
        }
      };
      std::vector<u8> inst(0x220);
      for (u8& b : inst) b = u8(rng());
      const auto put = [&](u32 off, u32 v) { inst[off] = u8(v >> 24), inst[off + 1] = u8(v >> 16), inst[off + 2] = u8(v >> 8), inst[off + 3] = u8(v); };
      const u32 cr = rng() % 16;  // the coefficient: mostly a normal one
      put(512, cr == 0 ? 0x3f800000u : cr == 1 ? 0u : cr == 2 ? edge_float(rng) : kind == 0 && rng() % 4 == 0 ? val() : fbits(cu(rng)));
      const u32 q = rng();
      put(376, q), put(380, rng() % 8 == 0 ? rng() : q);  // differ: the coefficient update path
      const u32 m = rng() % 8 == 0 ? rng() : 0xffffffffu;
      inst[36] = u8(m >> 8), inst[37] = u8(m);  // the active channel mask
      for (u32 k = 0; k < 16; ++k) put(384 + 4 * k, kind == 1 ? fbits(u(rng) * 0.5f) : val());
      std::vector<u32> x(n * ch);
      for (u32& w : x) w = val();
      if (round == 0 && kind == 0 && rng() % 2)  // keep exponent 255 out of round 0 half the time
        for (u32& w : x)
          if (big(w)) w = 0x3f000000;
      const u32 d = rng() % 8 == 0 ? val() : 0x1e3ce508u;
      std::vector<u8> frame(0x200), outv(len + 16);
      for (u8& b : frame) b = u8(rng());
      for (u8& b : outv) b = u8(rng());
      for (Thread* t : {ref.get(), nat.get()}) {
        std::memcpy(t->ls, img.data(), kLsSize);
        std::memcpy(t->ls + kInst, inst.data(), inst.size());
        std::memcpy(t->ls + kSp - 0x100, frame.data(), frame.size());
        if (!in_place) std::memcpy(t->ls + out, outv.data(), outv.size());
        for (u32 i = 0; i < x.size(); ++i) wr32(*t, in + 4 * i, x[i]);
        for (u32 w = 0; w < 4; ++w) wr32(*t, 0x16fd0 + 4 * w, w == 0 ? d : u32(rng()));
      }
      std::memcpy(nat->ls + 0x16fd0, ref->ls + 0x16fd0, 16);
      for (int r = 0; r < 128; ++r)
        for (int w = 0; w < 4; ++w) ref->gpr[r].u32x[w] = u32(rng());
      ref->gpr[0] = ops::scalar(kSentinel);
      ref->gpr[1] = ops::scalar(kSp);
      ref->gpr[3] = ops::scalar(kInst);
      ref->gpr[4] = ops::scalar(in);
      ref->gpr[5] = ops::scalar(out);
      ref->gpr[6] = ops::scalar(n);
      ref->gpr[7] = ops::scalar(ch);
      std::memcpy(nat->gpr, ref->gpr, sizeof ref->gpr);
      ref->pc = nat->pc = kLowpassPc;
      if (!run_to(*ref, kSentinel, 1u << 24)) {
        std::printf("the SPU code did not return (ch %u, n %u)\n", ch, n);
        return 1;
      }
      if (call(*nat)) {
        ++native;
        forced += round == 1;
      } else {
        ++declined;
        nat->pc = kLowpassPc;
        if (!run_to(*nat, kSentinel, 1u << 24)) return 1;
      }
      if (nat->pc != kSentinel) {
        std::printf("the native code did not return to the caller\n");
        return 1;
      }
      bool same = std::memcmp(ref->ls, nat->ls, kLsSize) == 0;
      for (int r : {0, 1, 3})
        same = same && std::memcmp(&ref->gpr[r], &nat->gpr[r], 16) == 0;
      for (int r = 80; r < 128; ++r) same = same && std::memcmp(&ref->gpr[r], &nat->gpr[r], 16) == 0;
      if (!same && bad++ < 8) {
        std::printf("case %llu (round %d, kind %d, ch %u, n %u, in place %d) differs:", (unsigned long long)cases, round, kind, ch, n, int(in_place));
        int shown = 0;
        for (u32 a = 0; a < kLsSize && shown < 3; a += 4)
          if (std::memcmp(ref->ls + a, nat->ls + a, 4)) {
            std::printf(" LS %05x: SPU %08x, native %08x", a, rd32(*ref, a), rd32(*nat, a));
            ++shown;
          }
        for (int r = 0; r < 128; ++r)
          if ((r <= 3 || r >= 80) && r != 2 && std::memcmp(&ref->gpr[r], &nat->gpr[r], 16)) std::printf(" r%d", r);
        std::printf("\n");
      }
      done += n * ch + 1;
      samples += n * ch;
      ++cases;
    }
  }
  std::printf("FMOD lowpass_simple: %llu calls, %llu samples, %llu native (%llu with exponent 255 forced), %llu left to the SPU code, %llu differ\n",
              (unsigned long long)cases, (unsigned long long)samples, (unsigned long long)native, (unsigned long long)forced,
              (unsigned long long)declined, (unsigned long long)bad);
  if (bad) return 1;

  // Microbenchmark: 8 channels, 256 frames (one FMOD block), the same call over and over.
  g_force = false;
  const auto bench = [&](bool use_native) {
    Thread& t = use_native ? *nat : *ref;
    std::memcpy(t.ls, img.data(), kLsSize);
    std::vector<u8> inst(0x220, 0);
    std::memcpy(t.ls + kInst, inst.data(), inst.size());
    wr32(t, kInst + 512, fbits(0.3f));
    t.ls[kInst + 36] = 0xff, t.ls[kInst + 37] = 0xff;
    for (u32 i = 0; i < 256 * 8; ++i) wr32(t, kIn + 4 * i, fbits(u(rng) * 0.5f));
    constexpr int kCalls = 4000;
    const auto t0 = std::chrono::steady_clock::now();
    for (int k = 0; k < kCalls; ++k) {
      t.gpr[0] = ops::scalar(kSentinel);
      t.gpr[1] = ops::scalar(kSp);
      t.gpr[3] = ops::scalar(kInst);
      t.gpr[4] = ops::scalar(kIn);
      t.gpr[5] = ops::scalar(kIn + 0x2000);
      t.gpr[6] = ops::scalar(256);
      t.gpr[7] = ops::scalar(8);
      t.pc = kLowpassPc;
      if (!(use_native && call(t))) run_to(t, kSentinel, 1u << 24);
    }
    return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / kCalls;
  };
  const double us_spu = bench(false), us_nat = bench(true);
  std::printf("FMOD lowpass_simple, 8 channels x 256 frames: SPU code %.2f us, native %.2f us per call (x%.1f)\n", us_spu, us_nat, us_spu / us_nat);
  return 0;
}

}  // namespace

int selftest(const std::string& eboot) {
  _mm_setcsr(_mm_getcsr() | 0xE040);  // the SPU host thread's FTZ + DAZ + round toward zero
  const int a = selftest_mix8(eboot);
  const int b = selftest_lowpass(eboot);
  return std::max(a, b);
}

}  // namespace rt::spu::fmod
