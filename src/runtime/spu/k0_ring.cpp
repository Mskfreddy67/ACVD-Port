// SPURS kernel 0 ring-consumer native hooks for VD (T004).
// Ported from OveredV port/acv_spu_hooks.c (MIT); VD local-store layout is ACV's +0x180.
#include "runtime/spu/k0_ring.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <immintrin.h>
#include <thread>

#include "ppu/ppu_recomp.h"
#include "runtime/log.h"
#include "runtime/reservation.h"
#include "runtime/spu/spu.h"
#include "spu/spu_ops.h"

namespace rt::spu::k0 {

namespace {

using ppu::v128;

// ---- VD local-store layout (from build/run/ls_2000000.bin and Mskfreddy VD notes) ----
constexpr u32 kSegLs = 0x16860u;      // 15-qword state/segment struct (0x16860..0x16950)
constexpr u32 kCurLs = 0x16910u;      // DESC.cur copy, offset 11 qwords in the struct
constexpr u32 kDescLs = 0x16950u;     // {base, limit, cur, 0}
constexpr u32 kStatePtrLs = 0x16960u; // state_base pointer
constexpr u32 kDirtyPtrLs = 0x16970u; // dirty_base pointer
constexpr u32 kStateLs = 0x16980u;    // consumer state {get, ..., ..., state EA}
constexpr u32 kLineLs = 0x16a00u;     // producer line copy (GETLLAR target)
constexpr u32 kCmdLs = 0x16af0u;      // active 16-byte ring command
constexpr u32 kBufLs = 0x16b00u;      // 128-byte command block fetch buffer
constexpr u32 kDoneLs = 0x16b80u;     // non-zero exits the ring loop
constexpr u32 kLut7Ls = 0x16180u;     // command 7 dirty-bit lookup table
constexpr u32 kRingDataLo = 0x16860u;
constexpr u32 kRingDataHi = 0x16b90u; // through kDoneLs + 16
constexpr u32 kFetchPc = 0x5420u;
constexpr u32 kDispatchPc = 0x5524u;
constexpr u32 kPostPc = 0x56e8u;
constexpr u32 kPostEndPc = 0x56f8u;
constexpr u32 kFetchCode[] = {0x40820038u, 0x33a2bbb7u, 0x40806834u, 0x32800006u};
constexpr u32 kPostCode[] = {0x143fc285u, 0x42b43003u, 0x42b4a804u, 0x337c1780u};
constexpr u32 kEV_LR = 0x400u;

inline u32 be32(const u8* p) {
  u32 v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}
inline void put_be32(u8* p, u32 v) {
  p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = u8(v);
}
inline u32 w0(const v128& v) { return v.u32x[3]; }
inline u32 w1(const v128& v) { return v.u32x[2]; }
inline u32 w2(const v128& v) { return v.u32x[1]; }
inline u32 w3(const v128& v) { return v.u32x[0]; }
inline v128 splat(u32 v) { return ::spu::ops::splat32(v); }
inline v128 scalar(u32 v) { return ::spu::ops::scalar(v); }
inline v128 v_rotqby(const v128& v, u32 n) { return ::spu::ops::rotqby(v, n & 15u); }
inline v128 v_shlqby(const v128& v, u32 n) { return ::spu::ops::shlqby(v, n & 31u); }
inline v128 v_ai(const v128& v, s32 n) {
  v128 r;
  r.vi = _mm_add_epi32(v.vi, _mm_set1_epi32(n));
  return r;
}
inline v128 v_a(const v128& a, const v128& b) {
  v128 r;
  r.vi = _mm_add_epi32(a.vi, b.vi);
  return r;
}
inline v128 v_and(v128 a, u32 m) {
  a.vi = _mm_and_si128(a.vi, _mm_set1_epi32(s32(m)));
  return a;
}
inline v128 v_or(v128 a, u32 m) {
  a.vi = _mm_or_si128(a.vi, _mm_set1_epi32(s32(m)));
  return a;
}
inline v128 v_orv(const v128& a, const v128& b) {
  v128 r;
  r.vi = _mm_or_si128(a.vi, b.vi);
  return r;
}
inline v128 v_ceq(const v128& a, const v128& b) {
  v128 r;
  r.vi = _mm_cmpeq_epi32(a.vi, b.vi);
  return r;
}
inline v128 v_clgt(const v128& a, const v128& b) {
  const __m128i s = _mm_set1_epi32(INT32_MIN);
  v128 r;
  r.vi = _mm_cmpgt_epi32(_mm_xor_si128(a.vi, s), _mm_xor_si128(b.vi, s));
  return r;
}
inline v128 v_cgt(const v128& a, const v128& b) {
  v128 r;
  r.vi = _mm_cmpgt_epi32(a.vi, b.vi);
  return r;
}
inline v128 v_selb(const v128& a, const v128& b, const v128& c) {
  v128 r;
  r.vi = _mm_or_si128(_mm_andnot_si128(c.vi, a.vi), _mm_and_si128(c.vi, b.vi));
  return r;
}
inline v128 v_shufb(const v128& a, const v128& b, const v128& c) { return ::spu::ops::shufb(a, b, c); }
inline v128 v_rotmi(const v128& v, s32 n) {
  v128 r;
  r.vi = ::spu::ops::rotm32(v.vi, u32(n));
  return r;
}
inline v128 v_cwd(const v128& v, s32 off) {
  return ::spu::ops::insert_ctrl((w0(v) + u32(off)) & 0xCu, 2);
}
inline v128 get128(const u8* ls, u32 a) {
  a &= kLsSize - 16u;
  const __m128i rev = _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
  v128 v;
  v.vi = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ls + a)), rev);
  return v;
}
inline void put128(u8* ls, u32 a, const v128& v) {
  a &= kLsSize - 16u;
  const __m128i rev = _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(ls + a), _mm_shuffle_epi8(v.vi, rev));
}
inline u32 pref32(const Thread& t, int r) { return t.gpr[r].u32x[3]; }

inline void pause_() { _mm_pause(); }
inline int env_int(const char* n, int def) {
  if (const char* e = std::getenv(n)) return std::atoi(e);
  return def;
}

