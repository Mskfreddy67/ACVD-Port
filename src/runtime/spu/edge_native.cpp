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

#include <cstdio>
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
    case 2: v = _mm256_mul_pd(x, y); break;
    case 3: v = _mm256_add_pd(_mm256_mul_pd(x, y), z); break;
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
[[gnu::always_inline]] inline __m128 fnms(__m128 a, __m128 b, __m128 c) { return xf(5, a, b, c, _mm_fnmadd_ps(a, b, c)); }
[[gnu::always_inline]] inline __m128 fm4(__m128 a, __m128 b) { return fm(a, b); }
[[gnu::always_inline]] inline __m128 fma4(__m128 a, __m128 b, __m128 c) { return fma(a, b, c); }
inline __m128 frest(__m128 a) { return _mm_div_ps(_mm_set1_ps(1.0f), a); }
inline __m128i fcgt(__m128 a, __m128 b) { return _mm_cmpgt_epi32(ops::xf_key(a), ops::xf_key(b)); }
inline u32 be32(const u8* p) {
  u32 v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}
inline __m128 frsqest(__m128 a) { return _mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(_mm_andnot_ps(_mm_set1_ps(-0.0f), a))); }
inline u16 be16(const u8* p) { return u16((u16(p[0]) << 8) | p[1]); }
inline void put_be32(u8* p, u32 v) {
  v = __builtin_bswap32(v);
  std::memcpy(p, &v, 4);
}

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
  struct Diag {
    __m128 m0, m1, m2, t;
  };
  Diag d[256];
  const __m128 one_w = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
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
    d[k].m0 = _mm_blend_ps(raw0, one_w, 0x8);
    d[k].m1 = _mm_blend_ps(raw1, _mm_setzero_ps(), 0x8);
    d[k].m2 = _mm_blend_ps(raw2, _mm_setzero_ps(), 0x8);
    d[k].t = _mm_setr_ps(_mm_cvtss_f32(_mm_shuffle_ps(raw0, raw0, 0xff)), _mm_cvtss_f32(_mm_shuffle_ps(raw1, raw1, 0xff)),
                         _mm_cvtss_f32(_mm_shuffle_ps(raw2, raw2, 0xff)), 0.0f);
  }
  u8* const P = t.ls + pos;
  u8* const N = t.ls + nrm;
  u8* const T = t.ls + tan;
  // Two vertexes with AVX (a 128-bit half each, with its own bone) while no operand or result
  // has exponent 255; otherwise those two again with the SPU arithmetic.
  bool wide = true;
  {
    const __m128i e4 = _mm_set1_epi32(0x7f800000);
    __m128i any = _mm_setzero_si128();
    for (u32 k = 0; k < mcnt; ++k)
      for (__m128 v : {d[k].m0, d[k].m1, d[k].m2, d[k].t})
        any = _mm_or_si128(any, _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(v), e4), e4));
    wide = _mm_testz_si128(any, any);
  }
  const __m256i bswap8 = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 3, 2, 1, 0, 7, 6, 5, 4,
                                          11, 10, 9, 8, 15, 14, 13, 12);
  const __m256i e8 = _mm256_set1_epi32(0x7f800000);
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
    const __m256 p = ld2(P + i * 16), n = ld2(N + i * 16), g = ld2(T + i * 16);
    __m256i any = _mm256_setzero_si256();
    auto chk = [&](__m256 v) {
      any = _mm256_or_si256(any, _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(v), e8), e8));
      return v;
    };
    chk(p), chk(n), chk(g);
    const __m256 po = chk(_mm256_fmadd_ps(r2(p), m2, chk(_mm256_fmadd_ps(r1(p), m1, chk(_mm256_fmadd_ps(p, m0, mt))))));
    const __m256 no = chk(_mm256_fmadd_ps(r2(n), m2, chk(_mm256_fmadd_ps(r1(n), m1, chk(_mm256_mul_ps(n, m0))))));
    const __m256 go = chk(_mm256_fmadd_ps(r2(g), m2, chk(_mm256_fmadd_ps(r1(g), m1, chk(_mm256_mul_ps(g, m0))))));
    if (!_mm256_testz_si256(any, any)) return false;
    st2(P + i * 16, po);
    st2(N + i * 16, no);
    st2(T + i * 16, go);
    return true;
  };
  for (u32 i = 0; i < n4; ++i) {
    if (wide && (i & 1) == 0 && run2(i)) {
      ++i;
      continue;
    }
    const Diag& m = d[N[i * 16 + 3]];
    const __m128 p = load_be(P + i * 16), n = load_be(N + i * 16), g = load_be(T + i * 16);
    store_be(P + i * 16, fma(rot2(p), m.m2, fma(rot1(p), m.m1, fma(p, m.m0, m.t))));
    store_be(N + i * 16, fma(rot2(n), m.m2, fma(rot1(n), m.m1, fm(n, m.m0))));
    store_be(T + i * 16, fma(rot2(g), m.m2, fma(rot1(g), m.m1, fm(g, m.m0))));
  }
  normalize_table(T, n8);
  normalize_table(N, n8);
  {
    const u32 v = __builtin_bswap32(mats);
    std::memcpy(c + 0x58, &v, 4);
  }
  ops::store_ls(t, sp + 0x10, t.gpr[0]);  // the link register, in the caller's frame
  note_ls_write(t, mats, mcnt * 48);
  note_ls_write(t, pos, n4 * 16);
  note_ls_write(t, nrm, n8 * 16);
  note_ls_write(t, tan, n8 * 16);
  note_ls_write(t, eg + 0x50, 16);
  return true;
}

