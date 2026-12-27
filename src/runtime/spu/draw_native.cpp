// Native body of kernel 0's draw command (render ring command 35, the function at 0xbcd0).
//
// Kernel 0 of DLSpursManager handles one ring command 35 per draw call (~20k a second in the
// arena). The function at 0xbcd0 (called from 0x5f5c with $3 = 0x16950, the RSX command buffer's
// context: word 2 the write pointer; $4 = 0x16a80, the command's context: word 0 the address of
// the 16-byte command, word 16 the vertex state, word 20 the state shadow) first calls 0x6178
// (room in the command buffer; it may wait), then writes the draw's RSX methods:
//   - for each of the 16 vertex attributes, in pairs: if the attribute is enabled (bit i of the
//     upper half of word +0x484 of the vertex state) and its descriptor (8 bytes at +0x27d0 + 8i)
//     names a stream, the format (0x1740 + 4i) and offset (0x1680 + 4i) when they differ from the
//     shadow (16 bytes at state shadow +0x1ba0 + 16i), else the "disabled" pair (format 2,
//     offset 0) once; the shadow is updated;
//   - 0x1714 = 0, SET_INDEX_ARRAY (0x181c: offset, type | location), BEGIN_END (0x1808 = the
//     primitive), DRAW_INDEX_ARRAY (0x1824) in runs of up to 256 indices (a first run up to the
//     next 128-byte boundary of the index data when the count allows), BEGIN_END = 0.
// It costs ~6 us a call in the recompiled code (~18-21% of kernel 0's time in the heavy combat
// windows, run 20261226-220357), mostly the per-word stores of the command buffer.
//
// Here the body (0xbd00..0xc378, after the call to 0x6178) runs natively: the same loads and stores
// of the local store in the same order, the write pointer read back after each store as the SPU
// code does, and the function's return (the saved $0, $1, $80, $81 restored, t.pc = return
// address). The scratch registers $2..$79 are left as they were: the function is compiled code
// (the SPU ABI's volatile registers), and its only caller (0x5f60, then 0x56e8) sets $3, $4 and
// $5 before it reads them. The code (0xbcd0..0xc630) is checked by its hash and the five
// constant quadwords it loads (0x162e0, 0x16460, 0x16320, 0x16480, 0x16470) on every call.
//
// ACVD_DRAW_NATIVE=0 turns it off (ACVD_AB_SCOPE=drawcmd toggles it). ACVD_DRAW_CHECK=1 runs the
// SPU code first, then the native body from the same state, and compares the local store, $0,
// $1, $80..$127 and the pc (slow; logs differences and continues from the SPU code's state).
#include "runtime/spu/draw_native.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "runtime/ab_switch.h"
#include "runtime/log.h"

namespace rt::spu {
bool run_to(Thread& t, u32 stop_pc, u64 max_blocks);  // spu_interp.cpp
}  // namespace rt::spu

