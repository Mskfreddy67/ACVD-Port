// Native iteration of the HighGraphics render ring consumer on SPURS kernel 0.
//
// Kernel 0 of DLSpursManager consumes the PPU -> SPU render ring (notes/findings.md, "the kernel
// 0 ring loop is the ring consumer"): LS 0x16980 holds the consumer (word 0: the EA of the next
// 16-byte command), LS 0x16a00 a copy of the producer line (word 0: the producer, word 3: the
// line's EA). One iteration of the loop at 0x5420:
//   GETLLAR the producer line into 0x16a00; consumer == producer -> wait (0x60a8);
//   PUTLLC the unchanged line (result unused); GET the 128-byte block holding the command into
//   0x16b00; command -> 0x16af0; consumer += 16; wait for the last PUT (tag 9); PUT the consumer
//   (16 bytes, tag 9); jump through the table at 0x554c by the command byte (1..43, else 0x55f8).
// It runs ~237k times a second in the arena, and kernel 0 is the busiest thread of the frame
// (its four kernels at 90-99%, perf log): GETLLAR (~250 cycles) and PUTLLC (~520, waking the
// threads that wait on line writes) are most of an iteration's channel cost.
//
// Here an iteration runs natively when the copy at 0x16a00 already shows a pending command
// (consumer != producer as of the last GETLLAR): the producer only moves forward, and the consumer
// cannot pass the producer it last saw without becoming equal to it (it moves by one command, or
// jumps where a command written before that producer says), so the command is there, and the SPU
// code would take the same branch. That GETLLAR is skipped, and so is the PUTLLC of the unchanged
// line (it writes nothing and its status is not read; no reservation is held, as after the SPU
// code's PUTLLC). Everything else is done as the SPU code does it, through the same channels, in
// the same order, and the registers end as the SPU code leaves them. Only the copy at 0x16a00 is
// older than the SPU code's would be; nothing but this loop reads it.
//
// The idea comes from OveredV, the Armored Core V port on the same engine
// (shameless-vibecoder/OveredV, port/acv_spu_hooks.c, acv_hook_ring_fetch, MIT license). The code
// here is this port's own, from Verdict Day's kernel 0 code (LS snapshots in local/diag).
//
// ACVD_RING_NATIVE=0 turns it off. ACVD_RING_CHECK=1 runs every native iteration after the SPU
// code from the same state and compares registers and local store (slow; logs differences).
#include "runtime/spu/ring_native.h"

#include <cstdlib>
#include <cstring>
#include <memory>

#include "runtime/ab_switch.h"
#include "runtime/log.h"

namespace rt::spu {
bool run_to(Thread& t, u32 stop_pc, u64 max_blocks);  // spu_interp.cpp
}  // namespace rt::spu

