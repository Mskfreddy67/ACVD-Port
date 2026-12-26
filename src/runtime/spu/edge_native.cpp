// Native versions of hot functions of the EdgeGeometry SPU job (roadmap step 6).
//
// Verdict Day's geometry runs as cellSpursJobQueue jobs on SPURS kernels 1-3; the job is Sony's
// EdgeGeometry library (eboot.elf, file offset 0x1b6fc00 in BLUS31194) and is loaded at LS 0x7c00
// or 0x34300. Most of the job's time is in a few library functions (notes/findings.md,
// 2026-12-12: normalize 25%, skin 24%, transform 16%, cull 12% of the job code). They are run
// here as SSE / AVX code on the same numbers.
//
// The idea and the function offsets come from OveredV, the Armored Core V port on the same engine
// (shameless-vibecoder/OveredV, port/acv_edge_hooks.c, MIT license): the job there is the same
// library code with the same function offsets. The arithmetic here repeats the SPU code's own
// order of operations with this runtime's SPU float helpers (spu/spu_ops.h), so the results are
// the recompiled code's, bit for bit (selftest() checks it on a million elements per function).
#include "runtime/spu/edge_native.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <vector>

#include <immintrin.h>

#include "common/bytes.h"
#include "runtime/ab_switch.h"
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
// (always inlined: called out of line, every __m128 goes through memory on this ABI, 3x slower)
// ops::xf_slow on all four lanes at once: the same decoding to double, the same double
// arithmetic (round toward zero, as the SPU threads' MXCSR sets it; the products are exact) and
// the same encoding, so the same bits. Used for lanes with exponent 255, which in some job data
// (tangent tables of meshes without tangents) is most of them.
inline __m256d xf_dec4(__m128i b) {
  const __m256i w = _mm256_cvtepu32_epi64(b);
  const __m256i e = _mm256_and_si256(_mm256_srli_epi64(w, 23), _mm256_set1_epi64x(0xff));
  const __m256i d = _mm256_or_si256(
      _mm256_or_si256(_mm256_slli_epi64(_mm256_srli_epi64(w, 31), 63), _mm256_slli_epi64(_mm256_add_epi64(e, _mm256_set1_epi64x(1023 - 127)), 52)),
      _mm256_slli_epi64(_mm256_and_si256(w, _mm256_set1_epi64x(0x7fffff)), 29));
  return _mm256_castsi256_pd(_mm256_andnot_si256(_mm256_cmpeq_epi64(e, _mm256_setzero_si256()), d));
}
inline __m128i xf_enc4(__m256d v) {
  const __m256i d = _mm256_castpd_si256(v);
  const __m256i s = _mm256_slli_epi64(_mm256_srli_epi64(d, 63), 31);
  const __m256i e = _mm256_sub_epi64(_mm256_and_si256(_mm256_srli_epi64(d, 52), _mm256_set1_epi64x(0x7ff)), _mm256_set1_epi64x(1023 - 127));
  __m256i r = _mm256_or_si256(_mm256_or_si256(s, _mm256_slli_epi64(e, 23)), _mm256_and_si256(_mm256_srli_epi64(d, 29), _mm256_set1_epi64x(0x7fffff)));
  const __m256i over = _mm256_cmpgt_epi64(e, _mm256_set1_epi64x(255));
  r = _mm256_blendv_epi8(r, _mm256_or_si256(s, _mm256_set1_epi64x(0x7fffffff)), over);
  r = _mm256_andnot_si256(_mm256_cmpgt_epi64(_mm256_set1_epi64x(1), e), r);  // e <= 0: +0
  // The low 32 bits of each 64-bit lane, in order.
  const __m256i lo = _mm256_permutevar8x32_epi32(r, _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6));
  return _mm256_castsi256_si128(lo);
}
[[gnu::noinline]] __m128 xf_vec(int op, __m128 a, __m128 b, __m128 c, __m128 r) {
  const __m128i e = _mm_set1_epi32(0x7f800000);
  auto big = [&](__m128 x) { return _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(x), e), e); };
  const __m128i m = _mm_or_si128(_mm_or_si128(big(a), big(b)), _mm_or_si128(big(c), big(r)));
  const __m256d x = xf_dec4(_mm_castps_si128(a)), y = xf_dec4(_mm_castps_si128(b)), z = xf_dec4(_mm_castps_si128(c));
  __m256d v;
  switch (op) {
    case 0: v = _mm256_add_pd(x, y); break;
    case 1: v = _mm256_sub_pd(x, y); break;
    case 2: v = _mm256_mul_pd(x, y); break;
    case 3: v = _mm256_add_pd(_mm256_mul_pd(x, y), z); break;
    case 4: v = _mm256_sub_pd(_mm256_mul_pd(x, y), z); break;
    default: v = _mm256_sub_pd(z, _mm256_mul_pd(x, y)); break;  // 5
  }
  return _mm_castsi128_ps(_mm_blendv_epi8(_mm_castps_si128(r), xf_enc4(v), m));
}
[[gnu::always_inline]] inline __m128 xf(int op, __m128 a, __m128 b, __m128 c, __m128 r) {
  const __m128i e = _mm_set1_epi32(0x7f800000);
  auto big = [&](__m128 x) { return _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(x), e), e); };
  const __m128i m = _mm_or_si128(_mm_or_si128(big(a), big(b)), _mm_or_si128(big(c), big(r)));
  if (__builtin_expect(_mm_testz_si128(m, m), 1)) return r;
  return xf_vec(op, a, b, c, r);
}
[[gnu::always_inline]] inline __m128 fm(__m128 a, __m128 b) { return xf(2, a, b, b, _mm_mul_ps(a, b)); }
[[gnu::always_inline]] inline __m128 fma(__m128 a, __m128 b, __m128 c) { return xf(3, a, b, c, _mm_fmadd_ps(a, b, c)); }
[[gnu::always_inline]] inline __m128 fm4(__m128 a, __m128 b) { return fm(a, b); }
[[gnu::always_inline]] inline __m128 fma4(__m128 a, __m128 b, __m128 c) { return fma(a, b, c); }
[[gnu::always_inline]] inline __m128 fs(__m128 a, __m128 b) { return xf(1, a, b, b, _mm_sub_ps(a, b)); }
[[gnu::always_inline]] inline __m128 fms(__m128 a, __m128 b, __m128 c) { return xf(4, a, b, c, _mm_fmsub_ps(a, b, c)); }
[[gnu::always_inline]] inline __m128 fnms(__m128 a, __m128 b, __m128 c) { return xf(5, a, b, c, _mm_fnmadd_ps(a, b, c)); }
inline __m128 frest(__m128 a) { return _mm_div_ps(_mm_set1_ps(1.0f), a); }
inline __m128i fcgt(__m128 a, __m128 b) { return _mm_cmpgt_epi32(ops::xf_key(a), ops::xf_key(b)); }
inline u32 be32(const u8* p) {
  u32 v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}
inline u16 be16(const u8* p) { return u16((u16(p[0]) << 8) | p[1]); }
inline void put_be16(u8* p, u16 v) {
  p[0] = u8(v >> 8);
  p[1] = u8(v);
}
inline void put_be32(u8* p, u32 v) {
  v = __builtin_bswap32(v);
  std::memcpy(p, &v, 4);
}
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
  // Exponent 255 in x, y or z makes d2 infinite or NaN. With d2 finite, nothing else can get there:
  // inv is at most 2^64 (2^63 for a normal d2), |x * inv| is about |x| / sqrt(d2) <= 1, and a
  // zero length means x^2 < 2^-126, so x * 2^128 < 2^65. So d2 stands for all eight values.
  __m256i any = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(d2), exp_m), exp_m);
  if (!ab::skinchk_on()) {  // ACVD_SKIN_FASTCHECK=0: every value checked
    auto big = [&](__m256 v) { return _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(v), exp_m), exp_m); };
    any = _mm256_or_si256(_mm256_or_si256(_mm256_or_si256(big(x), big(y)), _mm256_or_si256(big(z), big(d2))),
                          _mm256_or_si256(_mm256_or_si256(big(inv), big(nx)), _mm256_or_si256(big(ny), big(nz))));
  }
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

// ---- edgeGeomTransformVertexesForCull(EdgeGeomSpuContext* ctx) ----
// Transforms the context's vertexes by viewProjection * localToWorld, divides by |w| and applies
// the viewport, and writes {screen x, screen y, clip flags, 0} per vertex into a uniform table.
// Context: +0x00 byte & 15 = output table index, +0x06 32 bits & 0x3ffff = vertex count,
// +0x10 table addresses, +0x5c input positions, +0xa0 localToWorld (3 rows), +0xd0 u16 scissor
// x, y, w, h, +0xd8 near, far, +0xe0 viewProjection (4 rows), +0x120 viewport scale, +0x130
// offset. The order of operations is the SPU code's (read off a symbolic run of it).
constexpr u32 kTransformLen = 0x3e0;  // through its return (bi $0 at +0x49b8) and an lnop
constexpr u64 kTransformHash = 0xed5ff8d1546f1fa4ull;

bool transform(Thread& t) {
  const u32 eg = t.gpr[3].u32x[3];
  if ((eg & 15) || eg > kLsSize - 0x140) return false;
  const u8* c = t.ls + eg;
  const u32 count = be32(c + 6) & 0x3ffff;
  if (count == 0) return false;  // the software-pipelined loop then stores values left in registers
  const u32 n = (count + 3) & ~3u;
  const u32 out = be32(c + 0x10 + (c[0] & 15) * 4), in = be32(c + 0x5c), bytes = n * 16;
  if ((out & 15) || (in & 15) || out >= kLsSize || in >= kLsSize || bytes > kLsSize - out || bytes > kLsSize - in)
    return false;
  if (out != in && out < in + bytes && in < out + bytes) return false;  // a partial overlap: order matters
  const u32 sp = t.gpr[1].u32x[3] & 0x3fff0;
  if (sp < 0x40) return false;

  // M = viewProjection * (localToWorld with a fourth row 0 0 0 1), row by row.
  const __m128 l0 = load_be(c + 0xa0), l1 = load_be(c + 0xb0), l2 = load_be(c + 0xc0);
  const __m128 l3 = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
  __m128 m[4];
  for (int r = 0; r < 4; ++r) {
    const __m128 vp = load_be(c + 0xe0 + 16 * r);
    const __m128 a = _mm_shuffle_ps(vp, vp, 0x00), b = _mm_shuffle_ps(vp, vp, 0x55), d = _mm_shuffle_ps(vp, vp, 0xaa),
                 e = _mm_shuffle_ps(vp, vp, 0xff);
    m[r] = fma(e, l3, fma(d, l2, fma(b, l1, fm(a, l0))));
  }
  auto splat = [](__m128 v, int k) {
    switch (k) {
      case 0: return _mm_shuffle_ps(v, v, 0x00);
      case 1: return _mm_shuffle_ps(v, v, 0x55);
      case 2: return _mm_shuffle_ps(v, v, 0xaa);
      default: return _mm_shuffle_ps(v, v, 0xff);
    }
  };
  __m128 mx[4], my[4], mz[4], mw[4];
  for (int k = 0; k < 4; ++k) {
    mx[k] = splat(m[0], k);
    my[k] = splat(m[1], k);
    mz[k] = splat(m[2], k);
    mw[k] = splat(m[3], k);
  }
  const __m128 scale = load_be(c + 0x120), offset = load_be(c + 0x130);
  const __m128 sclx = splat(scale, 0), scly = splat(scale, 1), sclz = splat(scale, 2);
  const __m128 offx = splat(offset, 0), offy = splat(offset, 1), offz = splat(offset, 2);
  const u32 sc_x = (c[0xd0] << 8) | c[0xd1], sc_y = (c[0xd2] << 8) | c[0xd3];
  const u32 sc_w = (c[0xd4] << 8) | c[0xd5], sc_h = (c[0xd6] << 8) | c[0xd7];
  const __m128 min_x = _mm_set1_ps(float(sc_x)), min_y = _mm_set1_ps(float(sc_y));
  const __m128 max_x = _mm_set1_ps(float((sc_x + sc_w) & 0xffff)), max_y = _mm_set1_ps(float((sc_y + sc_h) & 0xffff));
  const __m128 depth = load_be(c + 0xd0);  // lanes 2, 3: near, far
  const __m128 near_ = splat(depth, 2), far_ = splat(depth, 3);
  const __m128 swap = _mm_castsi128_ps(fcgt(near_, far_));
  const __m128 min_z = _mm_blendv_ps(near_, far_, swap), max_z = _mm_blendv_ps(far_, near_, swap);
  const __m128 one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps(), sign = _mm_set1_ps(-0.0f);
  auto bit = [](__m128i mask, int b) { return _mm_and_si128(mask, _mm_set1_epi32(b)); };

  // The SPU code saves $80 and $126 and links a stack frame; the same bytes go below the stack.
  ops::store_ls(t, sp - 0x10, t.gpr[80]);
  ops::store_ls(t, sp - 0x20, t.gpr[126]);
  ops::store_ls(t, sp - 0x40, t.gpr[1]);
  // Eight vertexes with AVX while no operand or result is in the SPU's extended range (then
  // every xf_fix above returns the plain IEEE result); the constants are checked once here.
  auto big4 = [](__m128 v) {
    const __m128i e = _mm_set1_epi32(0x7f800000);
    return _mm_movemask_epi8(_mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(v), e), e)) != 0;
  };
  bool wide = true;
  for (int k = 0; k < 4; ++k) wide = wide && !big4(m[k]);
  wide = wide && !big4(scale) && !big4(offset);
  const __m256i bswap8 = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 3, 2, 1, 0, 7, 6, 5, 4,
                                          11, 10, 9, 8, 15, 14, 13, 12);
  auto w8 = [](__m128 v) { return _mm256_set_m128(v, v); };
  __m256 mx8[4], my8[4], mz8[4], mw8[4];
  for (int k = 0; k < 4; ++k) mx8[k] = w8(mx[k]), my8[k] = w8(my[k]), mz8[k] = w8(mz[k]), mw8[k] = w8(mw[k]);
  const __m256 sclx8 = w8(sclx), scly8 = w8(scly), sclz8 = w8(sclz), offx8 = w8(offx), offy8 = w8(offy), offz8 = w8(offz);
  auto key8 = [](__m256 x) {
    const __m256i b = _mm256_castps_si256(x);
    const __m256i z = _mm256_cmpeq_epi32(_mm256_and_si256(b, _mm256_set1_epi32(0x7f800000)), _mm256_setzero_si256());
    const __m256i mag = _mm256_andnot_si256(z, _mm256_and_si256(b, _mm256_set1_epi32(0x7fffffff)));
    const __m256i neg = _mm256_srai_epi32(b, 31);
    return _mm256_sub_epi32(_mm256_xor_si256(mag, neg), neg);
  };
  const __m256i kmax_x = key8(w8(max_x)), kmin_x = key8(w8(min_x)), kmax_y = key8(w8(max_y)), kmin_y = key8(w8(min_y)),
                kmax_z = key8(w8(max_z)), kmin_z = key8(w8(min_z)), kzero = _mm256_setzero_si256();
  auto bit8 = [](__m256i mask, int b) { return _mm256_and_si256(mask, _mm256_set1_epi32(b)); };
  auto run8 = [&](u32 i) {
    const u8* q = t.ls + in + i * 16;
    auto ld = [&](int k) {
      return _mm256_castsi256_ps(_mm256_shuffle_epi8(
          _mm256_setr_m128i(_mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16 * k)),
                            _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16 * (k + 4)))),
          bswap8));
    };
    __m256 x = ld(0), y = ld(1), z = ld(2), w = ld(3);
    __m256 t0 = _mm256_unpacklo_ps(x, y), t1 = _mm256_unpackhi_ps(x, y), t2 = _mm256_unpacklo_ps(z, w),
           t3 = _mm256_unpackhi_ps(z, w);
    x = _mm256_shuffle_ps(t0, t2, 0x44);
    y = _mm256_shuffle_ps(t0, t2, 0xee);
    z = _mm256_shuffle_ps(t1, t3, 0x44);
    const __m256i e = _mm256_set1_epi32(0x7f800000);
    __m256i any = _mm256_setzero_si256();
    auto chk = [&](__m256 v) {
      any = _mm256_or_si256(any, _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(v), e), e));
      return v;
    };
    chk(x), chk(y), chk(z);
    auto row = [&](const __m256* mr) {
      const __m256 a0 = chk(_mm256_fmadd_ps(x, mr[0], mr[3]));
      const __m256 a1 = chk(_mm256_fmadd_ps(y, mr[1], a0));
      return chk(_mm256_fmadd_ps(z, mr[2], a1));
    };
    const __m256 cx = row(mx8), cy = row(my8), cz = row(mz8), cw = row(mw8);
    const __m256 r = chk(_mm256_div_ps(_mm256_set1_ps(1.0f), cw));
    const __m256 inv = chk(_mm256_fmadd_ps(chk(_mm256_fnmadd_ps(r, cw, _mm256_set1_ps(1.0f))), r, r));
    const __m256 sw = _mm256_and_ps(cw, _mm256_set1_ps(-0.0f));
    const __m256 sx = chk(_mm256_fmadd_ps(_mm256_xor_ps(chk(_mm256_mul_ps(cx, inv)), sw), sclx8, offx8));
    const __m256 sy = chk(_mm256_fmadd_ps(_mm256_xor_ps(chk(_mm256_mul_ps(cy, inv)), sw), scly8, offy8));
    const __m256 sz = chk(_mm256_fmadd_ps(_mm256_xor_ps(chk(_mm256_mul_ps(cz, inv)), sw), sclz8, offz8));
    if (!_mm256_testz_si256(any, any)) return false;
    const __m256i ksx = key8(sx), ksy = key8(sy), ksz = key8(sz);
    const __m256i flags = _mm256_or_si256(
        _mm256_or_si256(_mm256_or_si256(bit8(_mm256_cmpgt_epi32(ksx, kmax_x), 0x80), bit8(_mm256_cmpgt_epi32(kmin_x, ksx), 0x40)),
                        _mm256_or_si256(bit8(_mm256_cmpgt_epi32(ksy, kmax_y), 0x20), bit8(_mm256_cmpgt_epi32(kmin_y, ksy), 0x10))),
        _mm256_or_si256(_mm256_or_si256(bit8(_mm256_cmpgt_epi32(ksz, kmax_z), 0x08), bit8(_mm256_cmpgt_epi32(kmin_z, ksz), 0x04)),
                        bit8(_mm256_cmpgt_epi32(key8(cw), kzero), 0x02)));
    const __m256 fl = _mm256_castsi256_ps(flags), zr = _mm256_setzero_ps();
    t0 = _mm256_unpacklo_ps(sx, sy);
    t1 = _mm256_unpackhi_ps(sx, sy);
    t2 = _mm256_unpacklo_ps(fl, zr);
    t3 = _mm256_unpackhi_ps(fl, zr);
    u8* d = t.ls + out + i * 16;
    auto st = [&](int k, __m256 v) {
      const __m256i b = _mm256_shuffle_epi8(_mm256_castps_si256(v), bswap8);
      _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 16 * k), _mm256_castsi256_si128(b));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 16 * (k + 4)), _mm256_extracti128_si256(b, 1));
    };
    st(0, _mm256_shuffle_ps(t0, t2, 0x44));
    st(1, _mm256_shuffle_ps(t0, t2, 0xee));
    st(2, _mm256_shuffle_ps(t1, t3, 0x44));
    st(3, _mm256_shuffle_ps(t1, t3, 0xee));
    return true;
  };
  for (u32 i = 0; i < n; i += 4) {
    if (wide && (i & 7) == 0 && i + 8 <= n && run8(i)) {
      i += 4;
      continue;
    }
    const u8* s = t.ls + in + i * 16;
    __m128 x = load_be(s), y = load_be(s + 16), z = load_be(s + 32), w = load_be(s + 48);
    _MM_TRANSPOSE4_PS(x, y, z, w);
    const __m128 cx = fma(z, mx[2], fma(y, mx[1], fma(x, mx[0], mx[3])));
    const __m128 cy = fma(z, my[2], fma(y, my[1], fma(x, my[0], my[3])));
    const __m128 cz = fma(z, mz[2], fma(y, mz[1], fma(x, mz[0], mz[3])));
    const __m128 cw = fma(z, mw[2], fma(y, mw[1], fma(x, mw[0], mw[3])));
    const __m128 r = frest(cw);
    const __m128 inv = fma(fnms(r, cw, one), r, r);
    const __m128 sw = _mm_and_ps(cw, sign);
    const __m128 sx = fma(_mm_xor_ps(fm(cx, inv), sw), sclx, offx);
    const __m128 sy = fma(_mm_xor_ps(fm(cy, inv), sw), scly, offy);
    const __m128 sz = fma(_mm_xor_ps(fm(cz, inv), sw), sclz, offz);
    const __m128i flags = _mm_or_si128(
        _mm_or_si128(_mm_or_si128(bit(fcgt(sx, max_x), 0x80), bit(fcgt(min_x, sx), 0x40)),
                     _mm_or_si128(bit(fcgt(sy, max_y), 0x20), bit(fcgt(min_y, sy), 0x10))),
        _mm_or_si128(_mm_or_si128(bit(fcgt(sz, max_z), 0x08), bit(fcgt(min_z, sz), 0x04)), bit(fcgt(cw, zero), 0x02)));
    __m128 o0 = sx, o1 = sy, o2 = _mm_castsi128_ps(flags), o3 = zero;
    _MM_TRANSPOSE4_PS(o0, o1, o2, o3);
    u8* d = t.ls + out + i * 16;
    store_be(d, o0);
    store_be(d + 16, o1);
    store_be(d + 32, o2);
    store_be(d + 48, o3);
  }
  note_ls_write(t, out, bytes);
  return true;
}