namespace rt::spu::draw {
namespace {

using ppu::v128;

constexpr u32 kFnPc = 0xbcd0, kFnEnd = 0xc630;
constexpr u64 kFnHash = 0xf3699371a1f3cc69ull;

int env_int(const char* name, int def) {
  const char* e = std::getenv(name);
  return e && *e ? std::atoi(e) : def;
}
bool enabled() {
  static const bool on = env_int("ACVD_DRAW_NATIVE", 1) != 0;
  return on && rt::ab::drawcmd_on();
}
bool checking() {
  static const bool on = env_int("ACVD_DRAW_CHECK", 0) != 0;
  return on;
}

// The same hash as ring_native.cpp's.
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

struct Checked {
  u64 gen = ~0ull;
  bool ok = false;
};
thread_local Checked t_checked;

bool code_ok(Thread& t) {
  if (t_checked.gen == t.code_gen) return t_checked.ok;
  bool ok = code_hash(t.ls + kFnPc, kFnEnd - kFnPc) == kFnHash;
  if (ok)  // mark the lines as code, so a store over them bumps code_gen
    for (u32 l = kFnPc >> 7; l <= (kFnEnd - 1) >> 7; ++l) t.code_lines[l >> 6] |= 1ull << (l & 63);
  t_checked = {t.code_gen, ok};
  return ok;
}

// The constants the body loads with lqr (big-endian bytes), whose effect the code below has
// folded in: word masks and shuffle patterns.
struct Const {
  u32 addr;
  u8 bytes[16];
};
constexpr Const kConsts[] = {
    {0x162e0, {0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0}},
    {0x16460, {0x80, 0x80, 0x04, 0x05, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80}},
    {0x16320, {0, 0, 0xff, 0, 0, 0, 0, 0, 0, 0, 0xff, 0, 0, 0, 0, 0}},
    {0x16480, {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x02, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80}},
    {0x16470, {0x80, 0x10, 0x11, 0x02, 0x04, 0x05, 0x06, 0x07, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80}},
};
bool consts_ok(const Thread& t) {
  for (const Const& c : kConsts)
    if (std::memcmp(t.ls + c.addr, c.bytes, 16)) return false;
  return true;
}

inline u32 bswap(u32 x) { return __builtin_bswap32(x); }

// Local store access as the SPU code does it: a word load of the quadword holding `a` at the slot
// (a & 0xc); a word store likewise (the SPU code's lqd / cwd / shufb / stqd), which marks the
// line written when it holds code (spu_ops.h store_ls).
struct Ls {
  Thread& t;
  u8* ls;
  explicit Ls(Thread& th) : t(th), ls(th.ls) {}
  u32 rd(u32 a) const {
    u32 v;
    std::memcpy(&v, ls + (a & 0x3fffc), 4);
    return bswap(v);
  }
  void wrote(u32 a) {
    a &= 0x3fff0;
    if ((t.code_lines[a >> 13] >> ((a >> 7) & 63)) & 1) {
      t.line_seq[a >> 7] = ++t.write_seq;
      ++t.code_gen;
    }
  }
  void wr(u32 a, u32 v) {
    v = bswap(v);
    std::memcpy(ls + (a & 0x3fffc), &v, 4);
    wrote(a);
  }
  void wr_quad(u32 a, const u8* b) {
    std::memcpy(ls + (a & 0x3fff0), b, 16);
    wrote(a);
  }
};

// The body, 0xbd00..0xc378, then the return. r1 is the stack pointer after the prologue.
void body(Thread& t) {
  Ls m(t);
  const u32 C = t.gpr[81].u32x[3], P = t.gpr[80].u32x[3], C8 = C + 8;
  const u32 cmd = m.rd(P);
  const u32 b6 = m.rd(P + 64), b5 = m.rd(P + 80);
  const u32 qa = cmd & 0x3fff0;  // lqd $4, 0($12): the 16-byte command
  const u32 A1 = m.rd(qa + 4), A2 = m.rd(qa + 8), A3 = m.rd(qa + 12);
  const u32 vq = (b6 + 1152) & 0x3fff0;
  const u32 enabled_mask = m.rd(vq + 4) >> 16;
  const u32 sq_ = (b6 + 1136) & 0x3fff0;  // $40
  const u32 S0 = m.rd(sq_), S1 = m.rd(sq_ + 4);
  const u32 first_vertex = A1 >> 8;

  // Two words at the write pointer: wp = [C+8]; [wp] = h; [[C+8] + 4] = v; [C+8] += 8.
  auto emit2 = [&](u32 h, u32 v) {
    m.wr(m.rd(C8), h);
    m.wr(m.rd(C8) + 4, v);
    m.wr(C8, m.rd(C8) + 8);
  };
  // The "disabled" pair for attribute j: 16 bytes stored at the (unaligned) write pointer as two
  // quadwords, merged with what was there, after the write pointer moved by 16.
  auto emit_disable = [&](u32 j) {
    const u32 wp = m.rd(C8);
    const u32 k = wp & 15, a0 = wp & 0x3fff0, a1 = (wp + 16) & 0x3fff0;
    u8 d[16], q0[16], q1[16];
    const u32 words[4] = {bswap(0x40000u | (0x1740 + 4 * j)), bswap(2u), bswap(0x40000u | (0x1680 + 4 * j)), 0};
    std::memcpy(d, words, 16);
    std::memcpy(q0, m.ls + a0, 16);
    std::memcpy(q1, m.ls + a1, 16);
    m.wr(C8, wp + 16);
    for (u32 i = 0; i < k; ++i) q1[i] = d[16 - k + i];
    m.wr_quad(a1, q1);
    for (u32 i = k; i < 16; ++i) q0[i] = d[i - k];
    m.wr_quad(a0, q0);
  };

  for (u32 i = 0; i < 16; i += 2) {
    const u32 dq = (b6 + 0x27d0 + 8 * i) & 0x3fff0;
    const u32 shq = (b5 + 0x1ba0 + 16 * i) & 0x3fff0;
    const u32 D[4] = {m.rd(dq), m.rd(dq + 4), m.rd(dq + 8), m.rd(dq + 12)};
    u8 sh0[16], sh1[16];  // the shadows as loaded ($17, $21)
    std::memcpy(sh0, m.ls + shq, 16);
    std::memcpy(sh1, m.ls + ((shq + 16) & 0x3fff0), 16);
    // The stream entries named by the descriptors (16 bytes at vertex state + 880 + 16 * byte).
    u32 E[2][2];
    for (int h = 0; h < 2; ++h) {
      const u32 eq = (b6 + ((D[2 * h] & 0xff00) >> 4) + 880) & 0x3fff0;
      E[h][0] = m.rd(eq), E[h][1] = m.rd(eq + 4);
    }
    u32 out[2][4] = {};  // the new shadows ($17, $2)
    for (int h = 0; h < 2; ++h) {
      const u32 j = i + h, d0 = D[2 * h], d1 = D[2 * h + 1];
      const u8* old = h ? sh1 : sh0;
      auto old_w = [&](int k) { return (u32(old[4 * k]) << 24) | (u32(old[4 * k + 1]) << 16) | (u32(old[4 * k + 2]) << 8) | old[4 * k + 3]; };
      if ((enabled_mask >> j & 1) && (d0 >> 24) != 0) {
        const u32 e0 = E[h][0], stride = (e0 >> 8) & 0xff;
        const u32 fmt = (((d0 >> 24) & 0xff) << 16) | (((d0 >> 16) & 0xff) << 8) | stride;
        const u32 off = E[h][1] + first_vertex * stride + d1;
        const bool fmt_diff = old_w(0) != fmt, off_diff = old_w(1) != off;
        if (fmt_diff) emit2(0x40000u | (0x1740 + 4 * j), (stride << 8) | (((d0 >> 16) & 0xff) << 4) | ((d0 >> 24) & 0xff));
        if (off_diff) emit2(0x40000u | (0x1680 + 4 * j), off | ((e0 & 1) << 31));
        out[h][0] = fmt, out[h][1] = off;
      } else if (old_w(0) != 0) {
        emit_disable(j);
      }
    }
    u8 q[16];
    for (int h = 0; h < 2; ++h) {
      for (int k = 0; k < 4; ++k) {
        const u32 v = bswap(out[h][k]);
        std::memcpy(q + 4 * k, &v, 4);
      }
      m.wr_quad(shq + 16 * h, q);
    }
  }

  // 0xbf70..0xc11c: 0x1714 = 0, SET_INDEX_ARRAY, BEGIN_END.
  const u32 x = (S1 >> 24) & 15, y = (S1 >> 16) & 15;
  const u32 shift = t.ls[0x16290 + x] & 15;
  const u32 index_offset = ((shift < 32 ? A2 << shift : 0) + S0) & 0x1fffffff;
  const u32 pad = ((index_offset + 127) & ~127u) - index_offset;
  u32 first = x != 0 ? pad >> 1 : pad >> 2;
  u32 w3;
  {
    const u32 wp = m.rd(C8);
    m.wr(wp, 0x40000u | 0x1714);
    m.wr(m.rd(C8) + 4, 0);
    const u32 w1 = m.rd(C8);
    m.wr(C8, w1 + 8);
    m.wr(w1 + 8, 0x80000u | 0x181c);
    m.wr(m.rd(C8) + 4, index_offset);
    m.wr(m.rd(C8) + 8, (x << 4) | y);
    const u32 w2 = m.rd(C8);
    m.wr(C8, w2 + 12);
    m.wr(w2 + 12, 0x40000u | 0x1808);
    m.wr(m.rd(C8) + 4, A1 & 0xff);
    w3 = m.rd(C8);
    m.wr(C8, w3 + 8);
  }
  u32 wp = w3 + 8;  // $14
  u32 remaining = A3;
  if (first != 0 && A3 > first) {  // 0xc120: the run up to the index data's 128-byte boundary
    m.wr(wp, 0x40000u | 0x1824);
    m.wr(m.rd(C8) + 4, (first - 1) << 24);
    wp = m.rd(C8) + 8;
    m.wr(C8, wp);
    remaining = A3 - first;
  } else {
    first = 0;
  }
  // Each DRAW_INDEX_ARRAY word: the stored one is [$14]; then $14 = [C+8] + 4, stored to [C+8].
  auto next = [&] {
    wp = m.rd(C8) + 4;
    m.wr(C8, wp);
  };
  while (remaining > 0x7ff00) {  // 0xc180: 2047 runs of 256 per method header
    m.wr(wp, 0x5ffc1824u);
    remaining += 0xfff80100u;
    next();
    u32 f = first;
    for (int n = 0; n < 0x7ff; ++n) {
      m.wr(wp, f | 0xff000000u);
      f += 256;
      next();
    }
    first += 0x7ff00;
  }
  m.wr(wp, 0x40001824u | (((remaining + 255) >> 8) << 18));  // 0xc230
  next();
  while (remaining > 256) {
    m.wr(wp, first | 0xff000000u);
    remaining -= 256;
    first += 256;
    next();
  }
  if (remaining != 0) {
    m.wr(wp, first | ((remaining - 1) << 24));
    next();
  }
  m.wr(wp, 0x40000u | 0x1808);  // 0xc310: BEGIN_END = 0
  m.wr(m.rd(C8) + 4, 0);
  m.wr(C8, m.rd(C8) + 8);

  // 0xc368..0xc378: return.
  v128* r = t.gpr;
  const u32 sp = r[1].u32x[3];
  auto lq = [&](u32 a) {
    v128 v;
    for (int k = 0; k < 4; ++k) v.u32x[3 - k] = m.rd((a & 0x3fff0) + 4 * k);
    return v;
  };
  r[0] = lq(sp + 80);
  for (int k = 0; k < 4; ++k) r[1].u32x[k] += 64;
  const u32 sp1 = r[1].u32x[3];
  r[80] = lq(sp1 - 16);
  r[81] = lq(sp1 - 32);
  t.pc = r[0].u32x[3] & 0x3fffc;
}

// ACVD_DRAW_CHECK: the SPU code to the function's return first, then the native body from the
// same state; the local store, $0, $1, $80..$127 and the pc must match.
void check(Thread& t) {
  static thread_local std::unique_ptr<u8[]> ls0, ls1;
  static thread_local u64 checks = 0, bad = 0;
  if (!ls0) ls0.reset(new u8[kLsSize]), ls1.reset(new u8[kLsSize]);
  alignas(16) v128 g0[128], g1[128];
  std::memcpy(g0, t.gpr, sizeof g0);
  std::memcpy(ls0.get(), t.ls, kLsSize);
  const u64 gen0 = t.code_gen;
  u32 ret;
  std::memcpy(&ret, t.ls + ((t.gpr[1].u32x[3] + 80) & 0x3fff0), 4);
  ret = bswap(ret) & 0x3fffc;
  const bool ran = run_to(t, ret, 1u << 20);
  const u32 pc_spu = t.pc;
  std::memcpy(g1, t.gpr, sizeof g1);
  std::memcpy(ls1.get(), t.ls, kLsSize);
  std::memcpy(t.gpr, g0, sizeof g0);
  std::memcpy(t.ls, ls0.get(), kLsSize);
  t.code_gen = gen0;
  t.pc = kBodyPc;
  body(t);
  ++checks;
  int diffs = 0;
  std::string what;
  if (!ran) ++diffs, what += " (SPU code did not return)";
  if (t.pc != pc_spu) ++diffs, what += " pc";
  for (int i = 0; i < 128; ++i)
    if ((i <= 1 || i >= 80) && std::memcmp(&t.gpr[i], &g1[i], 16)) ++diffs, what += " r" + std::to_string(i);
  for (u32 a = 0; a < kLsSize; a += 16)
    if (std::memcmp(t.ls + a, ls1.get() + a, 16)) {
      ++diffs;
      char buf[24];
      std::snprintf(buf, sizeof buf, " ls%05x", a);
      what += buf;
      if (what.size() > 400) break;
    }
  if (diffs) {
    ++bad;
    if (bad <= 20) LOG_W("draw", "%s: native draw command differs (pc %05x vs %05x):%s", t.name.c_str(), t.pc, pc_spu, what.c_str());
  }
  // Continue from the SPU code's state either way (its scratch registers included).
  std::memcpy(t.gpr, g1, sizeof g1);
  std::memcpy(t.ls, ls1.get(), kLsSize);
  t.pc = pc_spu;
  if ((checks & 0x3fff) == 0) LOG_I("draw", "%s: %llu native draw commands checked, %llu differ", t.name.c_str(), (unsigned long long)checks, (unsigned long long)bad);
}

}  // namespace

bool call(Thread& t) {
  if (!enabled() || !code_ok(t) || !consts_ok(t)) return false;
  if ((t.gpr[81].u32x[3] & 3) != 0) return false;  // the write pointer's word must be aligned
  static thread_local bool logged = false;
  if (!logged) {
    logged = true;
    LOG_I("draw", "%s: native draw command body in use (ACVD_DRAW_NATIVE=0 turns it off)%s", t.name.c_str(),
          checking() ? "; checking every call against the SPU code" : "");
  }
  if (checking()) check(t);
  else body(t);
  return true;
}

}  // namespace rt::spu::draw