// ---- configuration (cached once) ----
struct Cfg {
  int ring = 0;        // 0 off, 1 native, 2 shadow
  int loop = 1;        // 0 fetch only, 1 native simple-command loop
  int get_skip = 1;
  int put_every = 16;
  int wait_spin = 16;
  int post = 0;        // 0 off, 1 native fast post, 2 shadow
  int diag = 0;        // ACVD_RING_DIAG=1: fallback/plan-fail counters (off by default)
  unsigned every = 64;
};
const Cfg& cfg() {
  static const Cfg c = [] {
    Cfg x;
    // Default on (validated VD profile: 18.9 ms vs 21.6 ms); disable with ACVD_RING_NATIVE=0
    // and ACVD_RING_POST=0 (shadow modes 2 remain available for validation).
    x.ring = env_int("ACVD_RING_NATIVE", 1);
    if (x.ring < 0 || x.ring > 2) x.ring = 0;
    x.loop = env_int("ACVD_RING_LOOP", 1) != 0;
    x.get_skip = env_int("ACVD_RING_GET_SKIP", 1);
    x.put_every = env_int("ACVD_RING_PUT_EVERY", 16);
    x.wait_spin = env_int("ACVD_RING_WAIT", 16);
    x.post = env_int("ACVD_RING_POST", 1);
    if (x.post < 0 || x.post > 2) x.post = 0;
    x.diag = env_int("ACVD_RING_DIAG", 0) != 0;
    const int ev = env_int("ACVD_RING_EVERY", 64);
    x.every = ev > 0 ? unsigned(ev) : 64u;
    return x;
  }();
  return c;
}

// ---- counters / summaries ----
std::atomic<unsigned long long> g_fetch{0}, g_fetch_fallback{0}, g_cmds{0}, g_get_skips{0}, g_state_puts{0};
std::atomic<unsigned long long> g_post{0}, g_post_checked{0}, g_post_mismatch{0};
std::atomic<unsigned long long> g_loop_checked{0}, g_loop_mismatch{0}, g_shadow_skips{0};
// Fallback diagnostics: why[] index: 0 code bytes, 1 regs, 2 mfc_eah, 3 line_ea, 4 wait_put/not ready,
// 5 llar_noop_commit. Plan-failure histogram is by command id.
std::atomic<unsigned long long> g_fb_why[8] = {};
std::atomic<unsigned long long> g_plan_fail[256] = {};
std::atomic<unsigned long long> g_loop_yield_stops{0}, g_done_stops{0};

bool code_is(const Thread& t, u32 pc, const u32* words, size_t n) {
  if (pc + n * 4 > kLsSize) return false;
  for (size_t i = 0; i < n; ++i)
    if (be32(t.ls + pc + 4 * i) != words[i]) return false;
  return true;
}

// ---- state PUT (tag 9) ----
struct StatePend {
  bool dirty = false;
  int count = 0;
  u32 eal = 0;
};
inline void state_put_now(Thread& t, u32 eal) {
  // Lifted tail: tag mask 0x200, tag-update any, RDCH ch24 (consumed -> 0x200), then PUT 16 B.
  t.tag_mask = 0x200u;
  t.tag_stat = 0x200u;
  t.tag_stat_valid = false;
  t.tag_update = 0;
  t.mfc_lsa = kStateLs;
  t.mfc_eah = 0;
  t.mfc_eal = eal;
  t.mfc_size = 16;
  t.mfc_tag = 9;
  mfc_command(t, MFC_PUT);
  g_state_puts.fetch_add(1, std::memory_order_relaxed);
}
inline void state_put_flush(Thread& t, StatePend* pend) {
  if (pend && pend->dirty) {
    state_put_now(t, pend->eal);
    pend->dirty = false;
    pend->count = 0;
  }
}

// ---- LLAR reserve/noop commit (GETLLAR + unchanged PUTLLC of the producer line) ----
bool llar_noop_commit(Thread& t, u32 line_lsa, u32 line_ea) {
  const u32 ea = line_ea & ~127u;
  if (ea < 0x10000u) return false;
  u8* mem = ppu::mem() + ea;
  alignas(64) u8 snap[128];
  {
    res::LineLock lk(ea);
    std::memcpy(snap, mem, 128);
  }
  t.res_valid = false;
  t.res_addr = ea;
  std::memcpy(t.res_data, snap, 128);
  t.atomic_stat = 0;  // PUTLLC of an unchanged line succeeds (CELL_LOCK_STAT_PUTLLC_SUCCESS)
  t.atomic_valid = false;
  std::memcpy(t.ls + (line_lsa & (kLsSize - 128u)), snap, 128);
  return true;
}

// ---- fetch block 0x5420..0x5524 ----
struct Fetched {
  v128 old_line, state, line, r77, r79, r75;
  u32 tag9_status = 0;
};

struct GetMemo {
  const Thread* t = nullptr;
  u32 ea = 0, lsa = 0, put = 0, last_get = 0;
  u8 q[128] = {};
};
thread_local GetMemo t_get_memo;

inline int loop_yield(const Thread& t) {
  return t.stop_request.load(std::memory_order_relaxed) ||
         (t.int_enabled && (__atomic_load_n(&t.event_stat, __ATOMIC_RELAXED) & t.event_mask) != 0);
}

int ring_wait_put(Thread& t, StatePend* pend, u32 line_ea, u32 get) {
  const int most = cfg().wait_spin;
  if (most <= 0) return 0;
  state_put_flush(t, pend);
  const u32* put_ptr = reinterpret_cast<const u32*>(ppu::mem() + line_ea);
  unsigned spin = 1;
  for (int i = 0; i < 64; ++i) {
    for (unsigned k = 0; k < spin; ++k) pause_();
    if (__builtin_bswap32(__atomic_load_n(put_ptr, __ATOMIC_ACQUIRE)) != get) return 1;
    if (loop_yield(t)) return 0;
    spin = spin * 2u < unsigned(most) ? spin * 2u : unsigned(most);
  }
  return 0;
}

