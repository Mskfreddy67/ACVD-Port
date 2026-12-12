// Native versions of hot functions of the EdgeGeometry SPU job (roadmap step 6).
//
// Verdict Day's geometry runs as cellSpursJobQueue jobs on SPURS kernels 1-3; the job is Sony's
// EdgeGeometry library (eboot.elf, file offset 0x1b6fc00 in BLUS31194) and is loaded at LS 0x7c00
// or 0x34300. Most of the job's time is in a few library functions (notes/findings.md,
// 2026-12-12: normalize 25%, skin 24%, transform 16%, cull 12% of the job code). They are run
// here as plain SSE code on the same numbers.
//
// The idea and the function offsets come from OveredV, the Armored Core V port on the same engine
// (shameless-vibecoder/OveredV, port/acv_edge_hooks.c, MIT license): the job there is the same
// library code with the same function offsets. The arithmetic here repeats the SPU code's own
// order of operations with this runtime's SPU float helpers (spu/spu_ops.h), so the results are
// the recompiled code's, bit for bit (selftest() checks it on a million elements per function).
#include "runtime/spu/edge_native.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <vector>

#include <immintrin.h>

#include "runtime/log.h"
#include "spu/spu_ops.h"

namespace rt::spu {
// Runs the SPU code from t.pc until it reaches `stop_pc` (spu_interp.cpp). False if it did not
// within `max_blocks` chunk runs or the program stopped.
bool run_to(Thread& t, u32 stop_pc, u64 max_blocks);
}  // namespace rt::spu

namespace rt::spu::edge {
namespace {

namespace ops = ::spu::ops;

// A hash of code bytes, eight at a time (checked on every call after a new job image: fast).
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

// ---- SPU single precision on four lanes, as the recompiled code computes it ----
inline __m128 fm(__m128 a, __m128 b) { return ops::xf_fix(2, a, b, b, _mm_mul_ps(a, b)); }
inline __m128 fma(__m128 a, __m128 b, __m128 c) { return ops::xf_fix(3, a, b, c, _mm_fmadd_ps(a, b, c)); }
inline __m128 frsqest(__m128 a) { return _mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(_mm_andnot_ps(_mm_set1_ps(-0.0f), a))); }

// Big-endian float4 in LS <-> host lanes (lane k = element k).
inline __m128 load_be(const u8* p) {
  const __m128i bswap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  return _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), bswap));
}
inline void store_be(u8* p, __m128 v) {
  const __m128i bswap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(p), _mm_shuffle_epi8(_mm_castps_si128(v), bswap));
}

// ---- edgeGeomNormalizeUniformTable(float4* table, u32 count) ----
// Normalizes x, y, z of (count + 7) & ~7 elements in place; w is kept as it is.
constexpr u32 kNormalizeLen = 0x2fc;  // through its return (bi $0 at +0xe58)
constexpr u64 kNormalizeHash = 0xeb6eaf7930ded652ull;