namespace rt::spu::ring {
namespace {

using ppu::v128;

constexpr u32 kLoopEnd = 0x554c, kReturnEnd = 0x5700;
constexpr u64 kLoopHash = 0xdda5a22bbb49aaa7ull, kReturnHash = 0xe6261d293e34b112ull;
constexpr u32 kConsumer = 0x16980, kLine = 0x16a00, kCommand = 0x16af0, kFlag = 0x16b80;

int env_int(const char* name, int def) {
  const char* e = std::getenv(name);
  return e && *e ? std::atoi(e) : def;
}
bool enabled() {
  static const bool on = env_int("ACVD_RING_NATIVE", 1) != 0;
  return on && rt::ab::other_on();
}
bool checking() {
  static const bool on = env_int("ACVD_RING_CHECK", 0) != 0;
  return on;
}

// The same hash as edge_native.cpp's and fmod_native.cpp's.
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
  bool ok = code_hash(t.ls + kLoopPc, kLoopEnd - kLoopPc) == kLoopHash &&
            code_hash(t.ls + kReturnPc, kReturnEnd - kReturnPc) == kReturnHash;
  if (ok)  // mark the lines as code, so a load over them bumps code_gen
    for (u32 lo : {kLoopPc, kReturnPc})
      for (u32 l = lo >> 7; l <= ((lo == kLoopPc ? kLoopEnd : kReturnEnd) - 1) >> 7; ++l) t.code_lines[l >> 6] |= 1ull << (l & 63);
  t_checked = {t.code_gen, ok};
  return ok;
}

// Quadwords as the SPU sees them: word k (k = 0 the preferred slot) is u32x[3 - k], byte i of
// the register is byte i of the big-endian quadword.
inline u32 w(const v128& v, int k) { return v.u32x[3 - k]; }
inline v128 words(u32 a, u32 b, u32 c, u32 d) {
  v128 v;
  v.u32x[3] = a, v.u32x[2] = b, v.u32x[1] = c, v.u32x[0] = d;
  return v;
}
inline v128 splat(u32 x) { return words(x, x, x, x); }
inline u8 byte(const v128& v, int i) { return u8(w(v, i >> 2) >> (24 - 8 * (i & 3))); }
inline v128 from_bytes(const u8* b) {
  u32 x[4];
  for (int k = 0; k < 4; ++k) x[k] = (u32(b[4 * k]) << 24) | (u32(b[4 * k + 1]) << 16) | (u32(b[4 * k + 2]) << 8) | b[4 * k + 3];
  return words(x[0], x[1], x[2], x[3]);
}
inline v128 lq(const Thread& t, u32 a) { return from_bytes(t.ls + (a & 0x3fff0)); }
inline void sq(Thread& t, u32 a, const v128& v) {
  u8* p = t.ls + (a & 0x3fff0);
  for (int i = 0; i < 16; ++i) p[i] = byte(v, i);
}
inline v128 rotqby(const v128& a, u32 n) {  // rotate left by n bytes
  u8 b[16];
  for (int i = 0; i < 16; ++i) b[i] = byte(a, (i + int(n & 15)) & 15);
  return from_bytes(b);
}
inline v128 shlqby(const v128& a, u32 n) {  // shift left by n bytes (n < 16)
  u8 b[16];
  for (int i = 0; i < 16; ++i) b[i] = i + int(n) < 16 ? byte(a, i + int(n)) : 0;
  return from_bytes(b);
}
inline v128 shufb(const v128& a, const v128& b, const v128& c) {
  u8 r[16];
  for (int i = 0; i < 16; ++i) {
    u8 s = byte(c, i);
    if ((s & 0xc0) == 0x80) r[i] = 0;
    else if ((s & 0xe0) == 0xc0) r[i] = 0xff;
    else if ((s & 0xe0) == 0xe0) r[i] = 0x80;
    else r[i] = (s & 0x10) ? byte(b, s & 15) : byte(a, s & 15);
  }
  return from_bytes(r);
}
inline v128 cwd(const v128& ra, u32 imm) {  // shuffle mask inserting a word at (ra + imm) & 0xc
  u8 m[16];
  for (int i = 0; i < 16; ++i) m[i] = u8(0x10 + i);
  const u32 at = (w(ra, 0) + imm) & 0xc;
  for (int j = 0; j < 4; ++j) m[at + j] = u8(j);
  return from_bytes(m);
}
template <class F>
inline v128 map(const v128& a, F f) {
  return words(f(w(a, 0)), f(w(a, 1)), f(w(a, 2)), f(w(a, 3)));
}
template <class F>
inline v128 map2(const v128& a, const v128& b, F f) {
  return words(f(w(a, 0), w(b, 0)), f(w(a, 1), w(b, 1)), f(w(a, 2), w(b, 2)), f(w(a, 3), w(b, 3)));
}

// Whether the copy of the producer line shows a pending command (the 0x5454 compare's outcome).
bool pending(const Thread& t) { return w(lq(t, kLine), 0) != w(lq(t, kConsumer), 0); }

// One iteration from 0x5420 with the GETLLAR and the PUTLLC left out (pending(t) holds).
void iterate(Thread& t, const u8* fresh_line = nullptr) {
  v128* r = t.gpr;
  // 0x5420..0x5450: event mask (the GETLLAR's channel writes are left out).
  r[56] = splat(0x400);
  r[55] = lq(t, kLine);
  r[52] = splat(0xd0);
  r[6] = splat(0);
  t.pc = 0x5434;
  write_channel(t, SPU_WrEventMask, 0x400);
  r[7] = r[52];
  r[54] = rotqby(r[55], 8);
  r[53] = shlqby(r[54], 4);
  if (fresh_line) std::memcpy(t.ls + kLine, fresh_line, 128);  // check(): what the SPU code's GETLLAR read
  // 0x5454..0x5464: compare (not equal).
  r[5] = lq(t, kLine);
  r[61] = lq(t, kConsumer);
  r[59] = map2(r[5], r[61], [](u32 a, u32 b) { return a == b ? ~0u : 0u; });
  // 0x5468..0x54ac: (the PUTLLC's channel writes and status read are left out).
  r[8] = splat(0xb4);
  r[11] = rotqby(r[5], 8);
  r[14] = r[87];
  r[13] = splat(0x80);
  r[3] = splat(0);
  r[82] = splat(1);
  r[78] = cwd(r[1], 0);
  r[73] = splat(2);
  r[9] = shlqby(r[11], 4);
  r[74] = splat(0x200);
  r[83] = r[85];
  r[69] = splat(0x10);
  r[68] = splat(9);
  r[67] = splat(0x20);
  // 0x54b0..0x54dc: GET the command's 128-byte block, wait for tag 0.
  t.pc = 0x54b0;
  write_channel(t, MFC_LSA, w(r[14], 0));
  r[2] = splat(0x40);
  r[6] = lq(t, kConsumer);
  r[10] = map(r[6], [](u32 x) { return x & ~127u; });
  r[81] = map(r[6], [](u32 x) { return x & 127u; });
  t.pc = 0x54c4;
  write_channel(t, MFC_EAL, w(r[10], 0));
  write_channel(t, MFC_Size, w(r[13], 0));
  write_channel(t, MFC_TagID, w(r[3], 0));
  write_channel(t, MFC_Cmd, w(r[2], 0));
  write_channel(t, MFC_WrTagMask, w(r[82], 0));
  write_channel(t, MFC_WrTagUpdate, w(r[73], 0));
  t.pc = 0x54dc;
  r[2] = words(read_channel(t, MFC_RdTagStat), 0, 0, 0);
  // 0x54e0..0x54f4: the command, consumer += 16.
  r[77] = lq(t, kConsumer);
  r[79] = lq(t, w(r[81], 0) + w(r[87], 0));
  r[76] = map(r[77], [](u32 x) { return x + 16; });
  sq(t, kCommand, r[79]);
  r[75] = shufb(r[76], r[77], r[78]);
  sq(t, kConsumer, r[75]);
  // 0x54f8..0x5500: wait for the last PUT (tag 9).
  t.pc = 0x54f8;
  write_channel(t, MFC_WrTagMask, w(r[74], 0));
  write_channel(t, MFC_WrTagUpdate, w(r[73], 0));
  t.pc = 0x5500;
  r[2] = words(read_channel(t, MFC_RdTagStat), 0, 0, 0);
  // 0x5504..0x5520: PUT the consumer (16 bytes, tag 9).
  t.pc = 0x5504;
  write_channel(t, MFC_LSA, w(r[83], 0));
  r[72] = lq(t, kConsumer);
  r[71] = rotqby(r[72], 8);
  r[70] = shlqby(r[71], 4);
  t.pc = 0x5514;
  write_channel(t, MFC_EAL, w(r[70], 0));
  write_channel(t, MFC_Size, w(r[69], 0));
  write_channel(t, MFC_TagID, w(r[68], 0));
  write_channel(t, MFC_Cmd, w(r[67], 0));
  // 0x5524..0x5548: dispatch on the command byte.
  r[5] = lq(t, kCommand);
  r[6] = map(r[5], [](u32 x) { return x & 0xffu; });
  r[66] = map(r[6], [](u32 x) { return x - 1; });
  r[65] = map(r[66], [](u32 x) { return x << 2; });
  r[62] = map(r[66], [](u32 x) { return x > 42 ? ~0u : 0u; });
  r[64] = map2(r[86], r[65], [](u32 a, u32 b) { return a + b; });
  r[63] = lq(t, w(r[86], 0) + w(r[65], 0));
  r[2] = rotqby(r[63], w(r[64], 0));
  t.pc = w(r[62], 0) ? 0x55f8 : (w(r[2], 0) & 0x3fffc);
}

// ACVD_RING_CHECK: the SPU code first, then the native iteration from the same state with the
// line copy the SPU code's GETLLAR brought; registers and local store must match.
void check(Thread& t) {
  static thread_local std::unique_ptr<u8[]> ls0, ls1;
  static thread_local u64 checks = 0, bad = 0;
  if (!ls0) ls0.reset(new u8[kLsSize]), ls1.reset(new u8[kLsSize]);
  alignas(16) v128 g0[128], g1[128];
  std::memcpy(g0, t.gpr, sizeof g0);
  std::memcpy(ls0.get(), t.ls, kLsSize);
  const u32 pc0 = t.pc;
  run_to(t, ~0u, 1);  // one chunk: the loop to its indirect jump
  const u32 pc_spu = t.pc;
  std::memcpy(g1, t.gpr, sizeof g1);
  std::memcpy(ls1.get(), t.ls, kLsSize);
  std::memcpy(t.gpr, g0, sizeof g0);
  std::memcpy(t.ls, ls0.get(), kLsSize);
  t.pc = pc0;
  const u32 slot = w(lq(t, kConsumer), 0) & 127;
  if (pending(t)) iterate(t, ls1.get() + kLine);
  else t.pc = ~0u;  // the producer was not ahead after all: cannot happen
  // The rest of the fetched block: commands the PPU may have written between the two GETs.
  for (u32 a = 0x16b00; a < 0x16b80; a += 16)
    if (a != 0x16b00 + (slot & ~15u)) std::memcpy(t.ls + a, ls1.get() + a, 16);
  ++checks;
  int diffs = 0;
  std::string what;
  if (t.pc != pc_spu) ++diffs, what += " pc";
  for (int i = 0; i < 128; ++i)
    if (std::memcmp(&t.gpr[i], &g1[i], 16)) ++diffs, what += " r" + std::to_string(i);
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
    if (bad <= 20) LOG_W("ring", "%s: native ring iteration differs (pc %05x vs %05x):%s", t.name.c_str(), t.pc, pc_spu, what.c_str());
    // Continue from the SPU code's state.
    std::memcpy(t.gpr, g1, sizeof g1);
    std::memcpy(t.ls, ls1.get(), kLsSize);
    t.pc = pc_spu;
  }
  if ((checks & 0xffff) == 0) LOG_I("ring", "%s: %llu native ring iterations checked, %llu differ", t.name.c_str(), (unsigned long long)checks, (unsigned long long)bad);
}

}  // namespace

bool call(Thread& t) {
  if (!enabled() || !code_ok(t)) return false;
  static thread_local bool logged = false;
  if (!logged) {
    logged = true;
    LOG_I("ring", "%s: native render ring iteration in use (ACVD_RING_NATIVE=0 turns it off)%s", t.name.c_str(),
          checking() ? "; checking every iteration against the SPU code" : "");
  }
  if (t.pc == kReturnPc) {  // lqr r46,0x16b80; brz r46,0x5420
    t.gpr[46] = lq(t, kFlag);
    t.pc = w(t.gpr[46], 0) ? kReturnEnd : kLoopPc;
    if (t.pc != kLoopPc) return true;
  }
  if (!pending(t)) return false;  // the SPU code at 0x5420 reads the line (and may wait)
  if (checking()) check(t);
  else iterate(t);
  return true;
}

}  // namespace rt::spu::ring