// Takes one command from the ring into LS[kCmdLs] and advances LS[kStateLs].get += 16.
bool ring_fetch_take(Thread& t, Fetched* f, bool lazy, StatePend* pend, int* why = nullptr) {
  const Cfg& c = cfg();
  auto fail = [&](int r) {
    if (why) *why = r;
    return false;
  };
  if (!c.ring) return fail(7);
  if (pref32(t, 84) != kLineLs || pref32(t, 85) != kStateLs || pref32(t, 86) != 0x554cu ||
      pref32(t, 87) != kBufLs)
    return fail(1);
  if (t.mfc_eah != 0) return fail(2);
  const v128 old_line = get128(t.ls, kLineLs);
  const v128 state = get128(t.ls, kStateLs);
  const u32 line_ea = w3(old_line) & ~127u;
  if (line_ea < 0x10000u) return fail(3);
  const int mode = c.ring;  // 1 native; shadow handled in hook
  const bool known = (mode == 1) && (w0(old_line) != w0(state));
  if (!known) {
    const u8* mem = ppu::mem();
    if (be32(mem + line_ea) == w0(state) && !ring_wait_put(t, pend, line_ea, w0(state))) return fail(4);
    state_put_flush(t, pend);
    if (!llar_noop_commit(t, kLineLs, line_ea)) return fail(5);
    if (t.event_mask != kEV_LR) write_channel(t, SPU_WrEventMask, kEV_LR);
  } else {
    t.res_valid = false;
    t.atomic_stat = 0;
    t.atomic_valid = false;
    if (t.event_mask != kEV_LR) write_channel(t, SPU_WrEventMask, kEV_LR);
  }
  const v128 line = get128(t.ls, kLineLs);
  const u32 get = w0(state);
  const u32 blk = get & ~127u;
  const u32 lsa_raw = pref32(t, 87);
  const u32 lsa = lsa_raw & (kLsSize - 1u);

  GetMemo* m = &t_get_memo;
  int skip = 0;
  if (c.get_skip && m->t == &t && m->ea == blk && m->lsa == lsa && m->last_get >= blk &&
      get > m->last_get && get + 16u <= m->put) {
    const u32 off = get & 112u;
    skip = std::memcmp(t.ls + ((lsa + off) & (kLsSize - 1u)), m->q + off, 16) == 0;
  }
  if (!skip) {
    t.mfc_lsa = lsa_raw;
    t.mfc_eah = 0;
    t.mfc_eal = blk;
    t.mfc_size = 128;
    t.mfc_tag = 0;
    mfc_command(t, MFC_GET);
    t.tag_mask = 1u;
    t.tag_stat = 1u;
    t.tag_stat_valid = false;
    t.tag_update = 0;
    if (c.get_skip && !(lsa & 15u) && lsa + 128u <= kLsSize) {
      m->t = &t;
      m->ea = blk;
      m->lsa = lsa;
      m->put = w0(line);
      std::memcpy(m->q, t.ls + lsa, 128);
    } else {
      m->t = nullptr;
    }
  } else {
    g_get_skips.fetch_add(1, std::memory_order_relaxed);
  }
  if (!c.get_skip || skip) { /* last_get updated below */ }
  if (m->t == &t) m->last_get = get;

  const v128 r77 = get128(t.ls, kStateLs);
  const v128 r79 = get128(t.ls, (lsa_raw & (kLsSize - 1u)) + (get & 127u));
  v128 r75 = r77;
  r75.u32x[3] = w0(r77) + 16u;
  put128(t.ls, kCmdLs, r79);
  put128(t.ls, kStateLs, r75);
  if (pend) {
    pend->dirty = true;
    pend->eal = w3(r75);
    f->tag9_status = 512u;
  } else {
    state_put_now(t, w3(r75));
    f->tag9_status = t.tag_stat;
  }
  f->old_line = old_line;
  f->state = state;
  f->line = line;
  f->r77 = r77;
  f->r79 = r79;
  f->r75 = r75;
  return true;
}

// Fast inner fetch for the native simple-command loop (ring mode 1). Handles the common case
// (producer has moved past our get, command block already in LS/memo) without the repeated
// 16-byte LS copies, state rewrite and per-command memcmp; everything else falls back to
// ring_fetch_take, which also re-syncs the producer line and waits for space.
bool ring_fetch_next(Thread& t, Fetched* f, StatePend* pend, bool& trust_buf) {
  const Cfg& c = cfg();
  if (!c.ring || pref32(t, 84) != kLineLs || pref32(t, 85) != kStateLs || pref32(t, 86) != 0x554cu ||
      pref32(t, 87) != kBufLs || t.mfc_eah != 0)
    return ring_fetch_take(t, f, true, pend);
  const u32 old_get = be32(t.ls + kStateLs);
  const u32 line_put = be32(t.ls + kLineLs);
  if (line_put == old_get) {  // nothing new in the ring: refresh/wait like ring_fetch_take
    trust_buf = false;
    return ring_fetch_take(t, f, true, pend);
  }
  const v128 old_line = get128(t.ls, kLineLs);
  const u32 line_ea = w3(old_line) & ~127u;
  if (line_ea < 0x10000u) {
    trust_buf = false;
    return ring_fetch_take(t, f, true, pend);
  }
  const v128 state = get128(t.ls, kStateLs);
  t.res_valid = false;
  t.atomic_stat = 0;
  t.atomic_valid = false;
  if (t.event_mask != kEV_LR) write_channel(t, SPU_WrEventMask, kEV_LR);
  const u32 get = old_get;
  const u32 blk = get & ~127u;
  const u32 lsa_raw = pref32(t, 87);
  const u32 lsa = lsa_raw & (kLsSize - 1u);
  GetMemo* m = &t_get_memo;
  const bool memo_ok = c.get_skip && m->t == &t && m->ea == blk && m->lsa == lsa &&
                       m->last_get >= blk && get > m->last_get && get + 16u <= m->put;
  int skip = 0;
  if (memo_ok) {
    if (trust_buf) {
      skip = 1;
    } else {
      const u32 off = get & 112u;
      skip = std::memcmp(t.ls + ((lsa + off) & (kLsSize - 1u)), m->q + off, 16) == 0;
    }
  }
  if (!skip) {
    t.mfc_lsa = lsa_raw;
    t.mfc_eah = 0;
    t.mfc_eal = blk;
    t.mfc_size = 128;
    t.mfc_tag = 0;
    mfc_command(t, MFC_GET);
    t.tag_mask = 1u;
    t.tag_stat = 1u;
    t.tag_stat_valid = false;
    t.tag_update = 0;
    if (c.get_skip && !(lsa & 15u) && lsa + 128u <= kLsSize) {
      m->t = &t;
      m->ea = blk;
      m->lsa = lsa;
      m->put = w0(old_line);
      std::memcpy(m->q, t.ls + lsa, 128);
      trust_buf = true;
    } else {
      m->t = nullptr;
    }
  } else {
    g_get_skips.fetch_add(1, std::memory_order_relaxed);
  }
  if (m->t == &t) m->last_get = get;
  const v128 r77 = state;
  const v128 r79 = get128(t.ls, lsa + (get & 127u));
  v128 r75 = r77;
  r75.u32x[3] = w0(r77) + 16u;
  put128(t.ls, kCmdLs, r79);
  put_be32(t.ls + kStateLs, get + 16u);
  pend->dirty = true;
  pend->eal = w3(r75);
  f->tag9_status = 512u;
  f->old_line = old_line;
  f->state = state;
  f->line = old_line;
  f->r77 = r77;
  f->r79 = r79;
  f->r75 = r75;
  return true;
}