// Eight elements with AVX when no number is in the SPU's extended range (exponent 255): then
// xf_fix leaves every result as the plain IEEE one, so the same operations on eight lanes give
// the same bits.
bool normalize8(u8* q) {
  const __m256i bswap = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 3, 2, 1, 0, 7, 6, 5, 4,
                                         11, 10, 9, 8, 15, 14, 13, 12);
  const __m256i exp_m = _mm256_set1_epi32(0x7f800000);
  auto ld = [&](int k) {  // elements k and k + 4
    return _mm256_castsi256_ps(_mm256_shuffle_epi8(
        _mm256_setr_m128i(_mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16 * k)),
                          _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16 * (k + 4)))),
        bswap));
  };
  __m256 x = ld(0), y = ld(1), z = ld(2), w = ld(3);
  // 4x4 transposes in both 128-bit halves.
  __m256 t0 = _mm256_unpacklo_ps(x, y), t1 = _mm256_unpackhi_ps(x, y), t2 = _mm256_unpacklo_ps(z, w),
         t3 = _mm256_unpackhi_ps(z, w);
  x = _mm256_shuffle_ps(t0, t2, 0x44);
  y = _mm256_shuffle_ps(t0, t2, 0xee);
  z = _mm256_shuffle_ps(t1, t3, 0x44);
  w = _mm256_shuffle_ps(t1, t3, 0xee);
  const __m256 d2 = _mm256_fmadd_ps(z, z, _mm256_fmadd_ps(y, y, _mm256_mul_ps(x, x)));
  // A zero length (also tiny x, y, z whose squares flush to zero): rsqrt(0) is the SPU's largest
  // number, 2^128 (an IEEE infinity's bits), and x * 2^128 is exact for such small x: two exact
  // multiplications by 2^64 give it without the extended range.
  const __m256 zero_len =
      _mm256_castsi256_ps(_mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(d2), exp_m), _mm256_setzero_si256()));
  const __m256 two64 = _mm256_set1_ps(18446744073709551616.0f);
  __m256 inv = _mm256_div_ps(_mm256_set1_ps(1.0f), _mm256_sqrt_ps(_mm256_andnot_ps(_mm256_set1_ps(-0.0f), d2)));
  inv = _mm256_blendv_ps(inv, two64, zero_len);
  const __m256 again = _mm256_blendv_ps(_mm256_set1_ps(1.0f), two64, zero_len);
  // The extended-range product (xf_slow) gives +0 for a zero, never -0.
  auto prod = [&](__m256 v) {
    const __m256 r = _mm256_mul_ps(_mm256_mul_ps(v, inv), again);
    const __m256 zero = _mm256_castsi256_ps(
        _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(r), _mm256_set1_epi32(0x7fffffff)), _mm256_setzero_si256()));
    return _mm256_andnot_ps(_mm256_and_ps(_mm256_and_ps(zero, zero_len), _mm256_set1_ps(-0.0f)), r);
  };
  const __m256 nx = prod(x), ny = prod(y), nz = prod(z);
  auto big = [&](__m256 v) { return _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(v), exp_m), exp_m); };
  const __m256i any = _mm256_or_si256(_mm256_or_si256(_mm256_or_si256(big(x), big(y)), _mm256_or_si256(big(z), big(d2))),
                                      _mm256_or_si256(_mm256_or_si256(big(inv), big(nx)), _mm256_or_si256(big(ny), big(nz))));
  if (!_mm256_testz_si256(any, any)) return false;  // some lane needs the SPU's extended range
  const __m256i w_den = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(w), exp_m), _mm256_setzero_si256());
  w = _mm256_andnot_ps(_mm256_and_ps(_mm256_castsi256_ps(w_den), _mm256_castsi256_ps(_mm256_set1_epi32(0x7fffffff))), w);
  t0 = _mm256_unpacklo_ps(nx, ny);
  t1 = _mm256_unpackhi_ps(nx, ny);
  t2 = _mm256_unpacklo_ps(nz, w);
  t3 = _mm256_unpackhi_ps(nz, w);
  const __m256 o0 = _mm256_shuffle_ps(t0, t2, 0x44), o1 = _mm256_shuffle_ps(t0, t2, 0xee),
               o2 = _mm256_shuffle_ps(t1, t3, 0x44), o3 = _mm256_shuffle_ps(t1, t3, 0xee);
  auto st = [&](int k, __m256 v) {
    const __m256i b = _mm256_shuffle_epi8(_mm256_castps_si256(v), bswap);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(q + 16 * k), _mm256_castsi256_si128(b));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(q + 16 * (k + 4)), _mm256_extracti128_si256(b, 1));
  };
  st(0, o0);
  st(1, o1);
  st(2, o2);
  st(3, o3);
  return true;
}

void normalize_table(u8* p, u32 n) {
  const __m128i exp_m = _mm_set1_epi32(0x7f800000);
  for (u32 i = 0; i < n; i += 4) {
    u8* q = p + i * 16;
    if ((i & 7) == 0 && i + 8 <= n && normalize8(q)) {
      i += 4;
      continue;
    }
    __m128 x = load_be(q), y = load_be(q + 16), z = load_be(q + 32), w = load_be(q + 48);
    _MM_TRANSPOSE4_PS(x, y, z, w);
    const __m128 d2 = fma(z, z, fma(y, y, fm(x, x)));
    // No Newton step here (OveredV's ACV code had one): x * rsqrt(d2), as the SPU code does.
    const __m128 inv = frsqest(d2);
    x = fm(x, inv);
    y = fm(y, inv);
    z = fm(z, inv);
    // w goes through the SPU code's arithmetic too: a denormal becomes a zero of the same sign.
    const __m128i w_den = _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(w), exp_m), _mm_setzero_si128());
    w = _mm_andnot_ps(_mm_and_ps(_mm_castsi128_ps(w_den), _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff))), w);
    _MM_TRANSPOSE4_PS(x, y, z, w);
    store_be(q, x);
    store_be(q + 16, y);
    store_be(q + 32, z);
    store_be(q + 48, w);
  }
}

