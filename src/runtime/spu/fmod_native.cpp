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
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <vector>

#include <immintrin.h>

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
  return on;
}

// Per SPU thread: whether the code is the expected one, as of code_gen.
struct Checked {
  u64 gen = 0;
  bool ok = false;
};
thread_local Checked t_checked;

bool code_ok(Thread& t) {
  if (t_checked.gen == t.code_gen) return t_checked.ok;
  const bool ok = code_hash(t.ls + kMix8Pc, kLoopEnd - kMix8Pc) == kLoopHash &&
                  code_hash(t.ls + kEpilogue, kEpilogueEnd - kEpilogue) == kEpilogueHash;
  // Mark the lines as code, so a load over them bumps code_gen.
  if (ok)
    for (u32 a : {kMix8Pc, kEpilogue})
      for (u32 l = a >> 7; l <= ((a == kMix8Pc ? kLoopEnd : kEpilogueEnd) - 1) >> 7; ++l) t.code_lines[l >> 6] |= 1ull << (l & 63);
  t_checked = {t.code_gen, ok};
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
  const auto lq = [&](u32 a) {
    ppu::v128 v;
    a &= 0x3fff0;
    for (int w = 0; w < 4; ++w) v.u32x[3 - w] = rd32(t, a + 4 * w);
    return v;
  };
  t.gpr[0] = lq(sp + 0x340);
  t.gpr[3] = ops::scalar(0);
  t.gpr[3].u32x[0] = t.gpr[3].u32x[1] = t.gpr[3].u32x[2] = 0;
  for (u32& w : t.gpr[1].u32x) w += 0x330;
  const u32 nsp = pref(1);
  for (int r = 80; r <= 94; ++r) t.gpr[r] = lq(nsp - 16 * u32(r - 79));
  t.pc = t.gpr[0].u32x[3] & 0x3fffc;
  return true;
}

}  // namespace

bool call(Thread& t) {
  if (!enabled() || t.pc != kMix8Pc || !code_ok(t)) return false;
  if (!mix8(t)) return false;
  static bool logged = false;  // once per process, to show in the log that it runs
  if (!logged) {
    logged = true;
    LOG_I("spu", "FMOD: native 8x8 mix loop in use (ACVD_FMOD_NATIVE=0 turns it off)");
  }
  return true;
}

// ---- self-test ----
namespace {

constexpr u32 kSentinel = 0x3ff00;  // return address of the test calls (never executed)

u32 be32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
u64 be64(const u8* p) { return (u64(be32(p)) << 32) | be32(p + 4); }

// The FMOD task image: an SPU ELF at EA 0x1baaa00 of the EBOOT (a PPU ELF64).
bool load_task(const std::string& eboot, std::vector<u8>& ls) {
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
    if (va <= 0x1baaa00 && 0x1baaa00 < va + fs) off = o + 0x1baaa00 - va;
  }
  if (!off || off + 0x34 > e.size() || std::memcmp(&e[off], "\x7f" "ELF", 4) != 0) return false;
  const u8* s = &e[off];
  const u32 sph = be32(s + 0x1c), sn = (u32(s[0x2c]) << 8) | s[0x2d];
  for (u32 i = 0; i < sn; ++i) {
    const u8* p = s + sph + 32 * i;
    const u32 type = be32(p), o = be32(p + 4), va = be32(p + 8), fs = be32(p + 16);
    if (type == 1 && va + fs <= kLsSize && off + o + fs <= e.size()) std::memcpy(&ls[va], s + o, fs);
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

}  // namespace

int selftest(const std::string& eboot) {
  _mm_setcsr(_mm_getcsr() | 0xE040);  // the SPU host thread's FTZ + DAZ + round toward zero
  std::vector<u8> img(kLsSize);
  if (!load_task(eboot, img)) {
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

}  // namespace rt::spu::fmod