// ---- edgeGeomSkinVertexes(EdgeGeomSpuContext* ctx, void* matrices, u32 matrix_count) ----
// Verdict Day uses one kind of skinning (a run on 2026-12-12 counted every call): one bone per
// vertex, uniform scaling (flavor 5), 3x4 row-major matrices, a position, a normal and a tangent
// table. Only that kind runs here; any other is left to the SPU code. The SPU code
//  - rewrites each matrix in place into Edge's diagonal layout: (m00 m11 m22 m03),
//    (m01 m12 m20 m13), (m02 m10 m21 m23);
//  - per vertex (rows 0 .. count rounded up to 4) takes the bone index from byte 3 of the normal
//    table's row and transforms with m0 = (m00 m11 m22 1), m1 = (m01 m12 m20 0),
//    m2 = (m02 m10 m21 0), t = (m03 m13 m23 0) and rot1 = (y z x w), rot2 = (z x y w):
//    position = fma(rot2(p), m2, fma(rot1(p), m1, fma(p, m0, t))), normal and tangent the same
//    with fm(v, m0) first;
//  - normalizes the tangent and the normal table (edgeGeomNormalizeUniformTable, count);
//  - sets the context's free pointer (+0x58) to the matrices and saves $0 in the caller's frame.
// It also uses the stack below $1 and the extra uniform table (table 3 for cfg0 0x83) as scratch
// for the vertexes' matrices; those bytes are dead once it returns and are not written here.
constexpr u32 kSkinLen = 0x1100;  // through its last return (bi $0 at +0x9158) and an lnop
constexpr u64 kSkinHash = 0x4feeebf0bfc8c12aull;
constexpr u32 kGetterOff = 0x1f8;  // returns the context's position table (+0x5c); skin calls it
constexpr u64 kGetterHash = 0x7205a0679ee8a62eull;

inline __m128 rot1(__m128 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 0, 2, 1)); }
inline __m128 rot2(__m128 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 1, 0, 2)); }
struct Diag {
  __m128 m0, m1, m2, t;
};
// m0 = (m00 m11 m22 1), m1 = (m01 m12 m20 0), m2 = (m02 m10 m21 0), t = (m03 m13 m23 0) from a
// matrix in the diagonal layout (big-endian, as skin leaves it in LS).
Diag diag_from_raw(const u8* m) {
  const __m128 raw0 = load_be(m), raw1 = load_be(m + 16), raw2 = load_be(m + 32);
  Diag d;
  d.m0 = _mm_blend_ps(raw0, _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f), 0x8);
  d.m1 = _mm_blend_ps(raw1, _mm_setzero_ps(), 0x8);
  d.m2 = _mm_blend_ps(raw2, _mm_setzero_ps(), 0x8);
  d.t = _mm_setr_ps(_mm_cvtss_f32(_mm_shuffle_ps(raw0, raw0, 0xff)), _mm_cvtss_f32(_mm_shuffle_ps(raw1, raw1, 0xff)),
                    _mm_cvtss_f32(_mm_shuffle_ps(raw2, raw2, 0xff)), 0.0f);
  return d;
}
// Two vertexes with AVX (a 128-bit half each, with its own bone) only while no matrix element has
// exponent 255.
bool wide_ok(const Diag* d, u32 mcnt) {
  const __m128i e4 = _mm_set1_epi32(0x7f800000);
  __m128i any = _mm_setzero_si128();
  for (u32 k = 0; k < mcnt; ++k)
    for (__m128 v : {d[k].m0, d[k].m1, d[k].m2, d[k].t})
      any = _mm_or_si128(any, _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(v), e4), e4));
  return _mm_testz_si128(any, any);
}

std::atomic<u64> g_skin_calls{0}, g_skin_lazy{0}, g_skin_finished{0};

// The code the job runs from SkinVertexes' return to its end when it outputs indexes only: the
// chunk entries seen in the m3200 fight (main +0x5410, transform and cull, the index decompression,
// the index buffer size, the output ring transaction, the index DMA (+0x1350, +0x1f28), the command
// block (+0x1650, +0x19a8) and their DMA helpers). None of it reads the normal or tangent table
// (the vertex output, +0x14A8, is not among them). Checked by hash with the rest of the code from
// +0x60 (the first function) to +0x9B70: +0x60..+0x80 every time (its line also holds header words
// the job writes), the rest once per change of its lines (code_ok).
constexpr u32 kPathCode = 0x60, kPathLine = 0x80, kPathLen = 0x9b70;
constexpr u64 kPathHeadHash = 0x08152c5f7f4e6dd9ull, kPathHash = 0x5093ed4d1478a884ull;
const std::array<u32, kPathLen / 128>& path_bits() {
  static const std::array<u32, kPathLen / 128> bits = [] {
    std::array<u32, kPathLen / 128> b{};
    for (u32 off : {0x00110, 0x00114, 0x00118, 0x00180, 0x00190, 0x00428, 0x01350, 0x01398, 0x013a0, 0x01438, 0x01460,
                    0x01468, 0x01650, 0x016a0, 0x016b0, 0x016b8, 0x01760, 0x01910, 0x01918, 0x019a8, 0x01c4c, 0x01c54,
                    0x01f28, 0x01f58, 0x0206c, 0x02074, 0x02118, 0x02478, 0x045e0, 0x049c0, 0x049d0, 0x04fe4, 0x0540c,
                    0x05610, 0x0561c, 0x05644, 0x0566c, 0x05680, 0x05688, 0x056b4, 0x056e8, 0x05700, 0x05750, 0x05780,
                    0x05ae0, 0x05c08, 0x069f0, 0x06a08, 0x06edc, 0x07ff8, 0x09160, 0x09218, 0x09228, 0x09330, 0x09398,
                    0x099a8})
      b[off >> 7] |= 1u << ((off >> 2) & 31);
    return b;
  }();
  return bits;
}

// Skins rows 0 .. n4 of one table in place (bone index from byte 3 of the normal table's row, read
// before the row is written): positions with the translation, normals and tangents without. Two
// rows with AVX while nothing reaches exponent 255, otherwise those two with the SPU arithmetic;
// each element's result is the same either way, so the tables can be done one at a time.
template <bool kPos>
void skin_rows(const Diag* d, bool wide, bool chk_new, const u8* N, u8* X, u32 n4) {
  const __m256i bswap8 = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 3, 2, 1, 0, 7, 6, 5, 4,
                                          11, 10, 9, 8, 15, 14, 13, 12);
  const __m256i fmax8 = _mm256_set1_epi32(0x7f7fffff), abs8 = _mm256_set1_epi32(0x7fffffff);
  auto ld2 = [&](const u8* q) {
    return _mm256_castsi256_ps(_mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(q)), bswap8));
  };
  auto st2 = [&](u8* q, __m256 v) {
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(q), _mm256_shuffle_epi8(_mm256_castps_si256(v), bswap8));
  };
  auto r1 = [](__m256 v) { return _mm256_shuffle_ps(v, v, _MM_SHUFFLE(3, 0, 2, 1)); };
  auto r2 = [](__m256 v) { return _mm256_shuffle_ps(v, v, _MM_SHUFFLE(3, 1, 0, 2)); };
  auto run2 = [&](u32 i) {
    const Diag& a = d[N[i * 16 + 3]];
    const Diag& b = d[N[i * 16 + 19]];
    const __m256 m0 = _mm256_set_m128(b.m0, a.m0), m1 = _mm256_set_m128(b.m1, a.m1), m2 = _mm256_set_m128(b.m2, a.m2),
                 mt = _mm256_set_m128(b.t, a.t);
    const __m256 x = ld2(X + i * 16);
    if (!chk_new) {  // ACVD_SKIN_FASTCHECK=0: every value checked
      const __m256i e8 = _mm256_set1_epi32(0x7f800000);
      __m256i any = _mm256_setzero_si256();
      auto chk = [&](__m256 v) {
        any = _mm256_or_si256(any, _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(v), e8), e8));
        return v;
      };
      chk(x);
      const __m256 first = kPos ? _mm256_fmadd_ps(x, m0, mt) : _mm256_mul_ps(x, m0);
      const __m256 xo = chk(_mm256_fmadd_ps(r2(x), m2, chk(_mm256_fmadd_ps(r1(x), m1, chk(first)))));
      if (!_mm256_testz_si256(any, any)) return false;
      st2(X + i * 16, xo);
      return true;
    }
    const __m256 first = kPos ? _mm256_fmadd_ps(x, m0, mt) : _mm256_mul_ps(x, m0);
    const __m256 xo = _mm256_fmadd_ps(r2(x), m2, _mm256_fmadd_ps(r1(x), m1, first));
    // Exponent 255 (an IEEE infinity or NaN) in an input or in a step reaches the result: each
    // input element is a factor of the first step in its own lane, each step is the next one's
    // addend, and an infinite or NaN addend gives an infinite or NaN result. So the result stands
    // for all four values. As integers the magnitudes order like the floats, with exponent 255
    // above the largest finite one.
    const __m256i over = _mm256_cmpgt_epi32(_mm256_and_si256(_mm256_castps_si256(xo), abs8), fmax8);
    if (!_mm256_testz_si256(over, over)) return false;
    st2(X + i * 16, xo);
    return true;
  };
  for (u32 i = 0; i < n4; ++i) {
    if (wide && (i & 1) == 0 && run2(i)) {
      ++i;
      continue;
    }
    const Diag& m = d[N[i * 16 + 3]];
    const __m128 x = load_be(X + i * 16);
    store_be(X + i * 16, kPos ? fma(rot2(x), m.m2, fma(rot1(x), m.m1, fma(x, m.m0, m.t)))
                              : fma(rot2(x), m.m2, fma(rot1(x), m.m1, fm(x, m.m0))));
  }
}


bool code_ok(Thread& t, u32 pc, u32 len, u64 hash);

bool skin(Thread& t) {
  const u32 base = t.pc - kSkinOff;
  if (!code_ok(t, base + kNormalizeOff, kNormalizeLen, kNormalizeHash) || !code_ok(t, base + kGetterOff, 16, kGetterHash))
    return false;
  const u32 eg = t.gpr[3].u32x[3], mats = t.gpr[4].u32x[3], mcnt = t.gpr[5].u32x[3];
  if ((eg & 15) || eg > kLsSize - 0x180) return false;
  u8* c = t.ls + eg;
  const u8 cfg0 = c[0];
  // cfg0 0x83 as in every call seen (its low bits pick the scratch table); flavor 5; matrices 3x4.
  if (cfg0 != 0x83 || (c[6] & 15) != 5 || c[7] != 0) return false;
  if (mcnt == 0 || mcnt > 256 || (mats & 15) || mats >= kLsSize || mcnt * 48 > kLsSize - mats) return false;
  const u32 count = (u32(c[8]) << 8) | c[9];
  if (count == 0) return false;
  const u32 n4 = (count + 3) & ~3u, n8 = (count + 7) & ~7u;
  const u32 pos = be32(c + 0x5c), nrm = be32(c + 0x60), tan = be32(c + 0x64);
  if (be32(c + 0x68) != 0 || !pos || !nrm || !tan) return false;
  // The scratch table (a row per vertex; the first 8 vertexes go on the stack) must not overlap
  // the others either.
  const u32 scratch = be32(c + 0x1c);
  struct Range {
    u32 a, n;
  } const r[] = {{pos, n4 * 16}, {nrm, n8 * 16}, {tan, n8 * 16}, {mats, mcnt * 48}, {eg, 0x180}, {scratch, n4 * 16}};
  for (const Range& x : r)
    if ((x.a & 15) || x.a >= kLsSize || x.n > kLsSize - x.a) return false;
  for (u32 i = 0; i < 6; ++i)
    for (u32 j = i + 1; j < 6; ++j)
      if (r[i].a < r[j].a + r[j].n && r[j].a < r[i].a + r[i].n) return false;
  const u8* idx = t.ls + nrm + 3;
  for (u32 i = 0; i < n4; ++i)
    if (idx[i * 16] >= mcnt) return false;
  const u32 sp = t.gpr[1].u32x[3] & 0x3fff0;
  if (sp > kLsSize - 0x20) return false;

  // The matrices in the diagonal layout, written back in place.
  Diag d[256];
  for (u32 k = 0; k < mcnt; ++k) {
    u8* m = t.ls + mats + k * 48;
    const __m128 r0 = load_be(m), r1 = load_be(m + 16), r2 = load_be(m + 32);
    // raw0 = (r0.x r1.y r2.z r0.w), raw1 = (r0.y r1.z r2.x r1.w), raw2 = (r0.z r1.x r2.y r2.w)
    const __m128 raw0 = _mm_blend_ps(_mm_blend_ps(r0, r1, 0x2), r2, 0x4);
    const __m128 raw1 = _mm_shuffle_ps(_mm_shuffle_ps(r0, r1, _MM_SHUFFLE(3, 2, 1, 1)), _mm_shuffle_ps(r2, r1, _MM_SHUFFLE(3, 3, 0, 0)),
                                       _MM_SHUFFLE(2, 0, 2, 0));
    const __m128 raw2 = _mm_shuffle_ps(_mm_shuffle_ps(r0, r1, _MM_SHUFFLE(0, 0, 2, 2)), r2, _MM_SHUFFLE(3, 1, 2, 0));
    store_be(m, raw0);
    store_be(m + 16, raw1);
    store_be(m + 32, raw2);
    d[k] = diag_from_raw(m);
  }
  u8* const P = t.ls + pos;
  u8* const N = t.ls + nrm;
  u8* const T = t.ls + tan;
  const bool wide = wide_ok(d, mcnt);
  const bool chk_new = ab::skinchk_on();
  skin_rows<true>(d, wide, chk_new, N, P, n4);
  // The normals and tangents only feed a vertex output. The job runner lets them wait (skin_lazy)
  // while the job stays on the code it runs when it outputs indexes only (skin_path_ok); its
  // matrices are kept, their LS space is free from here on (+0x58).
  const bool lazy = t.skin_lazy && ab::skinpos_on() && code_hash(t.ls + base + kPathCode, kPathLine - kPathCode) == kPathHeadHash && code_ok(t, base + kPathLine, kPathLen - kPathLine, kPathHash);
  if (lazy) {
    t.skin_pend = 1;
    t.skin_base = base;
    t.skin_nrm = nrm;
    t.skin_tan = tan;
    t.skin_n4 = n4;
    t.skin_n8 = n8;
    t.skin_mcnt = mcnt;
    t.skin_mats.assign(t.ls + mats, t.ls + mats + mcnt * 48);
    g_skin_lazy.fetch_add(1, std::memory_order_relaxed);
  } else {
    skin_rows<false>(d, wide, chk_new, N, T, n4);  // the tangents first: the normal rows hold the bone indexes
    skin_rows<false>(d, wide, chk_new, N, N, n4);
    normalize_table(T, n8);
    normalize_table(N, n8);
    note_ls_write(t, nrm, n8 * 16);
    note_ls_write(t, tan, n8 * 16);
  }
  {
    const u32 v = __builtin_bswap32(mats);
    std::memcpy(c + 0x58, &v, 4);
  }
  ops::store_ls(t, sp + 0x10, t.gpr[0]);  // the link register, in the caller's frame
  note_ls_write(t, mats, mcnt * 48);
  note_ls_write(t, pos, n4 * 16);
  note_ls_write(t, eg + 0x50, 16);
  const u64 n = g_skin_calls.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n >= 65536 && (n & (n - 1)) == 0)
    LOG_I("edge", "SkinVertexes run natively %llu times, %llu of them for the positions only, %llu of those finished later (ACVD_SKIN_POSONLY=0 turns it off)",
          (unsigned long long)n, (unsigned long long)g_skin_lazy.load(), (unsigned long long)g_skin_finished.load());
  return true;
}

}  // namespace