bool normalize(Thread& t) {
  const u32 table = t.gpr[3].u32x[3], count = t.gpr[4].u32x[3];
  if (count == 0 || count > 16384 || (table & 15)) return false;
  const u32 n = (count + 7) & ~7u;
  if (table >= kLsSize || n * 16 > kLsSize - table) return false;
  normalize_table(t.ls + table, n);
  note_ls_write(t, table, n * 16);
  return true;
}

// ---- dispatch ----
struct Fn {
  u32 off, len;
  u64 hash;
  bool (*run)(Thread&);
};
constexpr Fn kFns[] = {{kNormalizeOff, kNormalizeLen, kNormalizeHash, normalize}};

// Per SPU thread: whether the code at a hooked address was the expected one, as of code_gen.
struct Checked {
  u32 pc = 0;
  u64 gen = 0;
  bool ok = false;
};
thread_local Checked t_checked[4];

bool enabled() {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_EDGE_NATIVE");
    return !e || std::strcmp(e, "0") != 0;
  }();
  return on;
}

bool code_ok(Thread& t, u32 pc, const Fn& f) {
  Checked* slot = nullptr;
  for (Checked& c : t_checked)
    if (c.pc == pc) slot = &c;
  if (slot && slot->gen == t.code_gen) return slot->ok;
  if (!slot) {
    slot = &t_checked[0];
    for (Checked& c : t_checked)
      if (c.pc == 0) slot = &c;
  }
  const bool ok = pc + f.len <= kLsSize && code_hash(t.ls + pc, f.len) == f.hash;
  // Mark the function's lines as code, so a job image loaded over it bumps code_gen.
  if (ok)
    for (u32 l = pc >> 7; l <= (pc + f.len - 1) >> 7; ++l) t.code_lines[l >> 6] |= 1ull << (l & 63);
  *slot = {pc, t.code_gen, ok};
  return ok;
}

}  // namespace

bool call(Thread& t) {
  if (!enabled()) return false;
  const u32 pc = t.pc;
  const u32 off = pc >= kSlotB ? pc - kSlotB : pc - kSlotA;
  for (const Fn& f : kFns) {
    if (f.off != off) continue;
    if (!code_ok(t, pc, f) || !f.run(t)) return false;
    t.pc = t.gpr[0].u32x[3] & 0x3fffc;
    return true;
  }
  return false;
}

