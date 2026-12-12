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
inline __m128 fnms(__m128 a, __m128 b, __m128 c) { return ops::xf_fix(5, a, b, c, _mm_fnmadd_ps(a, b, c)); }
inline __m128 frest(__m128 a) { return _mm_div_ps(_mm_set1_ps(1.0f), a); }
inline __m128i fcgt(__m128 a, __m128 b) { return _mm_cmpgt_epi32(ops::xf_key(a), ops::xf_key(b)); }
inline u32 be32(const u8* p) {
  u32 v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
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

// ---- dispatch ----
struct Fn {
  u32 off, len;
  u64 hash;
  bool (*run)(Thread&);
};
constexpr Fn kFns[] = {{kNormalizeOff, kNormalizeLen, kNormalizeHash, normalize},
                       {kTransformOff, kTransformLen, kTransformHash, transform}};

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
    rc |= test_transform(g, slot, rng);
  }
  std::printf(rc ? "FAILED\n" : "all equal\n");
  return rc;
}

}  // namespace rt::spu::edge