void ring_fetch_regs(Thread& t, const Fetched& f) {
  v128* r = t.gpr;
  const v128 r78 = v_cwd(r[1], 0);
  const v128 r54 = v_rotqby(f.old_line, 8);
  const v128 r11 = v_rotqby(f.line, 8);
  const v128 r71 = v_rotqby(f.r75, 8);
  const v128 r70 = v_shlqby(r71, 4);
  const v128 r76 = v_ai(f.r77, 16);
  r[56] = splat(1024);
  r[55] = f.old_line;
  r[52] = splat(208);
  r[7] = splat(208);
  r[54] = r54;
  r[53] = v_shlqby(r54, 4);
  r[5] = f.line;
  r[61] = f.state;
  r[59] = v_ceq(f.line, f.state);
  r[8] = splat(180);
  r[11] = r11;
  r[14] = r[87];
  r[13] = splat(128);
  r[3] = splat(0);
  r[82] = splat(1);
  r[78] = r78;
  r[73] = splat(2);
  r[9] = v_shlqby(r11, 4);
  r[74] = splat(512);
  r[83] = r[85];
  r[69] = splat(16);
  r[68] = splat(9);
  r[67] = splat(32);
  r[6] = f.state;
  r[10] = v_and(f.state, 0xffffff80u);
  r[81] = v_and(f.state, 127u);
  r[77] = f.r77;
  r[79] = f.r79;
  r[76] = r76;
  r[75] = f.r75;
  r[2] = scalar(f.tag9_status);
  r[72] = f.r75;
  r[71] = r71;
  r[70] = r70;
}

// ---- simple command plan & apply (cmds 7..19, 21) ----
struct LoopPlan {
  u32 cmd = 0, state_base = 0, dirty_base = 0;
  int has_get = 0;
  u32 get_lsa = 0, get_eal = 0, get_size = 0;
  u32 state_adv = 0;
  v128 cmd_qw{};
};

inline bool range_safe(u32 lsa, u32 sz, u32 sp) {
  if (sz == 0u || lsa > kLsSize || sz > kLsSize - lsa) return false;
  if (lsa < kRingDataHi && lsa + sz > kRingDataLo) return false;
  if (lsa < sp + 0x20u && lsa + sz > sp - 0x1F0u) return false;
  return true;
}

inline bool is_simple_cmd(u32 c) {
  return (c >= 7u && c <= 19u) || c == 21u;
}

bool plan_cmd(const u8* ls, u32 sp, LoopPlan* p, const v128& c) {
  const u32 cw0 = w0(c), cw1 = w1(c), cw2 = w2(c);
  const u32 cmd = cw0 & 255u;
  const u32 state_base = be32(ls + kStatePtrLs);
  const u32 dirty_base = be32(ls + kDirtyPtrLs);
  if ((state_base & 15u) || (dirty_base & 15u)) return false;
  if (dirty_base > kLsSize - 0x200u) return false;
  p->cmd = cmd;
  p->state_base = state_base;
  p->dirty_base = dirty_base;
  p->has_get = 0;
  p->get_lsa = p->get_eal = p->get_size = 0;
  p->state_adv = 0;
  p->cmd_qw = c;
  const u32 cur_get = be32(ls + kStateLs);
  switch (cmd) {
    case 7: {
      const u32 dst = state_base + 10320u + (cw1 << 2);
      if (!range_safe(dst & ~15u, 16u, sp) || !range_safe(dirty_base, 16u, sp)) return false;
      return true;
    }
    case 8: {
      const u32 idx = cw1 * 24u + cw2;
      const u32 dst = state_base + 10672u + (idx << 2);
      const u32 dflg = (dirty_base + 16u + cw1) & (kLsSize - 1u) & ~15u;
      if (!range_safe(dst & ~15u, 16u, sp) || !range_safe(dflg, 16u, sp)) return false;
      return true;
    }
    case 9:
      p->has_get = 1;
      p->get_lsa = state_base + 80u;
      p->get_eal = cur_get;
      p->get_size = 16u;
      p->state_adv = 16u;
      if (!range_safe(dirty_base, 16u, sp)) return false;
      break;
    case 10: {
      const u32 sz = cw0 >> 8;
      const u32 dflg = (dirty_base + 16u + cw1) & (kLsSize - 1u) & ~15u;
      p->has_get = 1;
      p->get_lsa = state_base + 240u + (cw1 << 5);
      p->get_eal = cur_get;
      p->get_size = sz;
      p->state_adv = sz;
      if (!range_safe(dflg, 16u, sp)) return false;
      break;
    }
    case 11:
      p->has_get = 1;
      p->get_lsa = state_base + 10192u;
      p->get_eal = cw1;
      p->get_size = 128u;
      break;
    case 12:
      p->has_get = 1;
      p->get_lsa = state_base + 880u + (cw1 << 4);
      p->get_eal = cur_get;
      p->get_size = 16u;
      p->state_adv = 16u;
      break;
    case 13:
      p->has_get = 1;
      p->get_lsa = state_base + 1136u;
      p->get_eal = cw1;
      p->get_size = 16u;
      break;
    case 14:
      p->has_get = 1;
      p->get_lsa = state_base + (cw1 << 4);
      p->get_eal = cur_get;
      p->get_size = 16u;
      p->state_adv = 16u;
      if (!range_safe(dirty_base, 16u, sp)) return false;
      break;
    case 15:
      p->has_get = 1;
      p->get_lsa = state_base + 64u;
      p->get_eal = cw1;
      p->get_size = 16u;
      if (!range_safe(dirty_base, 16u, sp)) return false;
      break;
    case 16:
      if (!range_safe(state_base + 0x60u, 16u, sp) || !range_safe(dirty_base, 16u, sp)) return false;
      return true;
    case 17:
      p->has_get = 1;
      p->get_lsa = state_base + 1152u;
      p->get_eal = cw1;
      p->get_size = 32u;
      break;
    case 18:
      p->has_get = 1;
      p->get_lsa = state_base + 1184u;
      p->get_eal = cw1;
      p->get_size = 48u;
      break;
    case 19: {
      const u32 sz = cw0 >> 8;
      p->has_get = 1;
      p->get_lsa = state_base + 1232u + (cw1 << 4);
      p->get_eal = cur_get;
      p->get_size = sz;
      p->state_adv = sz;
      if (!range_safe(dirty_base + 0x40u, 16u, sp)) return false;
      break;
    }
    case 21: {
      const u32 sz = cw0 >> 8;
      p->has_get = 1;
      p->get_lsa = state_base + 5328u + (cw1 << 4);
      p->get_eal = cur_get;
      p->get_size = sz;
      p->state_adv = sz;
      break;
    }
    default:
      return false;
  }
  if (p->has_get) {
    if (p->get_size < 16u || p->get_size > 16384u) return false;
    if ((p->get_lsa | p->get_eal | p->get_size) & 15u) return false;
    if (p->get_eal < 0x10000u || p->get_eal >= kThreadBase) return false;
    if (!range_safe(p->get_lsa, p->get_size, sp)) return false;
  }
  return true;
}