// ---- self-test ----
namespace {

constexpr u32 kSentinel = 0x3ff00;  // return address of the test calls (never executed)

struct Rig {
  std::unique_ptr<Thread> ref = std::make_unique<Thread>(), nat = std::make_unique<Thread>();
};

// Float bit patterns that exercise the edges: zero, -0, denormals, the extended range (exponent
// 255, a number on the SPU), values whose squares overflow or underflow.
u32 edge_float(std::mt19937& r) {
  static const u32 k[] = {0x00000000, 0x80000000, 0x00000001, 0x807fffff, 0x00800000, 0x3f800000, 0xbf800000,
                          0x7f7fffff, 0xff7fffff, 0x7f800000, 0xff800000, 0x7fffffff, 0x7fc00000, 0x5f800000,
                          0x1f800000, 0x20000000, 0x1e000000, 0x60000000, 0x3f3504f3, 0x34000000};
  return k[r() % (sizeof k / sizeof k[0])];
}

int test_normalize(Rig& g, u32 slot, std::mt19937& rng) {
  constexpr u32 kTable = 0x13000, kGuard = 0x400;  // between the two slots
  constexpr u32 kMaxN = (kSlotB - kTable - kGuard) / 16;
  u64 verts = 0, cases = 0, bad = 0;
  std::uniform_real_distribution<float> u(-100.0f, 100.0f);
  while (verts < 1000000) {
    // Counts: every small count first, then random ones up to the space between the slots.
    u32 count = cases < 40 ? u32(cases + 1) : 1 + rng() % std::min<u32>(4096, kMaxN - 8);
    const u32 n = (count + 7) & ~7u;
    const int kind = cases < 40 ? 0 : int(rng() % 4);  // 0 mixed, 1 normal, 2 tiny, 3 huge
    std::vector<u8> in(n * 16 + kGuard);
    for (size_t i = 0; i < in.size(); i += 4) {
      u32 b;
      float f;
      switch (kind) {
        case 1: f = u(rng); std::memcpy(&b, &f, 4); break;
        case 2: f = u(rng) * 1e-21f; std::memcpy(&b, &f, 4); break;
        case 3: f = u(rng) * 1e19f; std::memcpy(&b, &f, 4); break;
        default: if (rng() % 4 == 0) b = edge_float(rng); else { f = u(rng); std::memcpy(&b, &f, 4); } break;
      }
      b = __builtin_bswap32(b);
      std::memcpy(&in[i], &b, 4);
    }
    for (Thread* t : {g.ref.get(), g.nat.get()}) {
      std::memcpy(t->ls + kTable, in.data(), in.size());
      t->gpr[3] = ops::scalar(kTable);
      t->gpr[4] = ops::scalar(count);
      t->gpr[0] = ops::scalar(kSentinel);
      t->gpr[1] = ops::scalar(0x3fe00);
      t->pc = slot + kNormalizeOff;
    }
    if (!run_to(*g.ref, kSentinel, 1u << 20)) {
      std::printf("normalize: the SPU code did not return (count %u)\n", count);
      return 1;
    }
    if (!call(*g.nat) || g.nat->pc != kSentinel) {
      std::printf("normalize: the native version did not run (count %u)\n", count);
      return 1;
    }
    if (std::memcmp(g.ref->ls + kTable, g.nat->ls + kTable, in.size()) != 0) {
      if (bad++ < 5)
        for (u32 i = 0; i < in.size(); i += 4)
          if (std::memcmp(g.ref->ls + kTable + i, g.nat->ls + kTable + i, 4)) {
            u32 a, b, x;
            std::memcpy(&a, g.ref->ls + kTable + i, 4);
            std::memcpy(&b, g.nat->ls + kTable + i, 4);
            std::memcpy(&x, &in[i], 4);
            std::printf("normalize: count %u kind %d: element %u.%u: input %08x, SPU %08x, native %08x\n", count, kind,
                        i / 16, (i / 4) & 3, __builtin_bswap32(x), __builtin_bswap32(a), __builtin_bswap32(b));
            break;
          }
    }
    verts += n;
    ++cases;
  }
  std::printf("normalize, slot %05x: %llu calls, %llu elements, %llu differ\n", slot, (unsigned long long)cases,
              (unsigned long long)verts, (unsigned long long)bad);
  return bad ? 1 : 0;
}

}  // namespace

int selftest(const std::string& eboot, u64 job_offset) {
  _mm_setcsr(_mm_getcsr() | 0xE040);  // the SPU host thread's FTZ + DAZ + round toward zero
  std::ifstream f(eboot, std::ios::binary);
  if (!f) {
    std::printf("cannot open %s\n", eboot.c_str());
    return 2;
  }
  std::vector<u8> job(kSlotB - kSlotA);
  f.seekg(std::streamoff(job_offset));
  f.read(reinterpret_cast<char*>(job.data()), std::streamsize(job.size()));
  if (!f) {
    std::printf("cannot read the job image at 0x%llx\n", (unsigned long long)job_offset);
    return 2;
  }
  int rc = 0;
  for (u32 slot : {kSlotA, kSlotB}) {
    Rig g;
    for (Thread* t : {g.ref.get(), g.nat.get()}) std::memcpy(t->ls + slot, job.data(), std::min<size_t>(job.size(), kLsSize - slot));
    std::mt19937 rng(12345 + slot);
    if (code_hash(g.ref->ls + slot + kNormalizeOff, kNormalizeLen) != kNormalizeHash) {
      std::printf("the job image at 0x%llx is not the expected one\n", (unsigned long long)job_offset);
      return 2;
    }
    rc |= test_normalize(g, slot, rng);
  }
  std::printf(rc ? "FAILED\n" : "all equal\n");
  return rc;
}

}  // namespace rt::spu::edge