bool skin_path_ok(const Thread& t) {
  const u32 off = t.pc - t.skin_base;
  return off < kPathLen && (path_bits()[off >> 7] >> ((off >> 2) & 31) & 1) != 0;
}

void skin_finish(Thread& t) {
  Diag d[256];
  const u32 mcnt = t.skin_mcnt;
  for (u32 k = 0; k < mcnt; ++k) d[k] = diag_from_raw(t.skin_mats.data() + k * 48);
  const bool wide = wide_ok(d, mcnt), chk_new = ab::skinchk_on();
  u8* const N = t.ls + t.skin_nrm;
  u8* const T = t.ls + t.skin_tan;
  skin_rows<false>(d, wide, chk_new, N, T, t.skin_n4);
  skin_rows<false>(d, wide, chk_new, N, N, t.skin_n4);
  normalize_table(T, t.skin_n8);
  normalize_table(N, t.skin_n8);
  note_ls_write(t, t.skin_nrm, t.skin_n8 * 16);
  note_ls_write(t, t.skin_tan, t.skin_n8 * 16);
  t.skin_pend = 0;
  g_skin_finished.fetch_add(1, std::memory_order_relaxed);
}

namespace {

// ---- edgeGeomCullTriangles: the triangle loop (after the transform) ----
// The function at +0x49C0 transforms the vertexes (TransformVertexesForCull at +0x45E0, or a
// callback), then runs a software-pipelined loop over groups of four triangles and returns the
// kept index count. The loop is replaced from +0x540C (return from the transform) or +0x4AE0
// (return from the callback) up to its call of +0x190 (stores the new index buffer end in the
// context), with the same LS writes, in the same order, and the registers that call and the
// return read: r0, r3, r4, r80.
//
// Per group of four triangles (index buffer at ctx+0x50 word 0, 16-aligned, u16 indices; vertex
// i at vbase + 16*i: screen x, screen y, clip flags, unused; vbase = (arg r5 << 4) + the
// context's table entry ctx[0] & 15) the SPU code computes, per triangle (a, b, c):
//   area   = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)        (FS, FM, FMS)
//   front  = (area ^ winding) > 0                                 (FCGT)
//   snap   = cflts(v * scale + 0.5) for x and y of a, b, c; flat = all x equal || all y equal
//   and_f, or_f = AND and OR of the three clip flags
//   onscreen = (and_f & 2) && !(or_f & 4)
//   cull   = (and_f & 252) || (onscreen && flat) || (onscreen && front && backface culling)
// The last bit comes from an FNMS on all-ones/zero masks (a trick with the SPU's float
// saturation): its low bit is taken from the same helper the recompiled code uses.
// Kept triangles are packed with the shuffle tables at +0x9E70 / +0x9F70 and written over the
// index buffer at the running output position with three quadword stores (+0xA070: rotation by
// the misalignment); the two later stores go to a stack scratch quadword near the buffer's end.
// The SPU code starts with two pipeline-fill iterations (mask 15, zero indexes) whose stores
// are repeated here.
//
// Only the variant with the cull mode (arg r4) 1, 2 or 3 and ctx[0x140] != 5 is native; the
// other loop (+0x5020, ctx[0x140] == 5) and the rest run as SPU code. ACVD_EDGE_CULL=0 turns
// this off.
constexpr u32 kCullOff = 0x49c0, kCullLen = 0x5410 - 0x49c0;
constexpr u64 kCullHash = 0x84f02a157754da94ull;
constexpr u32 kCullResume = 0x540c, kCullResume2 = 0x4ae0;  // after the transform / the callback
constexpr u32 kCullStoreEnd = 0x190, kCullAfter = 0x4fe4;     // the call at +0x4FE0 and its return

std::atomic<u64> g_cull_native{0}, g_cull_declined{0};

bool cull_enabled() {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_EDGE_CULL");
    return !e || std::strcmp(e, "0") != 0;
  }();
  return on;
}

bool code_ok(Thread& t, u32 pc, u32 len, u64 hash);  // below

// The loop's constants and shuffle tables (+0x9B70..+0xA170): checked by hash like the code.
constexpr u32 kCullTablesOff = 0x9b70, kCullTablesLen = 0x600;
constexpr u64 kCullTablesHash = 0x7fe2dc4b56a1c842ull;

// Low bit of the SPU code's FNMS(r8, r70, r3) for r8, r70, r3 each 0 or all ones (index
// r8 << 2 | r70 << 1 | r3), from the recompiled code's own helper.
const std::array<u8, 8>& fnms_lsb() {
  static const std::array<u8, 8> tab = [] {
    std::array<u8, 8> r{};
    for (u32 i = 0; i < 8; ++i) {
      const __m128 a = _mm_castsi128_ps(_mm_set1_epi32(i & 4 ? -1 : 0)), b = _mm_castsi128_ps(_mm_set1_epi32(i & 2 ? -1 : 0)),
                   c = _mm_castsi128_ps(_mm_set1_epi32(i & 1 ? -1 : 0));
      ppu::v128 v;
      v.vf = ops::xf_fix(5, a, b, c, _mm_fnmadd_ps(a, b, c));
      r[i] = u8(v.u32x[0] & 1);
    }
    return r;
  }();
  return tab;
}

// A group's cull bits (triangle j in bit 3 - j) from per-triangle masks with triangle j in bit
// j: by[backface][front && onscreen][outside] | flat[flat && onscreen].
struct CullBits {
  u8 by[2][16][16];
  u8 flat[16];
};
const CullBits& cull_bits() {
  static const CullBits b = [] {
    CullBits r{};
    const auto& lsb = fnms_lsb();
    for (u32 bf = 0; bf < 2; ++bf)
      for (u32 fr = 0; fr < 16; ++fr)
        for (u32 out = 0; out < 16; ++out) {
          u32 m = 0;
          for (u32 j = 0; j < 4; ++j) m |= u32(lsb[((fr >> j & 1) << 2) | (bf << 1) | (out >> j & 1)]) << (3 - j);
          r.by[bf][fr][out] = u8(m);
        }
    for (u32 f = 0; f < 16; ++f) {
      u32 m = 0;
      for (u32 j = 0; j < 4; ++j) m |= (f >> j & 1) << (3 - j);
      r.flat[f] = u8(m);
    }
    return r;
  }();
  return b;
}

// SHUFB with a fixed control on quadwords in LS byte order: two PSHUFB and the constant bytes
// of the control's special codes (0x80: 0x00, 0xC0: 0xFF, 0xE0: 0x80), as ops::shufb.
struct Shuf {
  __m128i ia, ib, fill;
};
Shuf make_shuf(const u8* c) {
  alignas(16) u8 a[16], b[16], f[16];
  for (int i = 0; i < 16; ++i) {
    const u8 x = c[i];
    if (x & 0x80) {
      a[i] = b[i] = 0x80;
      f[i] = (x & 0xe0) == 0xe0 ? 0x80 : (x & 0xc0) == 0xc0 ? 0xff : 0;
    } else {
      f[i] = 0;
      a[i] = (x & 0x10) ? 0x80 : x & 15;
      b[i] = (x & 0x10) ? x & 15 : 0x80;
    }
  }
  return {_mm_load_si128(reinterpret_cast<const __m128i*>(a)), _mm_load_si128(reinterpret_cast<const __m128i*>(b)),
          _mm_load_si128(reinterpret_cast<const __m128i*>(f))};
}
[[gnu::always_inline]] inline __m128i shuf(__m128i a, __m128i b, const Shuf& s) {
  return _mm_or_si128(_mm_or_si128(_mm_shuffle_epi8(a, s.ia), _mm_shuffle_epi8(b, s.ib)), s.fill);
}

struct CullTables {
  Shuf rot[2];     // index groups at offset 0 / 8 in their quadword (+0x9CC0, ^ +0x9B80)
  Shuf pack1[16];  // kept triangles' indexes, bytes 0-15 (+0x9E70)
  Shuf pack2[16];  // bytes 16-23 (+0x9F70)
  Shuf rot_out[16];  // rotation by the output misalignment (+0xA070)
  Shuf first[16];    // the first store: the old bytes below the misalignment, then rot_out
};
// Built once from the hash-checked bytes of the first job image seen (they are constants).
const CullTables& cull_tables(const u8* job) {
  static const CullTables tabs = [job] {
    CullTables r;
    const u8* ident = job + 0x9cc0;
    u8 c[16];
    r.rot[0] = make_shuf(ident);
    for (int i = 0; i < 16; ++i) c[i] = ident[i] ^ job[0x9b80 + i];
    r.rot[1] = make_shuf(c);
    for (int k = 0; k < 16; ++k) {
      r.pack1[k] = make_shuf(job + 0x9e70 + 16 * k);
      r.pack2[k] = make_shuf(job + 0x9f70 + 16 * k);
      const u8* rot = job + 0xa070 + 16 * k;
      r.rot_out[k] = make_shuf(rot);
      for (int i = 0; i < 16; ++i) c[i] = i < k ? ident[i] : rot[i];
      r.first[k] = make_shuf(c);
    }
    return r;
  }();
  return tabs;
}

// Quadword access in LS byte order with the SPU's address wrap; stores mark overwritten code
// as ops::store_ls does.
[[gnu::always_inline]] inline __m128i lq(const Thread& t, u32 a) {
  return _mm_loadu_si128(reinterpret_cast<const __m128i*>(t.ls + (a & 0x3fff0)));
}
[[gnu::always_inline]] inline void stq(Thread& t, u32 a, __m128i v) {
  a &= 0x3fff0;
  _mm_storeu_si128(reinterpret_cast<__m128i*>(t.ls + a), v);
  if ((t.code_lines[a >> 13] >> ((a >> 7) & 63)) & 1) {
    t.line_seq[a >> 7] = ++t.write_seq;
    ++t.code_gen;
  }
}

// CFLTS with scale 0 as the recompiled code computes it (double, saturating, NaN -> INT32_MIN).
inline __m128i cflts0(__m128 x) {
  const __m128i r = _mm_cvttps_epi32(x);
  return _mm_blendv_epi8(r, _mm_set1_epi32(INT32_MAX), _mm_castps_si128(_mm_cmpge_ps(x, _mm_set1_ps(2147483648.0f))));
}

inline u32 rotl32(u32 v, int n) { return (v << n) | (v >> (32 - n)); }

struct CullGroup {
  __m128i a, b;  // the SPU code's r47 (indexes 0-7) and r48 (8-11 in bytes 0-7), LS byte order
};

bool cull(Thread& t) {
  const u32 base = t.pc >= kSlotB ? kSlotB : kSlotA;
  ppu::v128* g = t.gpr;
  const u32 mode = g[80].u32x[3], ctx = g[81].u32x[3];
  if ((ctx & 15) || ctx > kLsSize - 0x200) return false;
  const u8* c = t.ls + ctx;
  const u8 fmt = c[0x140];
  if (fmt == 5 || mode < 1 || mode > 3) {
    const u64 n = ++g_cull_declined;
    if (n <= 10 || (n & (n - 1)) == 0)
      LOG_I("edge", "cull loop left to the SPU code (%llu times): mode %u, ctx[0x140] %u", (unsigned long long)n, mode, fmt);
    return false;
  }
  const u32 ptr = be32(c + 0x50);
  if (ptr & 15) return false;
  if (!code_ok(t, base + kCullTablesOff, kCullTablesLen, kCullTablesHash)) return false;
  const CullTables& tab = cull_tables(t.ls + base);
  const CullBits& bits = cull_bits();
  const u32 ni = (u32(c[0x190]) << 8) | c[0x191];
  const u32 tris = u32((u64(ni) * 0xaaaaaaabull) >> 33) & 0xffff;
  const u32 groups = (tris + 3) >> 2;
  const u32 tail = (tris & 3) ? 15u >> (tris & 3) : 0;
  const u32 end = ptr + ((6 * tris + 15) & ~15u);
  const s32 lim2 = s32(end - 17), lim3 = s32(end - 33);
  const u32 vbase = (g[82].u32x[3] << 4) + be32(c + 16 + 4 * (c[0] & 15));
  const u32 scratch = g[1].u32x[3] + 32;
  const __m128 scale = _mm_set1_ps(fmt == 3 || fmt == 4 ? 2.0f : 1.0f), half = _mm_set1_ps(0.5f);
  const u32 f6 = c[6] >> 4;
  const __m128i winding = _mm_set1_epi32(s32(((mode == 2 ? 0u : 0x80000000u) ^ (f6 == 0 || f6 == 2 ? 0x80000000u : 0u))));
  const u32 bf = mode == 1 ? 0 : 1;  // backface culling (r70 all ones)
  const __m128i bswap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);

  // Index groups as the SPU code loads them: two aligned quadwords, rotated by 0 or 8 bytes.
  auto load_group = [&](u32 k) {
    const u32 off = 24 * k;
    const __m128i lo = lq(t, ptr + off), hi = lq(t, ptr + 16 + off);
    const Shuf& r = tab.rot[k & 1];
    return CullGroup{shuf(lo, hi, r), shuf(hi, hi, r)};
  };
  // Cull bits of a group, triangle 0 in bit 3.
  auto cull_mask = [&](const CullGroup& q) {
    alignas(16) u32 w[8];
    _mm_store_si128(reinterpret_cast<__m128i*>(w), _mm_shuffle_epi8(q.a, bswap));
    _mm_store_si128(reinterpret_cast<__m128i*>(w + 4), _mm_shuffle_epi8(q.b, bswap));
    __m128 v[12];
    for (int h = 0; h < 12; ++h) {
      const u32 word = w[h >> 1];
      const u32 addr = (vbase + ((h & 1) ? rotl32(word, 4) : rotl32(word, 20))) & 0x3fff0;
      v[h] = load_be(t.ls + addr);
    }
    __m128 ax = v[0], ay = v[3], az = v[6], aw = v[9];
    _MM_TRANSPOSE4_PS(ax, ay, az, aw);
    __m128 bx = v[1], by = v[4], bz = v[7], bw = v[10];
    _MM_TRANSPOSE4_PS(bx, by, bz, bw);
    __m128 cx = v[2], cy = v[5], cz = v[8], cw = v[11];
    _MM_TRANSPOSE4_PS(cx, cy, cz, cw);
    const __m128 dbx = fs(bx, ax), dcx = fs(cx, ax), dby = fs(by, ay), dcy = fs(cy, ay);
    const __m128 area = fms(dbx, dcy, fm(dby, dcx));
    const __m128i front = fcgt(_mm_castsi128_ps(_mm_xor_si128(_mm_castps_si128(area), winding)), _mm_setzero_ps());
    const __m128i sax = cflts0(fma(ax, scale, half)), sbx = cflts0(fma(bx, scale, half)), scx = cflts0(fma(cx, scale, half));
    const __m128i say = cflts0(fma(ay, scale, half)), sby = cflts0(fma(by, scale, half)), scy = cflts0(fma(cy, scale, half));
    const __m128i flat = _mm_or_si128(_mm_and_si128(_mm_cmpeq_epi32(sax, sbx), _mm_cmpeq_epi32(sbx, scx)),
                                      _mm_and_si128(_mm_cmpeq_epi32(say, sby), _mm_cmpeq_epi32(sby, scy)));
    const __m128i fa = _mm_castps_si128(az), fb = _mm_castps_si128(bz), fc = _mm_castps_si128(cz);
    const __m128i and_f = _mm_and_si128(_mm_and_si128(fa, fb), fc), or_f = _mm_or_si128(_mm_or_si128(fa, fb), fc);
    const __m128i zero = _mm_setzero_si128();
    const __m128i onscreen = _mm_andnot_si128(_mm_cmpeq_epi32(_mm_and_si128(and_f, _mm_set1_epi32(2)), zero),
                                              _mm_cmpeq_epi32(_mm_and_si128(or_f, _mm_set1_epi32(4)), zero));
    const u32 in_m = u32(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(and_f, _mm_set1_epi32(252)), zero))));
    const u32 fr_m = u32(_mm_movemask_ps(_mm_castsi128_ps(_mm_and_si128(front, onscreen))));
    const u32 fl_m = u32(_mm_movemask_ps(_mm_castsi128_ps(_mm_and_si128(flat, onscreen))));
    return u32(bits.by[bf][fr_m][in_m ^ 15] | bits.flat[fl_m]);
  };

  u32 out = ptr, kept = 0;
  // One compaction step of the SPU loop: pack the kept triangles of q (cull bits m) and store
  // them at the output position.
  auto store_group = [&](const CullGroup& q, u32 m) {
    const u32 mis = out & 15;
    const __m128i packed = shuf(q.a, q.b, tab.pack1[m]), rest = shuf(q.b, q.b, tab.pack2[m]);
    const __m128i old = lq(t, out);
    stq(t, out, shuf(old, packed, tab.first[mis]));
    stq(t, (s32(out) > lim2 ? scratch : out) + 16, shuf(packed, rest, tab.rot_out[mis]));
    stq(t, (s32(out) > lim3 ? scratch : out) + 32, shuf(rest, rest, tab.rot_out[mis]));
    const u32 n = 4 - __builtin_popcount(m);
    kept += n;
    out += 6 * n;
  };

  // Group k + 1 is read before group k's stores (they can reach its first bytes), groups 0 and 1
  // before the fill stores, as in the SPU code's pipeline.
  CullGroup cur = load_group(0);
  const CullGroup second = load_group(1), none{_mm_setzero_si128(), _mm_setzero_si128()};
  store_group(none, 15);  // the two pipeline-fill iterations
  store_group(none, 15);
  for (u32 k = 0; k < groups; ++k) {
    const u32 m = cull_mask(cur) | (k + 1 == groups ? tail : 0);
    const CullGroup after = k == 0 ? second : k + 1 < groups ? load_group(k + 1) : none;
    store_group(cur, m);
    cur = after;
  }

  // +0x4FB0..+0x4FE0: count to ctx+0x190, call +0x190 (ctx, aligned end).
  const u32 n3 = 3 * kept;
  ppu::v128 q = ops::load_ls(t, ctx + 0x190);
  const u32 at = g[1].u32x[3] & 0xe;
  q.u8x[15 - at] = u8(n3 >> 8);
  q.u8x[14 - at] = u8(n3);
  ops::store_ls(t, ctx + 0x190, q);
  const ppu::v128 r18 = ops::load_ls(t, ctx + 0x50);
  for (int k = 0; k < 4; ++k) g[4].u32x[k] = (r18.u32x[k] + 2 * n3 + 15) & ~15u;
  g[80].vi = _mm_set1_epi32(s32(n3));
  g[3] = g[81];
  g[0] = ops::scalar(base + kCullAfter);
  t.pc = base + kCullStoreEnd;
  const u64 n = ++g_cull_native;
  if (n == 1 || (n >= 65536 && (n & (n - 1)) == 0))
    LOG_I("edge", "cull loop run natively %llu times (left to the SPU code %llu; ACVD_EDGE_CULL=0 turns it off)", (unsigned long long)n,
          (unsigned long long)g_cull_declined.load());
  return true;
}