void apply_ls(u8* ls, const LoopPlan& p) {
  const v128 c = p.cmd_qw;
  const u32 cw1 = w1(c), cw2 = w2(c), cw3 = w3(c);
  switch (p.cmd) {
    case 7: {
      const u32 dst = (p.state_base + 10320u + (cw1 << 2)) & (kLsSize - 1u);
      put_be32(ls + (dst & ~3u), cw2);
      const v128 r50 = v_rotqby(c, 4);
      const v128 r39 = v_and(r50, 15u);
      const v128 r38 = get128(ls, kLut7Ls + (cw1 & 240u));
      const v128 r37 = get128(ls, p.dirty_base);
      const v128 r35 = v_orv(v_shufb(r38, r38, r39), r37);
      put128(ls, p.dirty_base, r35);
      break;
    }
    case 8: {
      const u32 idx = cw1 * 24u + cw2;
      const u32 dst = (p.state_base + 10672u + (idx << 2)) & (kLsSize - 1u);
      put_be32(ls + (dst & ~3u), cw3);
      put128(ls, p.dirty_base + 16u + cw1, splat(1));
      break;
    }
    case 9:
    case 15: {
      const v128 d0 = get128(ls, p.dirty_base);
      put128(ls, p.dirty_base, v_or(d0, 16u));
      break;
    }
    case 14: {
      const v128 d0 = get128(ls, p.dirty_base);
      // VD handler 14 (0x5be4..0x6100): rotate by 13 bytes, CEQBI 11, XSBH/BRHNZ tests the
      // fetched qword's byte 0 == 11, then ORs dirty 17 instead of 16.
      const u8 flag = ls[p.get_lsa & (kLsSize - 1u)];
      put128(ls, p.dirty_base, v_or(d0, flag == 11u ? 17u : 16u));
      break;
    }
    case 10:
      put128(ls, p.dirty_base + 16u + cw1, splat(1));
      break;
    case 12: {
      v128 add{};
      add.u32x[3] = cw3 << 8;
      add.u32x[2] = cw2;
      add.u32x[1] = 0u - cw2;
      add.u32x[0] = cw2;
      const v128 cur = get128(ls, p.get_lsa);
      put128(ls, p.get_lsa, v_a(add, cur));
      break;
    }
    case 16: {
      v128 v{};
      v.u32x[3] = (cw1 >> 16) & 0xffffu;
      v.u32x[2] = cw1 & 0xffffu;
      v.u32x[1] = (cw2 >> 16) & 0xffffu;
      v.u32x[0] = cw2 & 0xffffu;
      put128(ls, p.state_base + 0x60u, v);
      const v128 d0 = get128(ls, p.dirty_base);
      put128(ls, p.dirty_base, v_or(d0, 16u));
      break;
    }
    case 19: {
      const v128 r80 = v_rotmi(c, -8);
      const v128 r81 = v_rotqby(c, 4);
      const v128 r26 = v_a(v_rotmi(r80, -4), r81);
      const v128 r24 = get128(ls, p.dirty_base + 0x40u);
      const v128 r25 = v_cgt(r26, r24);
      put128(ls, p.dirty_base + 0x40u, v_selb(r24, r26, r25));
      break;
    }
    default:
      break;
  }
  if (p.state_adv) put_be32(ls + kStateLs, be32(ls + kStateLs) + p.state_adv);
}

// ---- post routine 0x37b0 fast path ----
struct PostCheck {
  bool pending = false;
  bool bad = false;
  u32 sp = 0;
  v128 cur_qw, link;
  v128 r2, r3, r4, r5, r6, r7, r8;
  v128 keep[27];
  unsigned long long checked = 0, mismatches = 0, prints = 0;
};
thread_local PostCheck t_post;

void post_record(Thread& t, u32 sp, const v128& desc, const v128& cmd_vec) {
  PostCheck& p = t_post;
  const v128 r2 = v_rotqby(desc, 4);
  const v128 r6 = v_rotqby(desc, 8);
  p.sp = sp;
  p.cur_qw = r6;
  p.link = scalar(kPostEndPc);
  p.r2 = r2;
  p.r3 = splat(kDescLs + 4u);
  p.r4 = v_clgt(r2, r6);
  p.r5 = v_and(cmd_vec, 255u);
  p.r6 = r6;
  p.r7 = desc;
  p.r8 = desc;
  for (int k = 0; k < 27; ++k) p.keep[k] = t.gpr[80 + k];
  p.pending = true;
}