// ---- edgeGeomDecompressVertexes(EdgeGeomSpuContext* ctx, void* src) ----
// The 0xFE compressed vertex format: 16-bit fixed-point XYZ positions (scale/offset FMA),
// packed N-bit bone indices and quantized skin weights. Other formats and out-of-range inputs
// stay with the SPU code.
constexpr u32 kDecompLen = 0xc88;  // through its return (bi $0 at +0x800c)
constexpr u64 kDecompHash = 0x185e9aee80098faaull;

inline bool tbl_range(u32 ptr, u32 bytes) {
  return ((ptr & 15) == 0 && ptr < kLsSize && bytes <= kLsSize - ptr);
}

bool decomp(Thread& t) {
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
                       {kSkinOff, kSkinLen, kSkinHash, skin}};

// Per SPU thread: whether the code at a hooked address was the expected one, as of code_gen.
struct Checked {
  u32 pc = 0;
  u64 gen = 0;
  bool ok = false;
};
thread_local Checked t_checked[12];  // the hooked functions and their callees, both slots

bool enabled() {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_EDGE_NATIVE");
    return !e || std::strcmp(e, "0") != 0;
  }();
  return on;
}

bool code_ok(Thread& t, u32 pc, u32 len, u64 hash) {
  Checked* slot = nullptr;
  for (Checked& c : t_checked)
    if (c.pc == pc) slot = &c;
  if (slot && slot->gen == t.code_gen) return slot->ok;
  if (!slot) {
    slot = &t_checked[0];
    for (Checked& c : t_checked)
      if (c.pc == 0) slot = &c;
  }
  const bool ok = pc + len <= kLsSize && code_hash(t.ls + pc, len) == hash;
  // Mark the function's lines as code, so a job image loaded over it bumps code_gen.
  if (ok)
    for (u32 l = pc >> 7; l <= (pc + len - 1) >> 7; ++l) t.code_lines[l >> 6] |= 1ull << (l & 63);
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
bool ls_equal(Thread& a, Thread& b, u32 skip_a, u32 skip_n, u32 skip_b, u32 skip_m, const char* what) {
  for (u32 x = 0; x < kLsSize; x += 16) {
    for (u32 k = 0; k < 16; ++k) {
      const u32 p = x + k;
      if ((p >= skip_a && p - skip_a < skip_n) || (p >= skip_b && p - skip_b < skip_m)) continue;
      if (a.ls[p] != b.ls[p]) {
        const u32 w = p & ~3u;
        std::printf("%s: LS %05x: SPU %08x, native %08x\n", what, w, be32(a.ls + w), be32(b.ls + w));
        return false;
      }
    }
  }
  return true;
}

u32 g_scratch_max = 0;  // the most bytes of the scratch table the SPU code changed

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
  if (!call(nat)) {
    std::memcpy(nat.ls, ref.ls, kLsSize);
    return -1;
  }
  if (nat.pc != ret) {
    std::printf("%s: the native version returned to %05x\n", what, nat.pc);
    return 1;
  }
  const bool eq = ls_equal(ref, nat, sp - 0x2000, 0x2000, extra, 0x10000, what);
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
  std::printf("skin, slot %05x: %llu calls (%zu snapshots), %llu vertexes, %llu left to the SPU code, %llu differ; scratch used: %u bytes\n", slot,
              (unsigned long long)cases, snaps.size(), (unsigned long long)verts, (unsigned long long)declined,
              (unsigned long long)bad, g_scratch_max);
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
  for (int it = 0; it < 240 && bad <= 5; ++it) {
    const u32 count = it % 23 == 0 ? 1 + u32(it / 23 % 16) : 1 + rng() % 64;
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
    std::mt19937 rng(12345 + slot);
    if (code_hash(g.ref->ls + slot + kNormalizeOff, kNormalizeLen) != kNormalizeHash) {
      std::printf("the job image at 0x%llx is not the expected one\n", (unsigned long long)job_offset);
      return 2;
    }
    rc |= test_normalize(g, slot, rng);
    rc |= test_transform(g, slot, rng);
    rc |= test_decomp(g, slot, rng);
    rc |= test_skin(g, slot, rng);
  }
  std::printf(rc ? "FAILED\n" : "all equal\n");
  return rc;
}

}  // namespace rt::spu::edge