// ---- the zero fill at +0x6768 ----
// $3 = destination, $5 = fill (the zero path is taken when its preferred slot is 0), $7 = count of
// quadwords, rounded up to 16: the SPU code stores 16 zero quadwords per loop turn, 256 bytes,
// and the loop ends when a counter that starts at the rounded count and drops 16 per turn is 0.
// It was 17% of the job code time in combat (the loop is 16 stores per chunk entry). Registers at
// the return as the SPU code leaves them: $3 = $6 = rounded count - 16 * turns, $4 = count + 15,
// $5 = 0, $7 = $20 = destination + 256 * turns (every lane, the way the vector instructions do).
constexpr u32 kFillLen = 0x78;  // through the return (bi $0 at +0x6774)
constexpr u64 kFillHash = 0xf52e970a52cb90eeull;
std::atomic<u64> g_fill_native{0}, g_fill_bytes{0};

bool zero_fill(Thread& t) {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_EDGE_FILL");
    return !e || std::strcmp(e, "0") != 0;
  }();
  if (!on) return false;
  const u32 dst_raw = t.gpr[3].u32x[3], fill = t.gpr[5].u32x[3], count = t.gpr[7].u32x[3];
  if (fill != 0 || count == 0 || count > 16384) return false;
  const u32 turns = (count + 15) / 16, dst = dst_raw & 0x3fff0, bytes = turns * 256;
  if (bytes > kLsSize - dst) return false;
  std::memset(t.ls + dst, 0, bytes);
  note_ls_write(t, dst, bytes);
  for (int k = 0; k < 4; ++k) {
    const u32 r3 = t.gpr[3].u32x[k], r7 = t.gpr[7].u32x[k];
    const u32 r4 = r7 + 15, left = (r4 & ~15u) - 16 * turns, end = r3 + bytes;
    t.gpr[4].u32x[k] = r4;
    t.gpr[3].u32x[k] = left;
    t.gpr[6].u32x[k] = left;
    t.gpr[5].u32x[k] = 0;
    t.gpr[7].u32x[k] = end;
    t.gpr[20].u32x[k] = end;
  }
  g_fill_bytes.fetch_add(bytes, std::memory_order_relaxed);
  const u64 n = g_fill_native.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n == 1 || (n >= 65536 && (n & (n - 1)) == 0))
    LOG_I("edge", "zero fill run natively %llu times, %llu MB (ACVD_EDGE_FILL=0 turns it off)", (unsigned long long)n,
          (unsigned long long)(g_fill_bytes.load() >> 20));
  return true;
}

// ---- edgeGeomDecompressVertexes(EdgeGeomSpuContext* ctx, void* src) ----
// The 0xFE compressed vertex format: 16-bit fixed-point XYZ positions (scale/offset FMA),
// packed N-bit bone indices and quantized skin weights. Other formats and out-of-range inputs
// stay with the SPU code.
std::atomic<u64> g_decomp_native{0};
constexpr u32 kDecompLen = 0xc88;  // through its return (bi $0 at +0x800c)
constexpr u64 kDecompHash = 0x185e9aee80098faaull;

inline bool tbl_range(u32 ptr, u32 bytes) {
  return ((ptr & 15) == 0 && ptr < kLsSize && bytes <= kLsSize - ptr);
}

bool decomp(Thread& t) {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_EDGE_DECOMP");
    return !e || std::strcmp(e, "0") != 0;
  }();
  if (!on || !rt::ab::decomp_on()) return false;  // ACVD_EDGE_DECOMP=0, or the off phase of the A/B switch
  const u32 sp0 = t.gpr[1].u32x[3] & 0x3fff0;
  const u32 eg = t.gpr[3].u32x[3], src = t.gpr[4].u32x[3];
  if ((eg & 15) || eg > kLsSize - 0x1a0) return false;
  if ((src & 15) || src > kLsSize - 0x30) return false;
  u8* c = t.ls + eg;
  if (c[2] != 0xFE) return false;
  const u32 num_verts = be16(c + 8);
  if (num_verts == 0 || num_verts > 16384) return false;
  const u32 flavor = c[6] & 0xf;
  const u32 n8 = (num_verts + 7) & ~7u;
  const u32 pos_in_bytes = n8 * 6;
  if (u32(src) + 0x30 > kLsSize || pos_in_bytes > kLsSize - (src + 0x30)) return false;
  const u32 ut0 = be32(c + 0x10), ut1 = be32(c + 0x14), ut2 = be32(c + 0x18);
  if (!tbl_range(ut0, n8 * 16)) return false;
  const u8* sh = t.ls + src;
  const u32 off_idx = be32(sh + 0x20), off_wt = be32(sh + 0x24);
  const u32 bits_per_idx = sh[0x28], num_comp = sh[0x29];
  const u32 idx_src = src + off_idx, wt_src = src + off_wt;
  u32 idx_out_verts = 0, idx_in_bytes = 0, wt_out_verts = 0, wt_in_bytes = 0;
  const bool do_skin_idx = (flavor >= 1 && flavor <= 6);
  const bool do_skin_wt = (flavor >= 1 && flavor <= 3);
  if (do_skin_idx) {
    if (bits_per_idx == 0) {
      idx_out_verts = (num_verts + 15) & ~15u;
    } else {
      if (bits_per_idx > 8 || num_comp == 0 || num_comp > 4) return false;
      if (off_idx >= kLsSize - src || (idx_src & 15) != 0) return false;
      const u32 bpv = bits_per_idx * num_comp;
      const u32 total_bits = (bpv * num_verts + 3) & ~3u;
      const u32 step = bpv * 4u;
      idx_out_verts = ((total_bits + step - 1) / step) * 4u;
      idx_in_bytes = ((idx_out_verts * bpv + 7) >> 3) + 2u;
      if (idx_in_bytes > kLsSize - idx_src) return false;
    }
    if (!tbl_range(ut1, idx_out_verts * 16)) return false;
  }
  if (do_skin_wt) {
    if (num_comp < 2 || num_comp > 4) return false;
    if (off_wt >= kLsSize - src || (wt_src & 15) != 0) return false;
    if (num_comp == 2) {
      wt_out_verts = (num_verts + 15) & ~15u;
      wt_in_bytes = wt_out_verts;
    } else if (num_comp == 3) {
      wt_out_verts = (num_verts + 7) & ~7u;
      wt_in_bytes = wt_out_verts * 2u;
    } else {
      wt_out_verts = (num_verts + 15) & ~15u;
      wt_in_bytes = wt_out_verts * 3u;
    }
    if (wt_in_bytes > kLsSize - wt_src) return false;
    if (!tbl_range(ut2, wt_out_verts * 16)) return false;
  }
  // Reject overlap between input streams and output uniform tables.
  const u32 ut0_len = n8 * 16, ut1_len = idx_out_verts * 16, ut2_len = wt_out_verts * 16;
  if (ut0 < src + 0x30 + pos_in_bytes && src < ut0 + ut0_len) return false;
  if (do_skin_idx && idx_in_bytes > 0) {
    if (ut0 < idx_src + idx_in_bytes && idx_src < ut0 + ut0_len) return false;
    if (ut1 < idx_src + idx_in_bytes && idx_src < ut1 + ut1_len) return false;
  }
  if (do_skin_wt) {
    if (ut0 < wt_src + wt_in_bytes && wt_src < ut0 + ut0_len) return false;
    if (ut1 < wt_src + wt_in_bytes && wt_src < ut1 + ut1_len) return false;
    if (ut2 < wt_src + wt_in_bytes && wt_src < ut2 + ut2_len) return false;
  }
  const __m128 scale = load_be(sh), offset = load_be(sh + 0x10);
  const __m128i einf = _mm_set1_epi32(0x7f800000);
  auto exp255 = [&](__m128 v) { return _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(v), einf), einf); };
  const __m128i bad = _mm_or_si128(exp255(scale), exp255(offset));
  const __m128 absmask = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff));
  const __m128 big = _mm_or_ps(_mm_cmpgt_ps(_mm_and_ps(scale, absmask), _mm_set1_ps(2.5e33f)),
                               _mm_cmpgt_ps(_mm_and_ps(offset, absmask), _mm_set1_ps(1.7e38f)));
  if (!_mm_testz_si128(bad, bad) || _mm_movemask_ps(big) != 0) return false;

  // 1. Context fields.
  put_be32(c + 0x54, src);
  std::memset(c + 0x160, 0, 16);
  c[0x160] = 1;
  c[0x161] = 2;
  c[0x162] = 3;
  put_be32(c + 0x5c, ut0);
  put_be32(c + 0x60, ut1);
  put_be32(c + 0x64, ut2);

  // 2. Decompress n8 fixed-point 16-bit XYZ positions.
  const __m128i sh0 = _mm_setr_epi8(1, 0, -1, -1, 3, 2, -1, -1, 5, 4, -1, -1, -1, -1, -1, -1);
  const __m128i sh1 = _mm_setr_epi8(7, 6, -1, -1, 9, 8, -1, -1, 11, 10, -1, -1, -1, -1, -1, -1);
  const __m128i sh2 = _mm_setr_epi8(13, 12, -1, -1, 15, 14, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
  const __m128i sh2b = _mm_setr_epi8(-1, -1, -1, -1, -1, -1, -1, -1, 1, 0, -1, -1, -1, -1, -1, -1);
  const __m128i sh3 = _mm_setr_epi8(3, 2, -1, -1, 5, 4, -1, -1, 7, 6, -1, -1, -1, -1, -1, -1);
  const __m128i sh4 = _mm_setr_epi8(9, 8, -1, -1, 11, 10, -1, -1, 13, 12, -1, -1, -1, -1, -1, -1);
  const __m128i sh5 = _mm_setr_epi8(15, 14, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
  const __m128i sh5b = _mm_setr_epi8(-1, -1, -1, -1, 1, 0, -1, -1, 3, 2, -1, -1, -1, -1, -1, -1);
  const __m128i sh6 = _mm_setr_epi8(5, 4, -1, -1, 7, 6, -1, -1, 9, 8, -1, -1, -1, -1, -1, -1);
  const __m128i sh7 = _mm_setr_epi8(11, 10, -1, -1, 13, 12, -1, -1, 15, 14, -1, -1, -1, -1, -1, -1);
  const u8* sp = t.ls + src + 0x30;
  u8* dp = t.ls + ut0;
  for (u32 i = 0; i < n8; i += 8, sp += 48, dp += 128) {
    const __m128i q0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sp));
    const __m128i q1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sp + 16));
    const __m128i q2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sp + 32));
    const __m128 v0 = fma4(_mm_cvtepi32_ps(_mm_shuffle_epi8(q0, sh0)), scale, offset);
    const __m128 v1 = fma4(_mm_cvtepi32_ps(_mm_shuffle_epi8(q0, sh1)), scale, offset);
    const __m128 v2 = fma4(_mm_cvtepi32_ps(_mm_or_si128(_mm_shuffle_epi8(q0, sh2), _mm_shuffle_epi8(q1, sh2b))), scale, offset);
    const __m128 v3 = fma4(_mm_cvtepi32_ps(_mm_shuffle_epi8(q1, sh3)), scale, offset);
    const __m128 v4 = fma4(_mm_cvtepi32_ps(_mm_shuffle_epi8(q1, sh4)), scale, offset);
    const __m128 v5 = fma4(_mm_cvtepi32_ps(_mm_or_si128(_mm_shuffle_epi8(q1, sh5), _mm_shuffle_epi8(q2, sh5b))), scale, offset);
    const __m128 v6 = fma4(_mm_cvtepi32_ps(_mm_shuffle_epi8(q2, sh6)), scale, offset);
    const __m128 v7 = fma4(_mm_cvtepi32_ps(_mm_shuffle_epi8(q2, sh7)), scale, offset);
    store_be(dp + 0, v0);
    store_be(dp + 16, v1);
    store_be(dp + 32, v2);
    store_be(dp + 48, v3);
    store_be(dp + 64, v4);
    store_be(dp + 80, v5);
    store_be(dp + 96, v6);
    store_be(dp + 112, v7);
  }

  // 3. Packed bone indices.
  if (do_skin_idx) {
    u8* idst = t.ls + ut1;
    if (bits_per_idx == 0) {
      std::memset(idst, 0, idx_out_verts * 16u);
    } else {
      const u8* isrc = t.ls + idx_src;
      const u32 mask = (1u << bits_per_idx) - 1u;
      u32 bit_pos = 0;
      for (u32 v = 0; v < idx_out_verts; ++v) {
        u8* q = idst + v * 16u;
        std::memset(q, 0, 16);
        for (u32 k = 0; k < num_comp; ++k) {
          const u32 bo = bit_pos >> 3, bi = bit_pos & 7;
          const u32 raw16 = (u32(isrc[bo]) << 8) | isrc[bo + 1];
          q[k * 4u + 3u] = u8((raw16 >> (16u - bi - bits_per_idx)) & mask);
          bit_pos += bits_per_idx;
        }
      }
    }
  }

  // 4. Quantized skin weights.
  if (do_skin_wt) {
    const u8* wsrc = t.ls + wt_src;
    u8* wdst = t.ls + ut2;
    const u32 inv_bits = 0x3B808080u;
    float inv255;
    std::memcpy(&inv255, &inv_bits, 4);
    const __m128 v_inv = _mm_set1_ps(inv255);
    if (num_comp == 2) {
      for (u32 v = 0; v < wt_out_verts; ++v) {
        const u32 w0 = wsrc[v];
        const u32 w1 = u16(255u - w0);
        const __m128 wf = fm4(_mm_cvtepi32_ps(_mm_setr_epi32(int(w0), int(w1), 0, 0)), v_inv);
        store_be(wdst + v * 16u, wf);
      }
    } else if (num_comp == 3) {
      for (u32 v = 0; v < wt_out_verts; v += 2) {
        const u32 s0 = wsrc[v * 2u] + wsrc[v * 2u + 1u];
        const u32 s1 = wsrc[v * 2u + 2u] + wsrc[v * 2u + 3u];
        // The SPU subtracts packed 16-bit lanes in 32-bit words: the odd vertex's borrow
        // into the even vertex when its own sum is > 255.
        const u32 w2_a = u16(255u - s0 - (s1 > 255u ? 1u : 0u));
        const u32 w2_b = (255u - s1) & 0xFFu;
        for (u32 k = 0; k < 2; ++k) {
          const u32 x = v + k;
          const u32 w0 = wsrc[x * 2u], w1 = wsrc[x * 2u + 1u];
          const u32 w2 = k ? w2_b : w2_a;
          const __m128 wf = fm4(_mm_cvtepi32_ps(_mm_setr_epi32(int(w0), int(w1), int(w2), 0)), v_inv);
          store_be(wdst + x * 16u, wf);
        }
      }
    } else {
      for (u32 v = 0; v < wt_out_verts; ++v) {
        const u32 w0 = wsrc[v * 3u], w1 = wsrc[v * 3u + 1u], w2 = wsrc[v * 3u + 2u];
        // The SPU's 3-byte packing adds the three bytes in a 32-bit lane; the carry out of
        // (w1 + w2) lands in the complemented byte it selects for w3.
        const u32 carry = (w1 + w2 > 255u) ? 1u : 0u;
        const u32 w3 = (255u - w0 - w1 - w2 - carry) & 0xFFu;
        const __m128 wf = fm4(_mm_cvtepi32_ps(_mm_setr_epi32(int(w0), int(w1), int(w2), int(w3))), v_inv);
        store_be(wdst + v * 16u, wf);
      }
    }
  }
  put_be32(c + 0x58, src);  // freePtr = src
  ops::store_ls(t, sp0 + 0x10, t.gpr[0]);  // the link register, in the caller's frame
  note_ls_write(t, ut0, ut0_len);
  if (do_skin_idx) note_ls_write(t, ut1, ut1_len);
  if (do_skin_wt) note_ls_write(t, ut2, ut2_len);
  note_ls_write(t, eg, 0x1a0);
  const u64 n = g_decomp_native.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n == 1 || (n >= 65536 && (n & (n - 1)) == 0))
    LOG_I("edge", "DecompressVertexes run natively %llu times (ACVD_EDGE_DECOMP=0 turns it off)", (unsigned long long)n);
  return true;
}