void post_apply(Thread& t, u32 sp, const v128& desc, const v128& cmd_vec) {
  v128* r = t.gpr;
  const v128 r2 = v_rotqby(desc, 4);
  const v128 r6 = v_rotqby(desc, 8);
  put128(t.ls, kCurLs, r6);
  put128(t.ls, sp + 0x10u, scalar(kPostEndPc));
  r[0] = scalar(kPostEndPc);
  r[2] = r2;
  r[3] = splat(kDescLs + 4u);
  r[4] = v_clgt(r2, r6);
  r[5] = v_and(cmd_vec, 255u);
  r[6] = r6;
  r[7] = desc;
  r[8] = desc;
  t.pc = kPostEndPc;
  g_post.fetch_add(1, std::memory_order_relaxed);
}

void post_check_end(Thread& t) {
  PostCheck& p = t_post;
  if (!p.pending) return;
  p.pending = false;
  if (t.pc != kPostEndPc) return;
  int diff = 0;
  const char* why = nullptr;
  const v128 got_cur = get128(t.ls, kCurLs);
  const v128 got_link = get128(t.ls, p.sp + 0x10u);
  if (std::memcmp(&got_cur, &p.cur_qw, 16) != 0) diff = 1, why = "LS[0x16910]";
  else if (std::memcmp(&got_link, &p.link, 16) != 0) diff = 1, why = "LS[sp+0x10]";
  else if (std::memcmp(&t.gpr[0], &p.link, 16) != 0) diff = 1, why = "r0";
  else if (std::memcmp(&t.gpr[2], &p.r2, 16) != 0) diff = 1, why = "r2";
  else if (std::memcmp(&t.gpr[3], &p.r3, 16) != 0) diff = 1, why = "r3";
  else if (std::memcmp(&t.gpr[4], &p.r4, 16) != 0) diff = 1, why = "r4";
  else if (std::memcmp(&t.gpr[5], &p.r5, 16) != 0) diff = 1, why = "r5";
  else if (std::memcmp(&t.gpr[6], &p.r6, 16) != 0) diff = 1, why = "r6";
  else if (std::memcmp(&t.gpr[7], &p.r7, 16) != 0) diff = 1, why = "r7";
  else if (std::memcmp(&t.gpr[8], &p.r8, 16) != 0) diff = 1, why = "r8";
  else {
    for (int k = 0; k < 27; ++k)
      if (std::memcmp(&t.gpr[80 + k], &p.keep[k], 16) != 0) {
        diff = 1;
        why = "r80..106";
        break;
      }
  }
  p.checked++;
  g_post_checked.fetch_add(1, std::memory_order_relaxed);
  if (diff) {
    p.mismatches++;
    p.bad = true;
    g_post_mismatch.fetch_add(1, std::memory_order_relaxed);
    if (p.prints++ < 8)
      LOG_E("ring", "post shadow MISMATCH (%s) sp=%05x after %llu checks; disabling post hook", why, p.sp, p.checked);
  } else if ((p.checked & (p.checked - 1)) == 0 && p.checked >= 1024) {
    LOG_I("ring", "post shadow check: %llu compared, %llu mismatches", p.checked, p.mismatches);
  }
}

bool hook_post(Thread& t) {
  const Cfg& c = cfg();
  if (c.post == 0) return false;
  if (c.post == 2) {
    PostCheck& p = t_post;
    if (p.bad) return false;
    if (!code_is(t, kPostPc, kPostCode, 4)) return false;
    const u32 sp = pref32(t, 1);
    if ((sp & 15u) || sp < 0x200u || sp > kLsSize - 0x20u) return false;
    if (sp - 0x1F0u < kDescLs + 16u && sp + 0x20u > kSegLs) return false;
    const v128 desc = get128(t.ls, kDescLs);
    const v128 cmd_vec = v_and(t.gpr[5], 255u);
    if (!(w1(desc) > w2(desc))) return false;
    if ((w0(cmd_vec) & 255u) == 39u) return false;
    post_record(t, sp, desc, t.gpr[5]);
    return false;
  }
  if (t_post.bad) return false;
  if (!code_is(t, kPostPc, kPostCode, 4)) return false;
  const u32 sp = pref32(t, 1);
  if ((sp & 15u) || sp < 0x200u || sp > kLsSize - 0x20u) return false;
  if (sp - 0x1F0u < kDescLs + 16u && sp + 0x20u > kSegLs) return false;
  const v128 desc = get128(t.ls, kDescLs);
  const v128 cmd_vec = v_and(t.gpr[5], 255u);
  if (!(w1(desc) > w2(desc))) return false;
  if ((w0(cmd_vec) & 255u) == 39u) return false;
  post_apply(t, sp, desc, cmd_vec);
  return true;
}

// ---- shadow compare of one lifted ring iteration (ACVD_RING_NATIVE=2) ----
struct LoopCheck {
  bool pending = false, bad = false;
  u32 sp = 0;
  u8* ls = nullptr;
  unsigned long long count = 0, checked = 0, mismatches = 0, skips = 0, prints = 0;
};
thread_local LoopCheck t_loop;

bool simulate_iter(u8* ls, const u8* gmem, u32 sp) {
  const v128 old_line = get128(ls, kLineLs);
  const v128 state = get128(ls, kStateLs);
  const u32 line_ea = w3(old_line) & ~127u;
  if (line_ea < 0x10000u) return false;
  if (w0(old_line) == w0(state)) return false;  // lifted would take the wait path
  // GETLLAR refresh of the producer line into LS[kLineLs] (128 B).
  std::memcpy(ls + kLineLs, gmem + line_ea, 128);
  const v128 line = get128(ls, kLineLs);
  const u32 get = w0(state);
  if (w0(line) == get) return false;
  const u32 blk = get & ~127u;
  if (blk < 0x10000u || blk > 0xe0000000u) return false;
  std::memcpy(ls + kBufLs, gmem + blk, 128);
  const v128 cmd = get128(ls, kBufLs + (get & 127u));
  put128(ls, kCmdLs, cmd);
  v128 nst = state;
  nst.u32x[3] = get + 16u;
  put128(ls, kStateLs, nst);
  const u32 cb = w0(cmd) & 255u;
  if (!is_simple_cmd(cb)) return false;
  if (be32(ls + kDoneLs) != 0) return false;
  LoopPlan p;
  if (!plan_cmd(ls, sp, &p, cmd)) return false;
  if (p.has_get) std::memcpy(ls + p.get_lsa, gmem + p.get_eal, p.get_size);
  apply_ls(ls, p);
  const v128 desc = get128(ls, kDescLs);
  if (!(w1(desc) > w2(desc)) || cb == 39u) return false;
  put128(ls, kCurLs, v_rotqby(desc, 8));
  put128(ls, sp + 0x10u, scalar(kPostEndPc));
  return true;
}