// ---- edgeGeomDecompressIndexes(EdgeGeomSpuContext* ctx, void* src) at +0x69F0 ----
// The algorithm is OveredV's (shameless-vibecoder/OveredV, port/acv_edge_hooks.c, section 6,
// MIT license): the same function at the same offset in ACV's job. Edge's compressed triangle
// list at src (16-aligned), decoded in place: header be16 num_deltas, be16 base_delta, be16
// bytes of the 1-bit stream, u8 bits per delta; then the 1-bit stream, the 2-bit stream (one code
// per triangle, 4 per byte, high bits first) and the packed deltas (high bits first).
//  1. deltas: d - base_delta summed in 8 interleaved lanes (delta i goes to lane i & 7);
//  2. the 1-bit stream, high bit first: 0 = the next sequential index (0, 1, 2, ...), 1 = the next
//     delta;
//  3. per triangle code 0/1/2: a new triangle on two of the previous one's corners plus one new
//     index; code 3: three new indexes.
// ctx: +0x06 high nibble = index flavor (only 2 and 3 are compressed; others just set +0x50),
// +0x190 be16 index count. Writes the indexes over src, ctx+0x50 = src, ctx+0x58 = the free
// pointer (end of the indexes, rounded up to 16). It was 12-14% of the job code in combat
// (a pipelined integer loop of ~520 SPU instructions). Declines (the SPU code runs) on streams of
// a shape no real call had (see below).
// Every byte the SPU code writes is written here too, the same (the self-test compares the whole LS
// but the stack frame below $1): the delta buffer (src + align16(8 + n1 + n2), 32 deltas at a
// time, the running sums as stored), its scratch in the uniform table ctx[0] & 15 (the merged list
// and a copy of the 2-bit stream), and the triangles to the end of the last 8-triangle group, over
// the delta buffer. Past the indexes those are junk, but a small index buffer goes out in a 128-byte
// DMA write, so they are output (ACVD_JQ_VERIFY found them).
constexpr u32 kIdxLen = 0x948;  // through the loop's last branch and an lnop (+0x7334)
constexpr u64 kIdxHash = 0x91f131e776048440ull;
std::atomic<u64> g_idx_native{0};

struct IdxScratch {
  u16 deltas[16384 + 64];
  u16 pre[16384 + 64];
  u16 out[16384 + 64];
  u8 copy[4096];
};

bool decomp_idx(Thread& t) {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_EDGE_IDX");
    return !e || std::strcmp(e, "0") != 0;
  }();
  if (!on || !rt::ab::idx_on()) return false;  // ACVD_EDGE_IDX=0, or the off phase of ACVD_AB_SCOPE=idx
  const u32 eg = t.gpr[3].u32x[3], src = t.gpr[4].u32x[3];
  if ((eg & 15) || eg > kLsSize - 0x1a0 || (src & 15) || src > kLsSize - 16) return false;
  u8* const ls = t.ls;
  const u32 n_idx = be16(ls + eg + 0x190);
  const u32 lr_slot = (t.gpr[1].u32x[3] + 16) & 0x3fff0;  // the prologue's stqd $0, 16($1), on every path
  if (n_idx == 0) {  // the SPU code returns at once
    ops::store_ls(t, lr_slot, t.gpr[0]);
    return true;
  }
  const u32 flavor = ls[eg + 6] >> 4;
  if (flavor != 2 && flavor != 3) {
    ops::store_ls(t, lr_slot, t.gpr[0]);
    put_be32(ls + eg + 0x50, src);
    note_ls_write(t, eg + 0x50, 4);
    return true;
  }
  if (n_idx % 3 || n_idx > 16383 || n_idx < 12) return false;  // under 4 triangles the SPU code's pipeline reads past the streams
  // Its triangle stores go 8 triangles (48 bytes) at a time: the last group runs on past the end.
  const u32 n_tris = n_idx / 3, out_bytes = (n_idx * 2 + 15) & ~15u, tris_pad = (n_tris + 7) & ~7u;
  if (6 * tris_pad > kLsSize - src) return false;
  const u32 n_deltas = be16(ls + src), n1_bytes = be16(ls + src + 4), bits = ls[src + 6];
  const u16 base_delta = be16(ls + src + 2);
  // It unpacks the deltas 32 at a time into a buffer right after the 1-bit and 2-bit streams.
  const u32 n2_bytes = (2 * n_tris + 7) >> 3, n1_bits = n1_bytes * 8, nd32 = (n_deltas + 31) & ~31u;
  // 0..12 bits, and 0 bits exactly when there are no deltas, in the real calls; other values made
  // the SPU code run past its streams in the self-test.
  if (bits > 12 || (bits == 0) != (n_deltas == 0) || nd32 > 16384 || n1_bits > 16384) return false;
  const u32 s1 = src + 8, s2 = s1 + n1_bytes, sd = s2 + n2_bytes, sd_bytes = (nd32 * bits + 7) >> 3;
  const u32 dbuf = src + ((8 + n1_bytes + n2_bytes + 15) & ~15u), dbuf_end = dbuf + 2 * nd32;
  if (sd > kLsSize || sd_bytes + 8 > kLsSize - sd || dbuf_end > kLsSize) return false;
  // Only streams of the shape every real one had (400 snapshots of m3200, 2026-12-26) are decoded
  // here: header byte 7 zero, the first triangle code 3, the 1-bit stream exactly as long as the
  // triangles need (whole bytes, the bits after zero), and one delta per 1 bit. On other bytes the
  // SPU code reads further than this version does (a nonzero byte 7 changes its result).
  if (ls[src + 7] != 0 || ((ls[s2] >> 6) & 3) != 3) return false;
  // Codes 3 (both bits set), counted 32 at a time: bit pairs of v & v >> 1 at the even bits.
  u32 code3 = 0;
  {
    const u32 full = n_tris >> 2;
    u32 b = 0;
    for (; b + 8 <= full; b += 8) {
      u64 w;
      std::memcpy(&w, ls + s2 + b, 8);
      code3 += u32(__builtin_popcountll(w & (w >> 1) & 0x5555555555555555ull));
    }
    for (; b < full; ++b) code3 += u32(__builtin_popcount(ls[s2 + b] & (ls[s2 + b] >> 1) & 0x55));
    if (n_tris & 3) {
      const u32 v = ls[s2 + full] & (0xff00u >> (2 * (n_tris & 3)));
      code3 += u32(__builtin_popcount(v & (v >> 1) & 0x55));
    }
  }
  const u32 need = n_tris + 2 * code3;
  if (n1_bytes != (need + 7) / 8) return false;
  // The SPU code merges the 1-bit stream two bytes at a time, so for an odd length it merges one
  // byte more (the 2-bit stream's first byte), with up to 8 deltas past the last.
  const u32 n_merge = (n1_bytes + 1) & ~1u;
  if (need & 7 && (ls[s1 + n1_bytes - 1] & ((1u << (8 - (need & 7))) - 1))) return false;
  u32 ones = 0;
  {
    u32 b = 0;
    for (; b + 8 <= n1_bytes; b += 8) {
      u64 w;
      std::memcpy(&w, ls + s1 + b, 8);
      ones += u32(__builtin_popcountll(w));
    }
    for (; b < n1_bytes; ++b) ones += u32(__builtin_popcount(ls[s1 + b]));
  }
  if (ones != n_deltas) return false;
  // The SPU code's scratch (the uniform table ctx[0] & 15) must be aligned and clear of the streams,
  // the context and the indexes, as in every real call, or its result would depend on the overlap.
  const u32 sc = be32(ls + eg + 0x10 + 4 * (ls[eg] & 15)), sc_end = sc + 16 * n_merge + ((n2_bytes + 15) & ~15u) + 16;
  const u32 in_end = std::max({sd + sd_bytes + 4, src + 6 * tris_pad, dbuf_end});
  auto overlap = [](u32 a0, u32 a1, u32 b0, u32 b1) { return a0 < b1 && b0 < a1; };
  if ((sc & 15) || sc_end > kLsSize || overlap(sc, sc_end, src, in_end) || overlap(sc, sc_end, eg, eg + 0x1a0)) return false;
  if (overlap(src, in_end, eg, eg + 0x1a0) || overlap(src, in_end, lr_slot, lr_slot + 16)) return false;
  // The merge reads deltas on past the buffer (from LS), the padding reads on past the copy.
  const u32 list = 8 * n_merge, copy = sc + 2 * list, copied = (n2_bytes + 15) & ~15u;
  if (dbuf + 2 * list + 16 > kLsSize || copy + copied + 128 > kLsSize || overlap(sc, copy + copied, lr_slot, lr_slot + 16)) return false;

  thread_local std::unique_ptr<IdxScratch> scratch = std::make_unique<IdxScratch>();
  u16* const deltas = scratch->deltas;
  u16* const pre = scratch->pre;
  u16* const out = scratch->out;
  // 1. Deltas (host order), 8 interleaved running sums.
  {
    __m128i acc = _mm_setzero_si128();
    const __m128i base = _mm_set1_epi16(s16(base_delta));
    const u8* p = ls + sd;
    const u64 mask = (1u << bits) - 1;
    u32 pos = 0;
    alignas(16) u16 d[8];
    for (u32 i = 0; i < nd32; i += 8) {
      for (u32 k = 0; k < 8; ++k) {
        u64 raw;
        std::memcpy(&raw, p + (pos >> 3), 8);
        d[k] = bits ? u16((__builtin_bswap64(raw) >> (64 - bits - (pos & 7))) & mask) : 0;
        pos += bits;
      }
      acc = _mm_add_epi16(acc, _mm_sub_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(d)), base));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(deltas + i), acc);
    }
  }
  // 2. The 1-bit stream: sequential indexes or the next delta (no branches: the bits are random).
  // Past its buffer the SPU code's deltas are what LS holds there.
  for (u32 i = nd32; i < n_deltas + 16; ++i) deltas[i] = be16(ls + dbuf + 2 * i);
  {
    // Per byte: the 8 deltas from di shuffled to the 1 bits, seq + (zeros before) at the 0 bits.
    struct MergeTables {
      alignas(16) u8 shuf[256][16];
      alignas(16) u16 zeros[256][8], ones[256][8];
    };
    static const MergeTables tab = [] {
      MergeTables t{};
      for (u32 v = 0; v < 256; ++v) {
        u32 o = 0;
        for (u32 k = 0; k < 8; ++k) {
          const u32 bit = (v >> (7 - k)) & 1;
          t.shuf[v][2 * k] = u8(2 * o), t.shuf[v][2 * k + 1] = u8(2 * o + 1);
          t.zeros[v][k] = u16(k - o);
          t.ones[v][k] = bit ? 0xffff : 0;
          o += bit;
        }
      }
      return t;
    }();
    u32 seq = 0, di = 0;
    for (u32 b = 0; b < n_merge; ++b) {
      const u32 v = ls[s1 + b];
      const __m128i dv = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(deltas + di)),
                                          _mm_load_si128(reinterpret_cast<const __m128i*>(tab.shuf[v])));
      const __m128i sv = _mm_add_epi16(_mm_set1_epi16(s16(seq)), _mm_load_si128(reinterpret_cast<const __m128i*>(tab.zeros[v])));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(pre + 8 * b),
                       _mm_blendv_epi8(sv, dv, _mm_load_si128(reinterpret_cast<const __m128i*>(tab.ones[v]))));
      const u32 o = u32(__builtin_popcount(v));
      di += o;
      seq += 8 - o;
    }
  }
  // 3. Triangles (no branches either: the codes are random). Codes 0/1/2 take two of the previous
  // corners and one new index, code 3 three new ones.
  {
    // First corner by code: pa, pc, pb, new; second: pc, pb, pa, new + 1 (16-bit lanes, picked by shift).
    u64 pa = 0, pb = 0, pc = 0;
    u32 pi = 0;
    for (u32 tr = 0; tr < n_tris; ++tr) {
      const u32 c = (ls[s2 + (tr >> 2)] >> (6 - 2 * (tr & 3))) & 3, three = (c + 1) >> 2;
      const u64 p0 = pre[pi], p1 = pre[pi + 1];
      const u64 la = pa | pc << 16 | pb << 32 | p0 << 48, lb = pc | pb << 16 | pa << 32 | p1 << 48;
      const u64 a = (la >> (16 * c)) & 0xffff, b = (lb >> (16 * c)) & 0xffff, cc = pre[pi + 2 * three];
      pi += 1 + 2 * three;
      pa = a, pb = b, pc = cc;
      out[3 * tr] = u16(a), out[3 * tr + 1] = u16(b), out[3 * tr + 2] = u16(cc);
    }
  }
  // Its scratch: the merged list (8 * n_merge entries), then a copy of 16 * ceil(n2 / 16) bytes from
  // s2, made after the delta buffer was written (so it may hold some of it).
  u8* const cp = scratch->copy;
  for (u32 j = 0; j < copied; ++j) {
    const u32 a = s2 + j;
    cp[j] = a >= dbuf && a < dbuf_end ? u8((a - dbuf) & 1 ? deltas[(a - dbuf) >> 1] : deltas[(a - dbuf) >> 1] >> 8) : ls[a];
  }
  auto cbyte = [&](u32 j) -> u32 { return j < copied ? cp[j] : ls[copy + j]; };  // past the copy: what the table held
  // The rest of the last 8-triangle group: the SPU code's stores run on with more triangles, their
  // codes and indexes read on from its scratch. The job's output DMA of a small index buffer takes
  // more than the indexes (a 128-byte write), so these bytes, and the delta buffer's, are output.
  const u32 n_pad = 3 * tris_pad;
  if (n_pad > n_idx) {
    u16 pa = out[n_idx - 3], pb = out[n_idx - 2], pc = out[n_idx - 1];
    u32 pi = need;
    auto pre_at = [&](u32 i) -> u16 {
      if (i < list) return pre[i];
      const u32 j = 2 * (i - list);
      return u16((cbyte(j) << 8) | cbyte(j + 1));
    };
    for (u32 tr = n_tris; tr < tris_pad; ++tr) {
      const u32 c = (cbyte(tr >> 2) >> (6 - 2 * (tr & 3))) & 3;
      u16 a, b, cc;
      switch (c) {
        case 0: a = pa, b = pc, cc = pre_at(pi++); break;
        case 1: a = pc, b = pb, cc = pre_at(pi++); break;
        case 2: a = pb, b = pa, cc = pre_at(pi++); break;
        default: a = pre_at(pi), b = pre_at(pi + 1), cc = pre_at(pi + 2), pi += 3; break;
      }
      pa = a, pb = b, pc = cc;
      out[3 * tr] = a, out[3 * tr + 1] = b, out[3 * tr + 2] = cc;
    }
  }
  // Its delta buffer, its scratch, then the triangles over the delta buffer.
  auto put_be16s = [](u8* dst, const u16* v, u32 n) {
    const __m128i bswap = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
    u32 i = 0;
    for (; i + 8 <= n; i += 8)
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 2 * i), _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(v + i)), bswap));
    for (; i < n; ++i) put_be16(dst + 2 * i, v[i]);
  };
  put_be16s(ls + dbuf, deltas, nd32);
  put_be16s(ls + sc, pre, list);
  std::memcpy(ls + copy, cp, copied);
  note_ls_write(t, sc, copy + copied - sc);
  put_be16s(ls + src, out, n_pad);
  note_ls_write(t, src, std::max(dbuf_end, src + 2 * n_pad) - src);
  ops::store_ls(t, lr_slot, t.gpr[0]);
  put_be32(ls + eg + 0x50, src);
  put_be32(ls + eg + 0x58, src + out_bytes);
  note_ls_write(t, eg + 0x50, 12);
  const u64 n = g_idx_native.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n == 1 || (n >= 65536 && (n & (n - 1)) == 0))
    LOG_I("edge", "DecompressIndexes run natively %llu times (ACVD_EDGE_IDX=0 turns it off)", (unsigned long long)n);
  return true;
}

// ---- dispatch ----
struct Fn {
  u32 off, len;
  u64 hash;
  bool (*run)(Thread&);
};
constexpr Fn kFns[] = {{kNormalizeOff, kNormalizeLen, kNormalizeHash, normalize},
                       {kTransformOff, kTransformLen, kTransformHash, transform},
                       {kDecompOff, kDecompLen, kDecompHash, decomp},
                       {kSkinOff, kSkinLen, kSkinHash, skin},
                       {kFillOff, kFillLen, kFillHash, zero_fill},
                       {kIdxOff, kIdxLen, kIdxHash, decomp_idx}};

// Per SPU thread: whether the code at a hooked address was the expected one, as of code_gen, and
// the write sequence number then (Thread::line_seq): a job writes into the image's first line every
// time (data before the first function), which bumps code_gen; code none of whose lines was written
// since is still the same and is not hashed again.
struct Checked {
  u32 pc = 0;
  u64 gen = 0, seq = 0;
  bool ok = false;
};
constexpr size_t kChecked = 16;  // the hooked functions and their callees, both slots
thread_local Checked t_checked_own[kChecked];
thread_local Checked* t_checked = t_checked_own;  // or the running job's own (bind_code_cache)

bool enabled() {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_EDGE_NATIVE");
    return !e || std::strcmp(e, "0") != 0;
  }();
  return on && rt::ab::edge_on();  // ACVD_AB: on and off in turns for paired measurements
}

bool seq_check_on() {  // ACVD_CODE_SEQ=0: hash again after every code_gen change
  static const bool on = [] {
    const char* e = std::getenv("ACVD_CODE_SEQ");
    return !e || std::strcmp(e, "0") != 0;
  }();
  return on;
}

bool code_ok(Thread& t, u32 pc, u32 len, u64 hash) {
  Checked* slot = nullptr;
  for (size_t i = 0; i < kChecked; ++i)
    if (t_checked[i].pc == pc) slot = &t_checked[i];
  if (slot && slot->gen == t.code_gen) return slot->ok;
  if (slot && slot->ok && seq_check_on()) {
    bool same = true;
    for (u32 l = pc >> 7; l <= (pc + len - 1) >> 7 && same; ++l) same = t.line_seq[l] <= slot->seq;
    if (same) {
      slot->gen = t.code_gen;
      return true;
    }
  }
  if (!slot) {
    slot = &t_checked[0];
    for (size_t i = 0; i < kChecked; ++i)
      if (t_checked[i].pc == 0) slot = &t_checked[i];
  }
  const bool ok = pc + len <= kLsSize && code_hash(t.ls + pc, len) == hash;
  // Mark the function's lines as code, so a job image loaded over it bumps code_gen.
  if (ok)
    for (u32 l = pc >> 7; l <= (pc + len - 1) >> 7; ++l) t.code_lines[l >> 6] |= 1ull << (l & 63);
  *slot = {pc, t.code_gen, t.write_seq, ok};
  return ok;
}

}  // namespace

void* new_code_cache() { return new Checked[kChecked]; }
void bind_code_cache(void* c) { t_checked = c ? static_cast<Checked*>(c) : t_checked_own; }