void loop_check_compare(Thread& t, LoopCheck& k) {
  if (!k.pending) return;
  k.pending = false;
  if (t.pc != kFetchPc) return;
  const u32 lo = k.sp - 0x1F0u, hi = k.sp + 0x20u;
  u32 bad = ~0u;
  for (u32 a = 0; a < kLsSize; a += 16u) {
    if (a + 16u > lo && a < hi) continue;  // lifted post's stack frame
    // The producer can advance the line copy between simulation and lifted GETLLAR.
    if (a >= kLineLs && a < kLineLs + 128u) continue;
    if (std::memcmp(k.ls + a, t.ls + a, 16u) != 0) {
      bad = a;
      break;
    }
  }
  k.checked++;
  g_loop_checked.fetch_add(1, std::memory_order_relaxed);
  if (bad != ~0u) {
    k.mismatches++;
    k.bad = true;
    g_loop_mismatch.fetch_add(1, std::memory_order_relaxed);
    if (k.prints++ < 8) {
      const u8* a = t.ls + bad;
      const u8* b = k.ls + bad;
      LOG_E("ring", "loop shadow MISMATCH at LS 0x%05x: lifted %02x %02x %02x %02x %02x %02x %02x %02x "
                    "%02x %02x %02x %02x %02x %02x %02x %02x, native %02x %02x %02x %02x %02x %02x %02x %02x "
                    "%02x %02x %02x %02x %02x %02x %02x %02x; disabling ring hook",
            bad, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14],
            a[15], b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14],
            b[15]);
    }
  } else if ((k.checked & (k.checked - 1)) == 0 && k.checked >= 64) {
    LOG_I("ring", "loop shadow check: %llu compared, %llu mismatches, %llu skipped", k.checked,
          k.mismatches, k.skips);
  }
}

bool hook_fetch_shadow(Thread& t) {
  LoopCheck& k = t_loop;
  if (k.bad) return false;
  if (!code_is(t, kFetchPc, kFetchCode, 4)) return false;
  if (pref32(t, 84) != kLineLs || pref32(t, 85) != kStateLs || pref32(t, 86) != 0x554cu ||
      pref32(t, 87) != kBufLs)
    return false;
  if (t.mfc_eah != 0) return false;
  loop_check_compare(t, k);
  if (k.bad) return false;
  if ((++k.count % cfg().every) != 0u) return false;
  const u32 sp = pref32(t, 1);
  if ((sp & 15u) || sp < 0x200u || sp > kLsSize - 0x20u) return false;
  if (sp - 0x1F0u < kDescLs + 16u && sp + 0x20u > kSegLs) return false;
  if (!k.ls) k.ls = static_cast<u8*>(std::malloc(kLsSize));
  if (!k.ls) return false;
  std::memcpy(k.ls, t.ls, kLsSize);
  if (!simulate_iter(k.ls, ppu::mem(), sp)) {
    k.skips++;
    g_shadow_skips.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  k.sp = sp;
  k.pending = true;
  return false;
}

// ---- native simple-command loop ----
int ring_loop(Thread& t, Fetched* f0, StatePend* pend) {
  const Cfg& c = cfg();
  const u32 sp = pref32(t, 1);
  if (loop_yield(t) || c.post != 1) {
    state_put_flush(t, pend);
    ring_fetch_regs(t, *f0);
    return 1;
  }
  if ((sp & 15u) || sp < 0x200u || sp > kLsSize - 0x20u) {
    state_put_flush(t, pend);
    ring_fetch_regs(t, *f0);
    return 1;
  }
  if (sp - 0x1F0u < kDescLs + 16u && sp + 0x20u > kSegLs) {
    state_put_flush(t, pend);
    ring_fetch_regs(t, *f0);
    return 1;
  }
  const v128 desc = get128(t.ls, kDescLs);
  if (!(w1(desc) > w2(desc))) {
    state_put_flush(t, pend);
    ring_fetch_regs(t, *f0);
    return 1;
  }
  if (be32(t.ls + kDoneLs) != 0) {
    if (c.diag) g_done_stops.fetch_add(1, std::memory_order_relaxed);
    state_put_flush(t, pend);
    ring_fetch_regs(t, *f0);
    return 1;
  }
  LoopPlan p;
  if (!plan_cmd(t.ls, sp, &p, f0->r79)) {
    if (c.diag) {
      const u32 cmd = w0(get128(t.ls, kCmdLs)) & 255u;
      g_plan_fail[cmd].fetch_add(1, std::memory_order_relaxed);
    }
    state_put_flush(t, pend);
    ring_fetch_regs(t, *f0);
    return 1;
  }
  const int every = c.put_every;
  Fetched f = *f0;
  v128 last_cmd = p.cmd_qw;
  unsigned n = 0;
  int out = 1;
  bool trust_buf = false;
  if (c.get_skip) {
    const GetMemo* m = &t_get_memo;
    const u32 lsa = pref32(t, 87) & (kLsSize - 1u);
    if (m->t == &t && m->lsa == lsa && !(lsa & 15u) && lsa + 128u <= kLsSize)
      trust_buf = std::memcmp(t.ls + lsa, m->q, 128) == 0;
  }
  for (;;) {
    if (p.has_get) {
      t.mfc_lsa = p.get_lsa;
      t.mfc_eah = 0;
      t.mfc_eal = p.get_eal;
      t.mfc_size = p.get_size;
      t.mfc_tag = 0;
      dma_get_fast(t, p.get_lsa, p.get_eal, p.get_size);
      t.tag_mask = 1u;
      t.tag_stat = 1u;
      t.tag_stat_valid = false;
      t.tag_update = 0;
    }
    apply_ls(t.ls, p);
    if (p.state_adv) {
      pend->dirty = true;
      pend->eal = be32(t.ls + kStateLs + 12u);
    }
    if (every <= 1 || ++pend->count >= every) state_put_flush(t, pend);
    last_cmd = p.cmd_qw;
    n++;
    Fetched fnext;
    if (loop_yield(t)) {
      if (c.diag) g_loop_yield_stops.fetch_add(1, std::memory_order_relaxed);
      out = 0;
      break;
    }
    if (!ring_fetch_next(t, &fnext, pend, trust_buf)) {
      out = 0;
      break;
    }
    f = fnext;
    if (loop_yield(t)) {
      if (c.diag) g_loop_yield_stops.fetch_add(1, std::memory_order_relaxed);
      out = 1;
      break;
    }
    if (!plan_cmd(t.ls, sp, &p, f.r79)) {
      if (c.diag) {
        const u32 cmd = w0(get128(t.ls, kCmdLs)) & 255u;
        g_plan_fail[cmd].fetch_add(1, std::memory_order_relaxed);
      }
      out = 1;
      break;
    }
  }
  state_put_flush(t, pend);
  // Fast post for the last command consumed natively (simple handlers never change the
  // descriptor; post_apply sets t.pc = kPostEndPc, from where the lifted loop test runs).
  const v128 desc2 = get128(t.ls, kDescLs);
  post_apply(t, sp, desc2, last_cmd);
  t.steps += uint64_t(n) * 3u;
  g_cmds.fetch_add(n, std::memory_order_relaxed);
  if (out) ring_fetch_regs(t, f);
  return out;
}

}  // namespace

bool active() {
  const Cfg& c = cfg();
  return c.ring != 0 || c.post != 0;
}

bool hook_pc(u32 pc) {
  const Cfg& c = cfg();
  if (pc == kFetchPc) return c.ring != 0;
  if (pc == kPostPc) return c.post != 0;
  if (pc == kPostEndPc) return c.post == 2;
  return false;
}

bool hook(Thread& t) {
  const Cfg& c = cfg();
  if (t.pc == kPostEndPc) {
    if (c.post == 2 && t_post.pending) post_check_end(t);
    return false;
  }
  if (t.pc == kPostPc) return hook_post(t);
  if (t.pc == kFetchPc) {
    if (!c.ring) return false;
    if (c.ring == 2) return hook_fetch_shadow(t);
    if (!code_is(t, kFetchPc, kFetchCode, 4)) {
      g_fetch_fallback.fetch_add(1, std::memory_order_relaxed);
      if (c.diag) g_fb_why[0].fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    Fetched f;
    StatePend pend;
    const bool lazy = c.loop != 0;
    int why = -1;
    const bool took = ring_fetch_take(t, &f, lazy, lazy ? &pend : nullptr, &why);
    if (!took) {
      g_fetch_fallback.fetch_add(1, std::memory_order_relaxed);
      if (c.diag && why >= 0 && why < 8) g_fb_why[why].fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    g_fetch.fetch_add(1, std::memory_order_relaxed);
    if (!lazy) {
      ring_fetch_regs(t, f);
      t.pc = kDispatchPc;
      return true;
    }
    const int out = ring_loop(t, &f, &pend);
    // out == 1: resume at the dispatch (0x5524). out == 0: post_apply left t.pc = 0x56f8
    // (the lifted loop test then branches back to the cold 0x5420 fetch hook).
    if (out) t.pc = kDispatchPc;
    return true;
  }
  return false;
}

void summary() {
  static std::atomic<bool> done{false};
  if (done.exchange(true)) return;
  const Cfg& c = cfg();
  if (!c.ring && !c.post) return;
  LOG_I("ring", "summary: mode ring=%d loop=%d getskip=%d put_every=%d post=%d | fetch %llu fallback %llu cmds %llu getskip %llu stateputs %llu posts %llu postcheck %llu/%llu loopcheck %llu/%llu shadowskip %llu",
        c.ring, c.loop, c.get_skip, c.put_every, c.post,
        (unsigned long long)g_fetch.load(std::memory_order_relaxed),
        (unsigned long long)g_fetch_fallback.load(std::memory_order_relaxed),
        (unsigned long long)g_cmds.load(std::memory_order_relaxed),
        (unsigned long long)g_get_skips.load(std::memory_order_relaxed),
        (unsigned long long)g_state_puts.load(std::memory_order_relaxed),
        (unsigned long long)g_post.load(std::memory_order_relaxed),
        (unsigned long long)g_post_mismatch.load(std::memory_order_relaxed),
        (unsigned long long)g_post_checked.load(std::memory_order_relaxed),
        (unsigned long long)g_loop_mismatch.load(std::memory_order_relaxed),
        (unsigned long long)g_loop_checked.load(std::memory_order_relaxed),
        (unsigned long long)g_shadow_skips.load(std::memory_order_relaxed));
  if (!c.diag) return;
  unsigned long long pf_sum = 0;
  for (int i = 0; i < 256; ++i) pf_sum += g_plan_fail[i].load(std::memory_order_relaxed);
  if (g_fetch_fallback.load(std::memory_order_relaxed) || g_loop_yield_stops.load(std::memory_order_relaxed) ||
      g_done_stops.load(std::memory_order_relaxed) || pf_sum) {
    std::string pf;
    for (int i = 0; i < 256; ++i) {
      const unsigned long long v = g_plan_fail[i].load(std::memory_order_relaxed);
      if (v) pf += ac4::strprintf(" %d:%llu", i, v);
    }
    LOG_I("ring", "diag: fallback why code %llu regs %llu eah %llu lineea %llu wait %llu llar %llu | loop yield %llu done %llu planfail%s",
          (unsigned long long)g_fb_why[0].load(std::memory_order_relaxed),
          (unsigned long long)g_fb_why[1].load(std::memory_order_relaxed),
          (unsigned long long)g_fb_why[2].load(std::memory_order_relaxed),
          (unsigned long long)g_fb_why[3].load(std::memory_order_relaxed),
          (unsigned long long)g_fb_why[4].load(std::memory_order_relaxed),
          (unsigned long long)g_fb_why[5].load(std::memory_order_relaxed),
          (unsigned long long)g_loop_yield_stops.load(std::memory_order_relaxed),
          (unsigned long long)g_done_stops.load(std::memory_order_relaxed),
          pf.empty() ? " none" : pf.c_str());
  }
}

}  // namespace rt::spu::k0