bool call(Thread& t) {
  if (!enabled()) return false;
  const u32 pc = t.pc;
  const u32 off = pc >= kSlotB ? pc - kSlotB : pc - kSlotA;
  if (off == kCullResume || off == kCullResume2) {
    if (!cull_enabled() || !code_ok(t, pc - off + kCullOff, kCullLen, kCullHash)) return false;
    return cull(t);  // sets t.pc itself (the call of +0x190)
  }
  for (const Fn& f : kFns) {
    if (f.off != off) continue;
    if (!code_ok(t, pc, f.len, f.hash) || !f.run(t)) return false;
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

// The zero fill: random destinations (aligned or not), counts, junk around and in the vector
// registers; every general register and the whole LS must be equal afterwards.
int test_fill(Rig& g, u32 slot, std::mt19937& rng) {
  constexpr u32 kLo = 0x13000, kHi = 0x30000;
  u64 cases = 0, bad = 0, declined_ok = 0;
  std::vector<u8> junk(kHi - kLo + 0x2000);
  while (cases < 4000) {
    const u32 count = cases < 70 ? u32(cases + 1) : 1 + rng() % (cases % 7 == 0 ? 2000 : 300);
    const u32 turns = (count + 15) / 16;
    u32 dst = kLo + (rng() % ((kHi - kLo - turns * 256) / 16)) * 16;
    if (cases % 3 == 0) dst += rng() % 16;  // an unaligned destination: the stores mask the low bits
    const bool nonzero_fill = cases % 11 == 10;
    for (size_t i = 0; i < junk.size(); i += 4) {
      const u32 w = rng();
      std::memcpy(&junk[i], &w, 4);
    }
    spu::Thread& a = *g.ref;
    for (Thread* t : {g.ref.get(), g.nat.get()}) {
      std::memcpy(t->ls + kLo - 0x100, junk.data(), kHi - kLo + 0x2000);
      std::mt19937 r2(u32(cases) * 7919u + 1);
      for (int i = 2; i < 128; ++i)
        for (int k = 0; k < 4; ++k) t->gpr[i].u32x[k] = r2();
      t->gpr[3].u32x[3] = dst;
      t->gpr[5].u32x[3] = nonzero_fill ? 7 : 0;
      t->gpr[7].u32x[3] = count;
      t->gpr[0] = ops::scalar(kSentinel);
      t->gpr[1] = ops::scalar(0x3fe00);
      t->pc = slot + kFillOff;
    }
    (void)a;
    if (nonzero_fill) {
      if (call(*g.nat) || g.nat->pc != slot + kFillOff) {
        std::printf("fill: a non-zero fill value was not declined\n");
        return 1;
      }
      ++declined_ok;
      ++cases;
      continue;
    }
    if (!run_to(*g.ref, kSentinel, 1u << 20)) {
      std::printf("fill: the SPU code did not return (count %u)\n", count);
      return 1;
    }
    if (!call(*g.nat) || g.nat->pc != kSentinel) {
      std::printf("fill: the native version did not run (count %u)\n", count);
      return 1;
    }
    bool diff = false;
    for (int i = 0; i < 128 && !diff; ++i)
      if (std::memcmp(&g.ref->gpr[i], &g.nat->gpr[i], 16)) {
        if (bad < 5) {
          std::printf("fill: count %u dst %05x: register $%d: SPU %08x %08x %08x %08x, native %08x %08x %08x %08x\n", count, dst, i, g.ref->gpr[i].u32x[3], g.ref->gpr[i].u32x[2], g.ref->gpr[i].u32x[1],
                      g.ref->gpr[i].u32x[0], g.nat->gpr[i].u32x[3], g.nat->gpr[i].u32x[2], g.nat->gpr[i].u32x[1], g.nat->gpr[i].u32x[0]);
        }
        diff = true;
      }
    if (!diff && std::memcmp(g.ref->ls + kLo - 0x100, g.nat->ls + kLo - 0x100, kHi - kLo + 0x2000)) {
      if (bad < 5) std::printf("fill: count %u dst %05x: the LS differs\n", count, dst);
      diff = true;
    }
    if (diff) ++bad;
    ++cases;
  }
  std::printf("zero fill, slot %05x: %llu calls (%llu declined as expected), %llu differ\n", slot, (unsigned long long)cases, (unsigned long long)declined_ok, (unsigned long long)bad);
  return bad ? 1 : 0;
}

void put_be(u8* p, u32 v) {
  v = __builtin_bswap32(v);
  std::memcpy(p, &v, 4);
}
u32 fbits(float f) {
  u32 b;
  std::memcpy(&b, &f, 4);
  return b;
}

// Random contexts: a camera-like viewProjection and localToWorld, a viewport, and positions in
// front of, behind and around the camera plane, with edge bit patterns mixed in.
int test_transform(Rig& g, u32 slot, std::mt19937& rng) {
  constexpr u32 kCtx = 0x13000, kIn = 0x14000, kOut = 0x24000, kMaxN = 4096;
  u64 verts = 0, cases = 0, bad = 0;
  std::uniform_real_distribution<float> u(-1.0f, 1.0f);
  std::vector<u8> ctx(0x140), in(kMaxN * 16), out(kMaxN * 16);
  while (verts < 1000000) {
    const u32 count = cases < 40 ? u32(cases) : rng() % 4 == 0 ? rng() % 64 : rng() % kMaxN;
    const int kind = cases < 40 ? 0 : int(rng() % 4);  // 0 mixed, 1 normal, 2 near the camera plane, 3 edges
    const bool in_place = rng() % 8 == 0;
    auto num = [&](float scale) {
      if (kind == 3 && rng() % 3 == 0) return edge_float(rng);
      if (kind == 0 && rng() % 16 == 0) return edge_float(rng);
      return fbits(u(rng) * scale);
    };
    std::fill(ctx.begin(), ctx.end(), 0);
    const u32 idx = rng() % 16;
    ctx[0] = u8((rng() & 0xf0) | idx);
    put_be(&ctx[4], rng());  // other fields around the count
    put_be(&ctx[6], (be32(&ctx[6]) & ~0x3ffffu) | count);
    for (u32 k = 0; k < 16; ++k) put_be(&ctx[0x10 + 4 * k], kOut);
    put_be(&ctx[0x10 + 4 * idx], in_place ? kIn : kOut);
    put_be(&ctx[0x5c], kIn);
    for (u32 k = 0; k < 12; ++k) put_be(&ctx[0xa0 + 4 * k], num(k % 4 == 3 ? 50.0f : 1.5f));
    for (u32 k = 0; k < 16; ++k) put_be(&ctx[0xe0 + 4 * k], num(k % 4 == 3 ? 10.0f : 2.0f));
    const u32 vx = rng() % 1280, vy = rng() % 720, vw = rng() % 70000, vh = rng() % 70000;
    ctx[0xd0] = u8(vx >> 8), ctx[0xd1] = u8(vx), ctx[0xd2] = u8(vy >> 8), ctx[0xd3] = u8(vy);
    ctx[0xd4] = u8(vw >> 8), ctx[0xd5] = u8(vw), ctx[0xd6] = u8(vh >> 8), ctx[0xd7] = u8(vh);
    put_be(&ctx[0xd8], num(1.0f));
    put_be(&ctx[0xdc], num(1.0f));
    for (u32 k = 0; k < 4; ++k) put_be(&ctx[0x120 + 4 * k], num(1000.0f));
    for (u32 k = 0; k < 4; ++k) put_be(&ctx[0x130 + 4 * k], num(2000.0f));
    for (u32 i = 0; i < in.size(); i += 4) put_be(&in[i], num(kind == 2 ? 1e-3f : 100.0f));
    for (u32 i = 0; i < out.size(); i += 4) put_be(&out[i], rng());
    for (Thread* t : {g.ref.get(), g.nat.get()}) {
      std::memcpy(t->ls + kCtx, ctx.data(), ctx.size());
      std::memcpy(t->ls + kIn, in.data(), in.size());
      std::memcpy(t->ls + kOut, out.data(), out.size());
      t->gpr[3] = ops::scalar(kCtx);
      t->gpr[0] = ops::scalar(kSentinel);
      t->gpr[1] = ops::scalar(0x3fe00);
      t->gpr[80] = ops::scalar(0x80808080u);
      t->gpr[126] = ops::scalar(0x12612612u);
      t->pc = slot + kTransformOff;
    }
    if (!run_to(*g.ref, kSentinel, 1u << 20)) {
      std::printf("transform: the SPU code did not return (count %u)\n", count);
      return 1;
    }
    if (count == 0) {  // left to the SPU code
      if (call(*g.nat)) {
        std::printf("transform: the native version ran for no vertexes\n");
        return 1;
      }
      std::memcpy(g.nat->ls, g.ref->ls, kLsSize);
      ++cases;
      continue;
    }
    if (!call(*g.nat) || g.nat->pc != kSentinel) {
      std::printf("transform: the native version did not run (count %u)\n", count);
      return 1;
    }
    if (std::memcmp(g.ref->ls, g.nat->ls, kLsSize) != 0) {
      if (bad++ < 5)
        for (u32 a = 0; a < kLsSize; a += 4)
          if (std::memcmp(g.ref->ls + a, g.nat->ls + a, 4)) {
            const u32 base = a >= kOut && !in_place ? kOut : kIn, v = (a - base) / 16;
            std::printf("transform: count %u kind %d%s: LS %05x (vertex %u word %u): SPU %08x, native %08x; input %08x %08x %08x\n",
                        count, kind, in_place ? " in place" : "", a, v, (a / 4) & 3, be32(g.ref->ls + a),
                        be32(g.nat->ls + a), be32(&in[v * 16 % in.size()]), be32(&in[(v * 16 + 4) % in.size()]),
                        be32(&in[(v * 16 + 8) % in.size()]));
            break;
          }
      std::memcpy(g.nat->ls, g.ref->ls, kLsSize);
    }
    verts += count;
    ++cases;
  }
  std::printf("transform, slot %05x: %llu calls, %llu vertexes, %llu differ\n", slot, (unsigned long long)cases,
              (unsigned long long)verts, (unsigned long long)bad);
  return bad ? 1 : 0;
}

// LS of the two threads equal outside [skip_a, skip_a + skip_n) and [skip_b, skip_b + skip_m)?
// Prints the first difference.
bool ls_equal(Thread& a, Thread& b, u32 skip_a, u32 skip_n, u32 skip_b, u32 skip_m, const char* what, u32 skip_c = 0,
              u32 skip_o = 0, u32 skip_d = 0, u32 skip_p = 0) {
  for (u32 x = 0; x < kLsSize; x += 16) {
    if ((x >= skip_a && x - skip_a < skip_n) || (x >= skip_b && x - skip_b < skip_m) || (x >= skip_c && x - skip_c < skip_o) ||
        (x >= skip_d && x - skip_d < skip_p))
      continue;
    if (std::memcmp(a.ls + x, b.ls + x, 16) == 0) continue;
    for (u32 k = 0; k < 16; k += 4)
      if (std::memcmp(a.ls + x + k, b.ls + x + k, 4))
        std::printf("%s: LS %05x: SPU %08x, native %08x\n", what, x + k, be32(a.ls + x + k), be32(b.ls + x + k));
    return false;
  }
  return true;
}

u32 g_scratch_max = 0;  // the most bytes of the scratch table the SPU code changed
u64 g_skin_lazy_cases = 0;  // cases run for the positions only and finished afterwards

// Runs skin on both threads from the same state (LS and $0 $1 $3 $4 $5 set already). 1 if they
// differ, 0 if equal, -1 if the native version declined (then the SPU's result is copied over).
int skin_case(Rig& g, u32 slot, const char* what) {
  Thread& ref = *g.ref;
  Thread& nat = *g.nat;
  const u32 ret = ref.gpr[0].u32x[3] & 0x3fffc, sp = ref.gpr[1].u32x[3] & 0x3fff0;
  const u8* c = ref.ls + (ref.gpr[3].u32x[3] & 0x3fff0);
  const u32 extra = be32(c + 0x10 + (c[0] & 15) * 4) & 0x3fff0;
  ref.pc = nat.pc = slot + kSkinOff;
  std::vector<u8> before(ref.ls + extra, ref.ls + std::min<u32>(kLsSize, extra + 0x10000));
  if (!run_to(ref, ret, 1u << 22)) {
    std::printf("%s: the SPU code did not return\n", what);
    return 1;
  }
  if (c[0] == 0x83 && extra == 0x22400)  // the random layout: nothing else in that range
    for (u32 k = 0; k < before.size(); ++k)
      if (before[k] != ref.ls[extra + k] && k >= g_scratch_max) g_scratch_max = k + 1;
  static u32 turn = 0;
  nat.skin_lazy = ++turn & 1;  // every other case for the positions only (as in the job runner)
  nat.skin_pend = 0;
  if (!call(nat)) {
    std::memcpy(nat.ls, ref.ls, kLsSize);
    return -1;
  }
  if (nat.pc != ret) {
    std::printf("%s: the native version returned to %05x\n", what, nat.pc);
    return 1;
  }
  bool eq = true;
  if (nat.skin_pend) {  // positions, matrices and context now; normals and tangents after skin_finish
    const u32 len = nat.skin_n8 * 16;
    eq = ls_equal(ref, nat, sp - 0x2000, 0x2000, extra, 0x10000, what, nat.skin_nrm, len, nat.skin_tan, len);
    skin_finish(nat);
    ++g_skin_lazy_cases;
  }
  eq = eq && ls_equal(ref, nat, sp - 0x2000, 0x2000, extra, 0x10000, what);
  std::memcpy(nat.ls, ref.ls, kLsSize);
  return eq ? 0 : 1;
}

void set_regs(Thread& t, const ppu::v128 r[5]) {
  t.gpr[0] = r[0];
  t.gpr[1] = r[1];
  t.gpr[3] = r[2];
  t.gpr[4] = r[3];
  t.gpr[5] = r[4];
}

// Random skinning contexts of the kind the game uses, and the LS snapshots of real calls in
// local/diag/skin_ls_*.bin if they are there (taken at the function's entry; LS, then $0 $1 $3
// $4 $5 and the pc).
int test_skin(Rig& g, u32 slot, std::mt19937& rng) {
  u64 verts = 0, cases = 0, bad = 0, declined = 0;
  std::uniform_real_distribution<float> u(-1.0f, 1.0f);
  auto num = [&](float scale, int kind) {
    if (kind == 3 && rng() % 3 == 0) return edge_float(rng);
    if (kind == 0 && rng() % 16 == 0) return edge_float(rng);
    return fbits(u(rng) * scale);
  };
  // Snapshots first.
  std::vector<std::vector<u8>> snaps;
  for (const char* name : {"local/diag/skin_ls_8335000007.bin", "local/diag/skin_ls_8325000007.bin"}) {
    std::ifstream f(name, std::ios::binary);
    std::vector<u8> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (d.size() == kLsSize + 5 * 16 + 4) snaps.push_back(std::move(d));
  }
  for (size_t si = 0; si < snaps.size(); ++si) {
    const std::vector<u8>& d = snaps[si];
    ppu::v128 r[5];
    std::memcpy(r, d.data() + kLsSize, sizeof r);
    u32 pc;
    std::memcpy(&pc, d.data() + kLsSize + 80, 4);
    if (pc - kSkinOff != slot) continue;  // taken in the other slot
    const u32 eg = r[2].u32x[3] & 0x3fff0;
    const u32 count0 = (u32(d[eg + 8]) << 8) | d[eg + 9];
    for (int rep = 0; rep < 200; ++rep) {
      for (Thread* t : {g.ref.get(), g.nat.get()}) {
        std::memcpy(t->ls, d.data(), kLsSize);
        set_regs(*t, r);
      }
      u32 count = count0;
      if (rep > 0) {  // other counts and numbers on the same layout
        count = 1 + rng() % count0;
        const int kind = int(rng() % 4);
        const u8* c = g.ref->ls + eg;
        const u32 tabs[] = {be32(c + 0x5c), be32(c + 0x60), be32(c + 0x64)};
        for (u32 tb : tabs)
          for (u32 i = 0; i < ((count0 + 7) & ~7u) * 16; i += 4) {
            u32 v = num(tb == tabs[0] ? 2.0f : 1.0f, kind);
            if (tb == tabs[1] && (i & 15) == 0) v = (v & ~0xffu) | g.ref->ls[tb + i + 3];  // keep the bone index
            put_be(g.ref->ls + tb + i, v);
          }
        const u32 mats = r[3].u32x[3], mcnt = r[4].u32x[3];
        for (u32 i = 0; i < mcnt * 48; i += 4) put_be(g.ref->ls + mats + i, num((i & 15) == 12 ? 5.0f : 1.0f, kind));
        g.ref->ls[eg + 8] = u8(count >> 8);
        g.ref->ls[eg + 9] = u8(count);
        std::memcpy(g.nat->ls, g.ref->ls, kLsSize);
      }
      char what[64];
      std::snprintf(what, sizeof what, "skin, snapshot %zu, count %u", si, count);
      const int rc = skin_case(g, slot, what);
      if (rc > 0) ++bad;
      if (rc < 0) ++declined;
      verts += count;
      ++cases;
      if (bad > 5) break;
    }
  }
  // Random contexts.
  constexpr u32 kEg = 0x13000, kMats = 0x13200, kPos = 0x16400, kNrm = 0x1a400, kTan = 0x1e400, kExtra = 0x22400;
  constexpr u32 kMax = 1024;
  while (verts < 2000000 && bad <= 5) {
    const u32 count = cases % 50 == 0 ? 1 + u32(cases / 50 % 16) : 1 + rng() % kMax;
    const u32 mcnt = rng() % 8 == 0 ? 1 + rng() % 256 : 1 + rng() % 16;
    const int kind = int(rng() % 4);
    Thread& t = *g.ref;
    std::memset(t.ls + kEg, 0, 0x180);
    u8* c = t.ls + kEg;
    const u8 cfg_pick[] = {0x83, 0x83, 0x83, 0x83, 0x80, 0x93, 0x03, 0x87};
    c[0] = cfg_pick[rng() % sizeof cfg_pick];
    c[6] = u8((rng() & 0xf0) | (rng() % 8 == 0 ? rng() % 7 : 5));
    c[7] = rng() % 8 == 0 ? u8(rng() % 4) : 0;
    c[8] = u8(count >> 8);
    c[9] = u8(count);
    const u32 tabs[] = {kPos, kNrm, kTan, kExtra};
    for (u32 k = 0; k < 4; ++k) put_be(c + 0x10 + 4 * k, tabs[k]);
    put_be(c + 0x58, 0x12340);
    put_be(c + 0x5c, kPos);
    put_be(c + 0x60, kNrm);
    put_be(c + 0x64, kTan);
    for (u32 i = 0; i < mcnt * 48; i += 4) put_be(t.ls + kMats + i, num((i & 15) == 12 ? 5.0f : 1.0f, kind));
    const u32 n8 = (count + 7) & ~7u;
    for (u32 i = 0; i < n8 * 16; i += 4) {
      put_be(t.ls + kPos + i, num(2.0f, kind));
      u32 nv = num(1.0f, kind);
      if ((i & 15) == 0) nv = (nv & ~0xffu) | (rng() % mcnt);
      put_be(t.ls + kNrm + i, nv);
      put_be(t.ls + kTan + i, num(1.0f, kind));
    }
    if (rng() % 16 == 0) t.ls[kNrm + 16 * (rng() % ((count + 3) & ~3u)) + 3] = 255;  // a bone out of range
    t.gpr[0] = ops::scalar(kSentinel);
    t.gpr[1] = ops::scalar(0x3fe00);
    t.gpr[3] = ops::scalar(kEg);
    t.gpr[4] = ops::scalar(kMats);
    t.gpr[5] = ops::scalar(mcnt);
    std::memcpy(g.nat->ls, t.ls, kLsSize);
    for (int r : {0, 1, 3, 4, 5}) g.nat->gpr[r] = t.gpr[r];
    char what[96];
    std::snprintf(what, sizeof what, "skin, count %u, %u matrices, kind %d, cfg %02x %02x %02x", count, mcnt, kind, c[0], c[6], c[7]);
    const int rc = skin_case(g, slot, what);
    if (rc > 0) ++bad;
    if (rc < 0) ++declined;
    verts += count;
    ++cases;
  }
  std::printf("skin, slot %05x: %llu calls (%zu snapshots, %llu positions only + finished), %llu vertexes, %llu left to the SPU code, %llu differ; scratch used: %u bytes\n", slot,
              (unsigned long long)cases, snaps.size(), (unsigned long long)g_skin_lazy_cases, (unsigned long long)verts, (unsigned long long)declined,
              (unsigned long long)bad, g_scratch_max);
  return bad ? 1 : 0;
}

// The cull loop: random contexts, index buffers and screen-space vertexes (snapped coordinates
// that coincide, all clip flag combinations, extended-range numbers); the SPU code from +0x4AE0
// to the call of +0x190 against the native loop; the whole LS and the registers r0, r1, r3, r4,
// r80, r81 compared.
int test_cull(Rig& g, u32 slot, std::mt19937& rng) {
  constexpr u32 kCtx = 0x13000, kIdx = 0x14000, kVtx = 0x24000, kSp = 0x3fe00;
  u64 cases = 0, tris_total = 0, kept_total = 0, bad = 0, declined = 0, declined_expected = 0;
  double spu_s = 0, nat_s = 0, spu3 = 0, nat3 = 0;  // time of the runs that both did (all, plain numbers)
  u64 tris3 = 0;
  using clk = std::chrono::steady_clock;
  std::uniform_real_distribution<float> u(0.0f, 1.0f);
  Thread& ref = *g.ref;
  Thread& nat = *g.nat;
  {  // a random background for everything outside the job image
    std::vector<u8> bg(kLsSize);
    for (auto& b : bg) b = u8(rng());
    std::memcpy(ref.ls, bg.data(), slot);
    const u32 job_end = slot + (kSlotB - kSlotA);
    if (job_end < kLsSize) std::memcpy(ref.ls + job_end, bg.data() + job_end, kLsSize - job_end);
  }
  while (tris_total < 3000000) {
    const u32 tris = cases < 64 ? u32(cases) : rng() % 4 == 0 ? rng() % 16 : rng() % 1500;
    const u32 ni = 3 * tris + (rng() % 4 == 0 ? rng() % 3 : 0);
    const u32 nverts = 1 + rng() % 600;
    const int kind = int(rng() % 4);  // 0 mixed, 1 small screen (many flat triangles), 2 edges, 3 plain
    const u32 v0 = rng() % 16;
    u8* c = ref.ls + kCtx;
    for (u32 i = 0; i < 0x200; ++i) c[i] = u8(rng());
    c[0x190] = u8(ni >> 8), c[0x191] = u8(ni);
    put_be(c + 0x50, kIdx);
    const bool misaligned = rng() % 64 == 0;
    if (misaligned) put_be(c + 0x50, kIdx + 8);
    for (u32 k = 0; k < 16; ++k) put_be(c + 16 + 4 * k, kVtx);
    static const u8 kFmt[] = {0, 0, 0, 0, 1, 2, 3, 4, 6, 255, 5};
    c[0x140] = kFmt[rng() % (cases < 64 ? 10 : 11)];
    static const u32 kMode[] = {1, 2, 3, 1, 2, 3, 4, 0x80000001u};
    const u32 mode = kMode[rng() % (cases < 64 ? 6 : 8)];
    // Vertexes: x, y in pixels, clip flags, w.
    auto coord = [&](float range) -> u32 {
      if (kind == 2 && rng() % 3 == 0) return edge_float(rng);
      if (kind == 0 && rng() % 32 == 0) return edge_float(rng);
      const float f = kind == 1 ? float(rng() % 6) + (rng() % 2 ? 0.5f : u(rng)) : (u(rng) * 1.2f - 0.1f) * range;
      return fbits(rng() % 8 == 0 ? std::floor(f) - 0.5f : f);
    };
    for (u32 i = 0; i < nverts + 16; ++i) {
      u8* v = ref.ls + kVtx + 16 * i;
      put_be(v, coord(1280.0f));
      put_be(v + 4, coord(720.0f));
      u32 flags = (rng() % 5 ? 2u : 0u) | (rng() % 8 == 0 ? 4u : 0u) | (rng() % 3 == 0 ? (rng() & 0xf8u) : 0u);
      if (rng() % 64 == 0) flags = rng();
      put_be(v + 8, flags);
      put_be(v + 12, rng());
    }
    // Indexes, with repeats (degenerate triangles), and the bytes after them.
    const u32 idx_bytes = 6 * tris + 64;
    for (u32 i = 0; i < idx_bytes; i += 2) {
      u32 x = rng() % nverts;
      if (i >= 2 && rng() % 8 == 0) x = (u32(ref.ls[kIdx + i - 2]) << 8) | ref.ls[kIdx + i - 1];
      { const bool wild = rng() % 512 == 0; const u32 w = rng() & 0xffff; if (wild && !std::getenv("ACVD_SELFTEST_NOWILD")) x = w; }
      ref.ls[kIdx + i] = u8(x >> 8), ref.ls[kIdx + i + 1] = u8(x);
    }
    for (int r = 0; r < 128; ++r)
      for (int k = 0; k < 4; ++k) ref.gpr[r].u32x[k] = rng();
    ref.gpr[80].u32x[3] = mode;
    ref.gpr[81].u32x[3] = kCtx;
    ref.gpr[82].u32x[3] = v0;
    ref.gpr[126] = ops::scalar(slot);
    ref.gpr[1] = ops::scalar(kSp);
    std::memcpy(nat.ls, ref.ls, kLsSize);
    std::memcpy(nat.gpr, ref.gpr, sizeof ref.gpr);
    ref.pc = slot + kCullResume2;
    nat.pc = slot + ((cases & 1) ? kCullResume : kCullResume2);
    const bool expect = !misaligned && c[0x140] != 5 && mode >= 1 && mode <= 3;
    const auto t0 = clk::now();
    const bool ran = call(nat);
    const auto t1 = clk::now();
    if (!ran) {
      ++declined;
      if (!expect) ++declined_expected;
      else if (bad++ < 5) std::printf("cull: case %llu: the native loop declined (mode %u, fmt %u)\n", (unsigned long long)cases, mode, c[0x140]);
      ++cases;
      continue;
    }
    if (!expect && bad++ < 5) std::printf("cull: case %llu: ran natively but should not have\n", (unsigned long long)cases);
    const auto t2 = clk::now();
    const bool done = run_to(ref, slot + kCullStoreEnd, 1u << 22);
    spu_s += std::chrono::duration<double>(clk::now() - t2).count();
    nat_s += std::chrono::duration<double>(t1 - t0).count();
    if (kind == 3) {
      spu3 += std::chrono::duration<double>(clk::now() - t2).count();
      nat3 += std::chrono::duration<double>(t1 - t0).count();
      tris3 += tris;
    }
    if (!done) {
      std::printf("cull: the SPU code did not reach +0x190 (case %llu, %u triangles)\n", (unsigned long long)cases, tris);
      return 1;
    }
    bool same = nat.pc == ref.pc;
    for (int r : {0, 1, 3, 4, 80, 81}) same = same && std::memcmp(&nat.gpr[r], &ref.gpr[r], 16) == 0;
    const bool ls_same = std::memcmp(nat.ls, ref.ls, kLsSize) == 0;
    if ((!same || !ls_same) && bad++ < 5) {
      std::printf("cull: case %llu: %u triangles, mode %u, fmt %u, kind %d: pc %05x/%05x, r80 %08x/%08x, regs %s\n",
                  (unsigned long long)cases, tris, mode, c[0x140], kind, ref.pc, nat.pc, ref.gpr[80].u32x[3], nat.gpr[80].u32x[3],
                  same ? "same" : "differ");
      {  // the first output index that differs: the triangle the native loop dropped (or kept)
        const u32 kept = ref.gpr[80].u32x[3];
        for (u32 p = 0; p < std::max<u32>(kept, nat.gpr[80].u32x[3]) + 3; p += 3) {
          const u8* x = ref.ls + kIdx + 2 * p;
          const u8* y = nat.ls + kIdx + 2 * p;
          if (!std::memcmp(x, y, 6)) continue;
          std::printf("  output triangle %u: SPU %02x%02x %02x%02x %02x%02x, native %02x%02x %02x%02x %02x%02x\n", p / 3, x[0], x[1], x[2], x[3], x[4], x[5], y[0], y[1], y[2], y[3], y[4], y[5]);
          for (int e = 0; e < 3; ++e) {
            const u32 vi = (u32(x[2 * e]) << 8 | x[2 * e + 1]) + 0;
            if (kVtx + 16 * vi + 16 > kLsSize) continue;
            const u8* v = ref.ls + kVtx + 16 * vi;
            auto be = [&](int o) { return __builtin_bswap32(*reinterpret_cast<const u32*>(v + o)); };
            float fx, fy;
            u32 bx = be(0), by = be(4);
            std::memcpy(&fx, &bx, 4);
            std::memcpy(&fy, &by, 4);
            std::printf("    vertex %u: x %08x (%g) y %08x (%g) flags %08x w %08x\n", vi, bx, fx, by, fy, be(8), be(12));
          }
          std::printf("    v0 %u, ctx[0x140] %u, total ni %u\n", v0, c[0x140], ni);
          break;
        }
      }
      for (u32 a = 0; a < kLsSize; a += 16)
        if (std::memcmp(nat.ls + a, ref.ls + a, 16)) {
          std::printf("  LS %05x: SPU", a);
          for (int k = 0; k < 16; ++k) std::printf(" %02x", ref.ls[a + k]);
          std::printf("\n           native");
          for (int k = 0; k < 16; ++k) std::printf(" %02x", nat.ls[a + k]);
          std::printf("\n");
          break;
        }
    }
    kept_total += ref.gpr[80].u32x[3] / 3;
    tris_total += tris;
    ++cases;
  }
  std::printf("cull, slot %05x: %llu calls, %llu triangles (%llu kept), %llu declined (%llu as expected), %llu differ; "
              "per 1000 triangles: SPU code %.1f us, native %.1f us (plain numbers: %.1f / %.1f)\n", slot,
              (unsigned long long)cases, (unsigned long long)tris_total, (unsigned long long)kept_total,
              (unsigned long long)declined, (unsigned long long)declined_expected, (unsigned long long)bad,
              spu_s * 1e9 / double(tris_total), nat_s * 1e9 / double(tris_total), spu3 * 1e9 / double(tris3), nat3 * 1e9 / double(tris3));
  return bad ? 1 : 0;
}

int decomp_case(Rig& g, u32 slot, const char* what) {
  Thread& ref = *g.ref;
  Thread& nat = *g.nat;
  const u32 sp = ref.gpr[1].u32x[3] & 0x3fff0;
  ref.pc = nat.pc = slot + kDecompOff;
  if (!run_to(ref, kSentinel, 1u << 22)) {
    std::printf("%s: the SPU code did not return\n", what);
    return 1;
  }
  if (!call(nat)) {
    std::memcpy(nat.ls, ref.ls, kLsSize);
    return -1;
  }
  if (nat.pc != kSentinel) {
    std::printf("%s: the native version returned to %05x\n", what, nat.pc);
    return 1;
  }
  const bool eq = ls_equal(ref, nat, sp - 0x2000, 0x2000, 0, 0, what);
  std::memcpy(nat.ls, ref.ls, kLsSize);
  return eq ? 0 : 1;
}

int test_decomp(Rig& g, u32 slot, std::mt19937& rng) {
  constexpr u32 kEg = 0x13000, kSrc = 0x13400, kUt0 = 0x16000, kUt1 = 0x18000, kUt2 = 0x1a000, kExtra = 0x1c000;
  constexpr u32 kRegion = 0x13000, kRegionLen = 0xa000;
  u64 verts = 0, cases = 0, bad = 0, declined = 0;
  std::uniform_real_distribution<float> u(-100.0f, 100.0f);
  for (int it = 0; it < 6000 && bad <= 5; ++it) {
    const u32 count = it % 23 == 0 ? 1 + u32(it / 23 % 16) : it % 5 == 0 ? 1 + rng() % 400 : 1 + rng() % 64;
    const u32 flavor = 1 + rng() % 6;
    const bool do_skin_idx = (flavor >= 1 && flavor <= 6);
    const bool do_skin_wt = (flavor >= 1 && flavor <= 3);
    const u32 bits = rng() % 5 == 0 ? 0 : 1 + rng() % 8;
    const u32 num_comp = do_skin_wt ? 2 + rng() % 3 : 1 + rng() % 4;
    const u32 n8 = (count + 7) & ~7u;
    const u32 pos_bytes = n8 * 6;
    const u32 off_idx = (0x30 + pos_bytes + 15) & ~15u;
    u32 idx_out_verts = 0, idx_in_bytes = 0, wt_out_verts = 0, wt_in_bytes = 0;
    if (do_skin_idx) {
      if (bits == 0) {
        idx_out_verts = (count + 15) & ~15u;
      } else {
        const u32 bpv = bits * num_comp;
        const u32 total_bits = (bpv * count + 3) & ~3u;
        const u32 step = bpv * 4u;
        idx_out_verts = ((total_bits + step - 1) / step) * 4u;
        idx_in_bytes = ((idx_out_verts * bpv + 7) >> 3) + 2u;
      }
    }
    const u32 off_wt = (off_idx + idx_in_bytes + 15) & ~15u;
    if (do_skin_wt) {
      if (num_comp == 2) {
        wt_out_verts = (count + 15) & ~15u;
        wt_in_bytes = wt_out_verts;
      } else if (num_comp == 3) {
        wt_out_verts = (count + 7) & ~7u;
        wt_in_bytes = wt_out_verts * 2u;
      } else {
        wt_out_verts = (count + 15) & ~15u;
        wt_in_bytes = wt_out_verts * 3u;
      }
    }
    (void)wt_in_bytes;
    Thread& t = *g.ref;
    for (u32 o = 0; o < kRegionLen; o += 4) put_be(t.ls + kRegion + o, rng());
    u8* c = t.ls + kEg;
    std::memset(c, 0, 0x1a0);
    c[0] = 0x83;
    c[2] = 0xFE;
    c[6] = u8(flavor);
    c[7] = 0;
    c[8] = u8(count >> 8);
    c[9] = u8(count);
    put_be32(c + 0x10, kUt0);
    put_be32(c + 0x14, kUt1);
    put_be32(c + 0x18, kUt2);
    put_be32(c + 0x1c, kExtra);
    put_be32(c + 0x50, 0x12340);
    put_be32(c + 0x54, 0x22220);
    put_be32(c + 0x58, 0x12340);
    put_be32(c + 0x5c, 0x33330);
    put_be32(c + 0x60, 0x33340);
    put_be32(c + 0x64, 0x33350);
    std::memset(c + 0x160, 0xAA, 16);
    u8* sh = t.ls + kSrc;
    put_be32(sh + 0x20, off_idx);
    put_be32(sh + 0x24, off_wt);
    sh[0x28] = u8(bits);
    sh[0x29] = u8(num_comp);
    std::memset(sh + 0x2a, 0, 6);
    for (int k = 0; k < 4; ++k) {
      float sf = u(rng) * 1e2f;
      if (rng() % 12 == 0) sf = 0.0f;
      if (rng() % 40 == 0) sf = u(rng) * 1e-30f;  // tiny: products flush to zero
      put_be32(sh + k * 4, fbits(sf));
    }
    for (int k = 0; k < 4; ++k) {
      float of = u(rng) * 1e4f;
      if (rng() % 12 == 0) of = 0.0f;
      put_be32(sh + 0x10 + k * 4, fbits(of));
    }
    std::memcpy(g.nat->ls + kRegion, t.ls + kRegion, kRegionLen);
    for (Thread* th : {g.ref.get(), g.nat.get()}) {
      for (auto& r : th->gpr) r = ppu::v128{};
      th->gpr[0] = ops::scalar(kSentinel);
      th->gpr[1] = ops::scalar(0x3fe00);
      th->gpr[3] = ops::scalar(kEg);
      th->gpr[4] = ops::scalar(kSrc);
    }
    char what[96];
    std::snprintf(what, sizeof what, "decomp, count %u, flavor %u, bits %u, comp %u, idx %u, wt %u",
                  count, flavor, bits, num_comp, idx_out_verts, wt_out_verts);
    const int rc = decomp_case(g, slot, what);
    if (rc > 0) ++bad;
    if (rc < 0) ++declined;
    verts += count;
    ++cases;
  }
  std::printf("decomp, slot %05x: %llu calls, %llu vertexes, %llu left to the SPU code, %llu differ\n", slot,
              (unsigned long long)cases, (unsigned long long)verts, (unsigned long long)declined, (unsigned long long)bad);
  return bad ? 1 : 0;
}

// DecompressIndexes, the SPU code's side: run from the entry (t.pc) to the return at kSentinel
// (where the caller put "br ."), doing the three-instruction store of +0x190, which has no
// compiled version in this harness, by hand when the decoding path calls it.
bool idx_run_spu(Thread& r, u32 slot) {
  const u32 eg = r.gpr[3].u32x[3] & 0x3fff0;
  const u32 flavor = r.ls[eg + 6] >> 4, n_idx = be16(r.ls + eg + 0x190);
  if (n_idx && (flavor == 2 || flavor == 3)) {
    if (!run_to(r, slot + kCullStoreEnd, 1u << 22)) return false;
    put_be32(r.ls + (r.gpr[3].u32x[3] & 0x3fff0) + 0x58, r.gpr[4].u32x[3]);
    r.pc = r.gpr[0].u32x[3] & 0x3fffc;
  }
  return run_to(r, kSentinel, 1u << 22);
}

// Compares the SPU code's result with the native one: $0, $1, $80-$127 and the whole LS except
// the stack frame below $1, which the native version leaves alone. `before` is the LS at the entry.
bool idx_equal(const Thread& ref, const Thread& nat, const u8* before, u32 eg, u32 src, u32 r1, const char* what, u64& bad) {
  bool diff = false;
  for (int i = 0; i < 128; ++i)
    if ((i < 2 || i >= 80) && std::memcmp(&ref.gpr[i], &nat.gpr[i], 16)) {
      if (bad < 6) std::printf("%s: register $%d differs\n", what, i);
      diff = true;
    }
  const u32 n_idx = be16(before + eg + 0x190);
  auto masked = [&](u32 i) { return i + 80 >= r1 && i < r1; };
  u32 rs = 0, re = 0, count = 0;
  std::string ranges;
  for (u32 i = 0; i <= kLsSize; ++i) {
    const bool d = i < kLsSize && !masked(i) && ref.ls[i] != nat.ls[i];
    if (d) {
      ++count;
      if (!rs || i > re + 64) {
        if (rs) ranges += ac4::strprintf(" %05x..%05x", rs, re);
        rs = i;
      }
      re = i;
    }
  }
  if (rs) ranges += ac4::strprintf(" %05x..%05x", rs, re);
  if (count) {
    if (bad < 6) std::printf("%s: eg %05x src %05x n %u: %u LS bytes differ:%s\n", what, eg, src, n_idx, count, ranges.c_str());
    diff = true;
  }
  if (diff) ++bad;
  return !diff;
}

// DecompressIndexes on snapshots of real calls (local/diag/idx_dump/idx_*.bin: the whole LS, the
// 128 registers and the pc at the function's entry), if they are there.
int test_idx_real(Rig& g, u32 slot) {
  u64 n = 0, bad = 0, declined = 0, idx_total = 0;
  double t_spu = 0, t_nat = 0;
  using clk = std::chrono::steady_clock;
  std::vector<u8> d(kLsSize + 2048 + 4);
  for (u32 k = 0; k < 1000; ++k) {
    char name[64];
    std::snprintf(name, sizeof name, "local/diag/idx_dump/idx_%03u.bin", k);
    FILE* f = std::fopen(name, "rb");
    if (!f) break;
    const size_t got = std::fread(d.data(), 1, d.size(), f);
    std::fclose(f);
    if (got != d.size()) continue;
    u32 pc;
    std::memcpy(&pc, &d[kLsSize + 2048], 4);
    const u32 base = pc >= kSlotB ? kSlotB : kSlotA;
    if (pc - base != kIdxOff || base != slot) continue;
    for (Thread* t : {g.ref.get(), g.nat.get()}) {
      std::memcpy(t->ls, d.data(), kLsSize);
      std::memcpy(t->gpr, &d[kLsSize], 2048);
      put_be32(t->ls + kSentinel, 0x32000000);  // br .
      t->gpr[0] = ops::scalar(kSentinel);
      t->pc = pc;
    }
    std::vector<u8> before(g.ref->ls, g.ref->ls + kLsSize);
    const u32 eg = g.ref->gpr[3].u32x[3], src = g.ref->gpr[4].u32x[3], r1 = g.ref->gpr[1].u32x[3];
    ++n;
    const auto t0 = clk::now();
    const bool took = call(*g.nat);
    const auto t1 = clk::now();
    if (!took) {
      ++declined;
      continue;
    }
    if (!idx_run_spu(*g.ref, slot)) {
      std::printf("idx real %u: the SPU code did not return\n", k);
      return 1;
    }
    t_nat += std::chrono::duration<double, std::micro>(t1 - t0).count();
    t_spu += std::chrono::duration<double, std::micro>(clk::now() - t1).count();
    idx_total += be16(before.data() + eg + 0x190);
    char what[48];
    std::snprintf(what, sizeof what, "idx real %u", k);
    idx_equal(*g.ref, *g.nat, before.data(), eg, src, r1, what, bad);
  }
  std::printf("DecompressIndexes, real calls, slot %05x: %llu snapshots (%llu declined), %llu differ", slot, (unsigned long long)n,
              (unsigned long long)declined, (unsigned long long)bad);
  if (idx_total)  // one cold call each: a rough figure
    std::printf("; per 1000 indexes: SPU code %.1f us, native %.1f us", 1000 * t_spu / double(idx_total), 1000 * t_nat / double(idx_total));
  std::printf("\n");
  return bad ? 1 : 0;
}

// DecompressIndexes: random well-formed streams (every flavor, counts, bit widths, densities of
// the 1-bit stream, triangle codes) and junk around them.
int test_idx(Rig& g, u32 slot, std::mt19937& rng) {
  constexpr u32 kCtx = 0x13000, kSrc = 0x13400, kScratch = 0x20000, kLo = 0x12f00, kHi = 0x30000;
  u64 cases = 0, bad = 0, declined = 0, idx_total = 0;
  std::vector<u8> win(kHi - kLo);
  while (cases < 6000) {
    for (size_t i = 0; i < win.size(); i += 4) {
      const u32 w = rng();
      std::memcpy(&win[i], &w, 4);
    }
    u8* ctx = &win[kCtx - kLo];
    u8* src = &win[kSrc - kLo];
    u32 n_tris = cases < 60 ? u32(cases) : 1 + rng() % (cases % 9 == 0 ? 5461 : 400);
    const u32 kind = cases < 60 ? 0 : rng() % 16;
    u32 n_idx = 3 * n_tris;
    u32 flavor = 2 + rng() % 2;
    if (kind == 1) flavor = rng() % 16;               // any flavor
    if (kind == 2 && n_idx) n_idx += 1 + rng() % 2;   // not a multiple of 3: declined
    ctx[6] = u8((flavor << 4) | (rng() & 15));
    ctx[0x190] = u8(n_idx >> 8), ctx[0x191] = u8(n_idx);
    const u32 tbl = kind == 15 ? rng() % 16 : 3;  // the scratch table (3 in every real call)
    ctx[0] = u8((ctx[0] & 0xf0) | tbl);
    for (u32 k = 0; k < 16; ++k) put_be32(ctx + 0x10 + 4 * k, 0x2e000 + 0x80 * k);  // aligned, out of the way
    put_be32(ctx + 0x10 + 4 * tbl, kScratch);
    const u32 n2 = (2 * n_tris + 7) >> 3;
    std::vector<u8> s2(n2 + 1);
    const u32 p3 = kind == 3 ? 100 : kind == 4 ? 0 : rng() % 101;  // percent of code 3
    u32 code3 = 0;
    for (u32 tr = 0; tr < n_tris; ++tr) {
      const u32 c = (tr == 0 || u32(rng() % 100) < p3) ? 3 : rng() % 3;
      code3 += c == 3;
      s2[tr >> 2] |= u8(c << (6 - 2 * (tr & 3)));
    }
    if (n_tris & 3) s2[n_tris >> 2] |= u8(rng() & ((1u << (8 - 2 * (n_tris & 3))) - 1));  // junk in the last byte
    const u32 need = n_tris + 2 * code3;
    u32 n1 = (need + 7) / 8 + (kind == 5 ? rng() % 4 : 0);  // longer: declined
    if (n1 > 2048) n1 = 2048;
    const u32 dens = kind == 6 ? 0 : kind == 7 ? 100 : rng() % 101;  // percent of ones
    std::vector<u8> s1(n1);
    u32 ones = 0;
    for (u32 b = 0; b < n1; ++b) {
      if (rng() % 8 == 0) continue;  // whole zero bytes
      for (int k = 0; k < 8; ++k)
        if (u32(rng() % 100) < dens && (8 * b + 7 - k < need || kind == 14)) s1[b] |= u8(1 << k), ++ones;  // 14: bits past the end
    }
    u32 n_deltas = ones + (kind == 8 ? rng() % 9 : 0);
    if (kind == 9 && ones) n_deltas = ones - 1;  // one delta short: declined
    const u32 bits = n_deltas == 0 ? 0 : kind == 11 ? 12 : 1 + rng() % 12;
    const u16 base = u16(kind == 12 ? 0 : rng());
    src[0] = u8(n_deltas >> 8), src[1] = u8(n_deltas);
    src[2] = u8(base >> 8), src[3] = u8(base);
    src[4] = u8(n1 >> 8), src[5] = u8(n1);
    src[6] = u8(bits);
    src[7] = kind == 13 ? u8(1 + rng() % 255) : 0;  // 13: a nonzero header byte 7, declined
    std::memcpy(src + 8, s1.data(), n1);
    std::memcpy(src + 8 + n1, s2.data(), n2);  // the deltas follow (random bytes already there)
    if (kSrc + 8 + n1 + n2 + (n_deltas * bits + 7) / 8 + 64 > kScratch || kSrc + 2 * n_idx + 32 > kScratch) {
      ++cases;
      continue;
    }
    for (Thread* t : {g.ref.get(), g.nat.get()}) {
      std::memcpy(t->ls + kLo, win.data(), win.size());
      std::mt19937 r2(u32(cases) * 7919u + 3);
      for (int i = 2; i < 128; ++i)
        for (int k = 0; k < 4; ++k) t->gpr[i].u32x[k] = r2();
      put_be32(t->ls + kSentinel, 0x32000000);  // br .
      t->gpr[3] = ops::scalar(kCtx);
      t->gpr[4] = ops::scalar(kSrc);
      t->gpr[0] = ops::scalar(kSentinel);
      t->gpr[1] = ops::scalar(0x3fe00);
      t->pc = slot + kIdxOff;
    }
    std::memcpy(g.nat->ls, g.ref->ls, kLsSize);  // the bytes left apart on purpose by the last case
    std::vector<u8> before(g.ref->ls, g.ref->ls + kLsSize);
    if (!call(*g.nat)) {
      ++declined;
      if (g.nat->pc != slot + kIdxOff || std::memcmp(g.nat->ls, before.data(), kLsSize)) {
        std::printf("idx: a declined call changed something (tris %u kind %u)\n", n_tris, kind);
        return 1;
      }
      if (n_tris >= 4 && kind != 2 && kind != 5 && kind != 8 && kind != 9 && kind != 13 && kind != 14 && bad++ < 6) std::printf("idx: declined unexpectedly (tris %u kind %u flavor %u)\n", n_tris, kind, flavor);
      ++cases;
      continue;
    }
    if (g.nat->pc != kSentinel) {
      std::printf("idx: the native version did not return\n");
      return 1;
    }
    if (!idx_run_spu(*g.ref, slot)) {
      std::printf("idx: the SPU code did not return (tris %u kind %u)\n", n_tris, kind);
      return 1;
    }
    char what[80];
    std::snprintf(what, sizeof what, "idx case %llu (tris %u kind %u flavor %u bits %u)", (unsigned long long)cases, n_tris, kind, flavor, bits);
    idx_equal(*g.ref, *g.nat, before.data(), kCtx, kSrc, 0x3fe00, what, bad);
    idx_total += n_idx;
    ++cases;
  }
  std::printf("DecompressIndexes, slot %05x: %llu calls (%llu declined), %llu indexes, %llu differ\n", slot, (unsigned long long)cases,
              (unsigned long long)declined, (unsigned long long)idx_total, (unsigned long long)bad);
  return bad ? 1 : 0;
}
}  // namespace

int selftest(const std::string& eboot, u64 job_offset) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);  // the lines before a fatal stop must not be lost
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
  const char* only = std::getenv("ACVD_SELFTEST_ONLY");  // "cull" or "skin": just that test
  const u32 seed_add = std::getenv("ACVD_SELFTEST_SEED") ? u32(std::atoi(std::getenv("ACVD_SELFTEST_SEED"))) : 0;
  if (!only)
  {  // the vector slow path against ops::xf_slow
    std::mt19937 rng(777);
    u64 bad = 0, n = 0;
    auto pick = [&]() {
      const u32 k = rng() % 4;
      return k == 0 ? edge_float(rng) : k == 1 ? (rng() | 0x7f800000u) : k == 2 ? rng() : (rng() & 0x80ffffffu) | ((rng() % 256) << 23);
    };
    for (int i = 0; i < 2000000; ++i) {
      ppu::v128 va, vb, vc;
      for (int k = 0; k < 4; ++k) va.u32x[k] = pick(), vb.u32x[k] = pick(), vc.u32x[k] = pick();
      for (int op : {2, 3, 5}) {
        const __m128 plain = op == 2 ? _mm_mul_ps(va.vf, vb.vf) : op == 3 ? _mm_fmadd_ps(va.vf, vb.vf, vc.vf) : _mm_fnmadd_ps(va.vf, vb.vf, vc.vf);
        ppu::v128 want, got;
        want.vf = ops::xf_fix(op, va.vf, vb.vf, op == 2 ? vb.vf : vc.vf, plain);
        got.vf = xf(op, va.vf, vb.vf, op == 2 ? vb.vf : vc.vf, plain);
        ++n;
        if (std::memcmp(&want, &got, 16) && bad++ < 5)
          for (int k = 0; k < 4; ++k)
            if (want.u32x[k] != got.u32x[k])
              std::printf("xf op %d: %08x %08x %08x: slow %08x, vector %08x\n", op, va.u32x[k], vb.u32x[k], vc.u32x[k], want.u32x[k], got.u32x[k]);
      }
    }
    std::printf("extended range arithmetic: %llu operations, %llu differ\n", (unsigned long long)n, (unsigned long long)bad);
    rc |= bad ? 1 : 0;
  }
  for (u32 slot : {kSlotA, kSlotB}) {
    Rig g;
    for (Thread* t : {g.ref.get(), g.nat.get()}) std::memcpy(t->ls + slot, job.data(), std::min<size_t>(job.size(), kLsSize - slot));
    std::mt19937 rng(12345 + slot + 1000003u * seed_add);
    if (code_hash(g.ref->ls + slot + kNormalizeOff, kNormalizeLen) != kNormalizeHash) {
      std::printf("the job image at 0x%llx is not the expected one\n", (unsigned long long)job_offset);
      return 2;
    }
    if (only && std::string(only) == "idx") {
      if (!std::getenv("ACVD_SELFTEST_REAL_ONLY")) rc |= test_idx(g, slot, rng);
      rc |= test_idx_real(g, slot);
      continue;
    }
    if (only && std::string(only) == "skin") {
      rc |= test_skin(g, slot, rng);
      continue;
    }
    if (!only) {
      rc |= test_normalize(g, slot, rng);
      rc |= test_transform(g, slot, rng);
      rc |= test_decomp(g, slot, rng);
      rc |= test_skin(g, slot, rng);
    }
    rc |= test_cull(g, slot, rng);
    if (!only) rc |= test_fill(g, slot, rng);  // last: the other tests' random sequences stay as they were
    if (!only) rc |= test_idx(g, slot, rng);
    if (!only) rc |= test_idx_real(g, slot);
  }
  std::printf(rc ? "FAILED\n" : "all equal\n");
  return rc;
}

}  // namespace rt::spu::edge
