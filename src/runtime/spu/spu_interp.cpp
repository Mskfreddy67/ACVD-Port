// SPU execution: dispatcher for recompiled chunks (spu_gen) with the interpreter as fallback.
// Registers use the PPU VMX host layout (byte-reversed): the host little-endian 128-bit value
// equals the SPU's big-endian quadword and the preferred-slot word is host word 3.
//
// Recompiled chunks are validated against the current LS bytes before use; the validation is
// cached per LS word and invalidated when a DMA or store writes into a validated code line.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

#include <immintrin.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "common/file.h"
#include "ppu/ppu_recomp.h"
#include "runtime/config.h"
#include "runtime/log.h"
#include "runtime/lv2/lv2.h"
#include "runtime/spu/edge_native.h"
#include "runtime/spu/fmod_native.h"
#include "runtime/audio_prio.h"
#include "runtime/spu/jq_native.h"
#include "runtime/spu/k0_ring.h"
#include "runtime/spu/spu.h"
#include "spu/spu_gen.h"
#include "spu/spu_isa.h"
#include "spu/spu_ops.h"

namespace spu::ops {
[[noreturn]] void halt(rt::spu::Thread& t, const char* why, u32 pc, u32 w) {
  rt::fatal(ac4::strprintf("SPU %s halted (%s) at pc 0x%05x (insn 0x%08x)", t.name.c_str(), why, pc, w));
}
}  // namespace spu::ops

namespace rt::spu {

extern thread_local u32 g_ie_pc;
using ::spu::Op;
using ppu::v128;

const char* op_name(u32 op) { return ::spu::op_name(Op(op)); }
const bool g_no_chain = std::getenv("ACVD_SPU_CODECHECK") != nullptr || std::getenv("ACVD_SPU_PROBE") != nullptr ||
                        std::getenv("ACVD_JQ_CAPTURE") != nullptr;

namespace {

// ---- recompiled chunk registry ----
#ifdef ACVD_SPU_DUAL
// AVX-512 variant when the CPU and OS support it (CPUID/XGETBV; ACVD_SPU_AVX512=0/1 overrides for A/B).
bool cpu_has_avx512() {
  static const bool ok = [] {
    if (const char* e = std::getenv("ACVD_SPU_AVX512")) return std::atoi(e) != 0;
    unsigned a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 27)) || !(c & (1u << 28))) return false;  // OSXSAVE, AVX
    unsigned xlo, xhi;
    __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
    if ((xlo & 0xe6u) != 0xe6u) return false;  // SSE, AVX, opmask, ZMM_Hi256, Hi16_ZMM
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    constexpr unsigned need = (1u << 16) | (1u << 17) | (1u << 28) | (1u << 30) | (1u << 31);  // F, DQ, CD, BW, VL
    return (b & need) == need;
  }();
  return ok;
}
#endif

struct Registry {
  std::unordered_map<u32, std::vector<const spu_gen::Chunk*>> by_entry;
#ifdef ACVD_SPU_DUAL
  bool avx512 = false;
#endif
  Registry() {
#ifdef ACVD_SPU_DUAL
    avx512 = cpu_has_avx512();
    const spu_gen::Chunk* chunks = avx512 ? spu_gen_avx512::g_chunks : spu_gen::g_chunks;
    const u32 count = avx512 ? spu_gen_avx512::g_chunk_count : spu_gen::g_chunk_count;
    LOG_I("spu", "SPU AOT: %u chunks, %s variant", count, avx512 ? "AVX-512" : "AVX2/x86-64-v3");
#else
    const spu_gen::Chunk* chunks = spu_gen::g_chunks;
    const u32 count = spu_gen::g_chunk_count;
#endif
    for (u32 i = 0; i < count; ++i) by_entry[chunks[i].entry].push_back(&chunks[i]);
  }
};
const Registry& registry() {
  static const Registry r;
  return r;
}

bool matches(const Thread& t, const spu_gen::Chunk& c) {
  const u8* code = reinterpret_cast<const u8*>(c.code);
  for (u32 i = 0; i < c.nranges; ++i) {
    u32 s = c.ranges[2 * i], e = c.ranges[2 * i + 1];
    if (std::memcmp(t.ls + s, code, e - s) != 0) return false;
    code += e - s;
  }
  return true;
}

// Records that the cached lookup `idx` (validated with `stamp`) depends on LS line l.
void mark_line(Thread& t, u32 l, u32 idx, u32 stamp) {
  t.code_lines[l >> 6] |= 1ull << (l & 63);
  t.code_map[l] = 1;
  std::vector<Thread::LineUser>& u = t.line_users[l];
  if (u.size() >= 256) {  // drop items of lookups validated again or dropped since (other lines of their chunk changed)
    std::erase_if(u, [&](const Thread::LineUser& x) { return t.dcache[x.idx].stamp != x.stamp || t.dcache[x.idx].gen != t.code_gen; });
  }
  u.push_back({idx, stamp});
}

void mark_code(Thread& t, const spu_gen::Chunk& c, u32 idx, u32 stamp) {
  for (u32 i = 0; i < c.nranges; ++i)
    for (u32 l = c.ranges[2 * i] >> 7; l <= (c.ranges[2 * i + 1] - 1) >> 7; ++l) mark_line(t, l, idx, stamp);
}

// ---- code collection (--spu-collect): records chunk closures that have no compiled version ----
std::mutex g_collect_mu;
std::set<u64> g_collected;

void collect(Thread& t, u32 pc) {
  std::vector<::spu::Chunk> chunks = ::spu::discover_closure(t.ls, pc);
  if (chunks.empty()) return;
  u64 h = ::spu::chunk_hash(t.ls, chunks[0]);
  {
    std::lock_guard lk(g_collect_mu);
    if (!g_collected.insert(h).second) return;
  }
  // Record: header, entries, merged ranges of the whole closure, bytes.
  std::set<u32> entries;
  std::vector<std::pair<u32, u32>> lines;
  for (const auto& c : chunks) {
    entries.insert(c.entry);
    for (auto r : c.ranges) lines.push_back(r);
  }
  std::sort(lines.begin(), lines.end());
  std::vector<std::pair<u32, u32>> merged;
  for (auto r : lines) {
    if (!merged.empty() && r.first <= merged.back().second) merged.back().second = std::max(merged.back().second, r.second);
    else merged.push_back(r);
  }
  std::vector<u8> out;
  auto put32 = [&](u32 v) {
    for (int i = 0; i < 4; ++i) out.push_back(u8(v >> (8 * i)));
  };
  out.insert(out.end(), {'S', 'P', 'U', 'R', 'E', 'C', '1', 0});
  put32(u32(entries.size()));
  put32(u32(merged.size()));
  for (u32 e : entries) put32(e);
  for (auto [s, e] : merged) {
    put32(s);
    put32(e);
  }
  for (auto [s, e] : merged) out.insert(out.end(), t.ls + s, t.ls + e);
  std::filesystem::path dir = std::filesystem::path(cfg().spu_cache);
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  std::string name = ac4::strprintf("%016llx.spurec", (unsigned long long)h);
  ac4::write_file((dir / name).string(), out);
  LOG_I("spu", "collected SPU code at 0x%05x (%zu chunks, %zu ranges) from '%s' -> %s", pc, chunks.size(), merged.size(),
        t.name.c_str(), name.c_str());
}

// Code without a compiled version runs in the interpreter, many times slower (enough to upset
// the game's timing): said once per SPU thread name so that missing AOT coverage is visible.
void note_interpreted(const Thread& t, u32 pc) {
  static std::mutex mu;
  static std::set<std::string> seen;
  std::lock_guard lk(mu);
  if (!seen.insert(t.name).second) return;
  LOG_W("spu", "SPU '%s' runs code without a compiled version (from 0x%05x): interpreted, much slower; record it with "
        "--spu-collect and compile it with tools/spu_aot.ps1", t.name.c_str(), pc);
}

const spu_gen::Chunk* lookup(Thread& t, u32 pc) {
  const u32 idx = (pc >> 2) & (kLsSize / 4 - 1);
  Thread::CacheEnt& e = t.dcache[idx];
  if (e.gen == t.code_gen) {
    static const bool check = std::getenv("ACVD_SPU_CODECHECK") != nullptr;
    if (__builtin_expect(check, 0)) {  // diagnostic: a cached lookup must equal a fresh one
      const spu_gen::Chunk* fresh = nullptr;
      auto it = registry().by_entry.find(pc);
      if (it != registry().by_entry.end() && !cfg().spu_interp)
        for (const spu_gen::Chunk* c : it->second)
          if (matches(t, *c)) {
            fresh = c;
            break;
          }
      static std::atomic<u64> checks{0}, bad{0};
      const u64 n = checks.fetch_add(1, std::memory_order_relaxed) + 1;
      if (fresh != e.fn) {
        const u64 b = bad.fetch_add(1) + 1;
        if (b <= 20) LOG_E("spu", "SPU %s: stale code lookup at pc 0x%05x (cached %p, fresh %p), %llu of %llu checks", t.name.c_str(), pc, e.fn,
                           static_cast<const void*>(fresh), (unsigned long long)b, (unsigned long long)n);
      }
      if ((n & ((1ull << 26) - 1)) == 0) LOG_I("spu", "code lookup check: %llu checks, %llu stale", (unsigned long long)n, (unsigned long long)bad.load());
    }
    return static_cast<const spu_gen::Chunk*>(e.fn);
  }
  if (t.lines_gen != t.code_gen) {  // every validation is stale (written by another thread): start marking afresh
    for (u32 l = 0; l < kLsSize >> 7; ++l)
      if (t.code_map[l]) t.line_users[l].clear();
    std::memset(t.code_lines, 0, sizeof(t.code_lines));
    std::memset(t.code_map, 0, sizeof(t.code_map));
    for (auto& f : t.fast) f.c = nullptr;
    t.lines_gen = t.code_gen;
  }
  const u32 stamp = ++t.next_stamp;
  const spu_gen::Chunk* found = nullptr;
  auto it = registry().by_entry.find(pc);
  if (it != registry().by_entry.end() && !cfg().spu_interp)
    for (const spu_gen::Chunk* c : it->second)
      if (matches(t, *c)) {
        found = c;
        mark_code(t, *c, idx, stamp);
        break;
      }
  // "No compiled chunk here" depends on the code at pc too: new code loaded there is looked up again.
  if (!found) mark_line(t, (pc & (kLsSize - 1)) >> 7, idx, stamp);
  if (!found && cfg().spu_collect) collect(t, pc);
  else if (!found && !cfg().spu_interp) note_interpreted(t, pc);
  e.gen = t.code_gen;
  e.fn = found;
  e.stamp = stamp;
  return found;
}

// The instruction at pc branches to itself (br . / bra pc): an SPU waiting for an interrupt.
bool self_branch(const Thread& t, u32 pc) {
  const u32 w = __builtin_bswap32(*reinterpret_cast<const u32*>(t.ls + (pc & 0x3fffc)));
  const u32 op9 = w >> 23, i16 = (w >> 7) & 0xffff;
  if (op9 == 0x064) return i16 == 0;                               // br: pc-relative
  if (op9 == 0x060) return (u32(s32(int16_t(i16)) << 2) & 0x3fffc) == (pc & 0x3fffc);  // bra: absolute
  return false;
}

// ---- job queue TrySync: a read-only wait ----
// The HighGraphics dispatcher (SPURS kernel 0) hands its EdgeGeometry jobs to a cellSpursJobQueue
// and then calls cellSpursJobQueuePort2TrySync in a tight loop until they are done. Every call
// that returns EAGAIN still takes and drops the lock byte of the queue's line (two PUTLLCs), so
// at ~600k calls/s the line changes ~1.2M times/s and the workers' PUTLLCs on that line (the
// finished-job count) fail and retry (25-30% of them in the arena; run 20261212-065331).
// Here the call first waits, reading the line only, while it would return EAGAIN; then the
// game's own TrySync runs as before. The idea comes from OveredV (the Armored Core V port,
// acv_hook_jq_trysync; the same library code there sits 0x180 lower in LS).
constexpr u32 kPushJob2Pc = 0x13110;  // cellSpursJobQueuePort2PushJob2
constexpr u32 kPushJob2Code[] = {0x327f9500u, 0x00200000u, 0x04000382u, 0x3fe0040au};
constexpr u32 kTrySyncPc = 0x13360;  // il $4, 0; br <lock-and-call at 0x13138>
constexpr u32 kTrySyncCode[] = {0x40800004u, 0x327fba80u};
constexpr u32 kLockCallPc = 0x13138;
constexpr u32 kLockCallCode[] = {0x40800006u, 0x12003f91u, 0x41402087u, 0x24ffc0d0u, 0x040001d0u, 0x24ff00d3u,
                                 0x60850887u, 0x24004080u, 0x7801a805u, 0x24ff80d1u, 0x04000253u, 0x24ff40d2u};

bool code_is(const Thread& t, u32 pc, const u32* words, size_t n) {
  for (size_t i = 0; i < n; ++i)
    if (__builtin_bswap32(*reinterpret_cast<const u32*>(t.ls + pc + 4 * i)) != words[i]) return false;
  return true;
}

// The queue header (big endian): +0x00 bit 31 a flag, bits 0-28 the finished count (signed);
// +0x10 the count waited for; +0x16 the lock byte. Same test as the game's code.
bool trysync_would_wait(const u8* p) {
  const u32 w0 = __builtin_bswap32(__atomic_load_n(reinterpret_cast<const u32*>(p), __ATOMIC_ACQUIRE));
  const u32 w4 = __builtin_bswap32(__atomic_load_n(reinterpret_cast<const u32*>(p + 0x10), __ATOMIC_ACQUIRE));
  const u8 lock = __atomic_load_n(p + 0x16, __ATOMIC_ACQUIRE);
  if (lock != 0 || (w0 & 0x80000000u) || w4 > 0x0FFFFFFFu) return false;  // busy / invalid: the game's code says so
  return s32(w0 << 3) >> 3 < s32(w4);
}

// Called with t.pc at TrySync's entry. Waits (at most ~0.2 ms) while the queue is not done.
void trysync_wait(Thread& t) {
  const u32 eah = t.gpr[3].u32x[3], eal = t.gpr[3].u32x[2];
  if (eah != 0 || (eal & 127) != 0 || eal < 0x10000) return;
  if (!code_is(t, kTrySyncPc, kTrySyncCode, 2) || !code_is(t, kLockCallPc, kLockCallCode, 12)) return;
  const u8* p = ppu::mem() + eal;
  if (!trysync_would_wait(p)) return;
  const u32 ev0 = __atomic_load_n(&t.event_stat, __ATOMIC_RELAXED);
  u32 spin = 16;
  for (int i = 0; i < 64; ++i) {
    for (u32 k = 0; k < spin; ++k) _mm_pause();
    if (!trysync_would_wait(p) || t.stop_request.load(std::memory_order_relaxed)) return;
    if ((__atomic_load_n(&t.event_stat, __ATOMIC_RELAXED) & __atomic_load_n(&t.event_mask, __ATOMIC_RELAXED)) & ~ev0) return;  // a new event
    if (spin < 256) spin <<= 1;
    else if ((i & 7) == 7) std::this_thread::yield();
  }
}

// Diagnostic (ACVD_SPU_NANDIAG=1): logs single-precision ops whose result has an exponent-255
// lane (x86 Inf/NaN) while no input lane had one, i.e. where x86 and SPU float semantics differ.
bool nandiag_op(Op op) {
  switch (op) {
    case Op::FA: case Op::FS: case Op::FM: case Op::FREST: case Op::FRSQEST: case Op::FI:
    case Op::FMA: case Op::FMS: case Op::FNMS: case Op::CSFLT: case Op::CUFLT: case Op::FRDS: return true;
    default: return false;
  }
}
bool has_e255(const v128& v) {
  for (int k = 0; k < 4; ++k)
    if ((v.u32x[k] & 0x7f800000u) == 0x7f800000u) return true;
  return false;
}
void nandiag_check(const Thread& t, u32 pc, Op op, u32 w, const v128& a, const v128& b, const v128& c, const v128& r) {
  if (!has_e255(r)) return;
  const bool rrr = op == Op::FMA || op == Op::FMS || op == Op::FNMS;
  if (has_e255(a) || (op != Op::FREST && op != Op::FRSQEST && has_e255(b)) || (rrr && has_e255(c))) return;
  static std::mutex s_mu;
  static std::unordered_map<u32, u32> s_n;
  static u32 s_total = 0;
  std::lock_guard lk(s_mu);
  const u32 n = ++s_n[pc];
  ++s_total;
  if (n <= 3 && s_n.size() <= 80)
    LOG_I("spu-nan", "%s pc %05x %s w=%08x a=%08x %08x %08x %08x b=%08x %08x %08x %08x c=%08x %08x %08x %08x -> %08x %08x %08x %08x (total %u)",
          t.name.c_str(), pc, ::spu::op_name(op), w, a.u32x[3], a.u32x[2], a.u32x[1], a.u32x[0], b.u32x[3], b.u32x[2], b.u32x[1],
          b.u32x[0], c.u32x[3], c.u32x[2], c.u32x[1], c.u32x[0], r.u32x[3], r.u32x[2], r.u32x[1], r.u32x[0], s_total);
}

}  // namespace

void invalidate_code_line(Thread& t, u32 l, u32 a, u32 b) {
  l &= (kLsSize >> 7) - 1;
  ++t.code_line_drops;
  if (b - a == 16) ++t.code_store_drops;
  if (!t.line_users || !t.dcache) {
    t.code_lines[l >> 6] &= ~(1ull << (l & 63));
    t.code_map[l] = 0;
    return;
  }
  // A cached chunk stays valid while the write misses its code ranges (data that shares a line with
  // code: SPU programs keep variables and constants next to their code).
  std::vector<Thread::LineUser>& users = t.line_users[l];
  size_t keep = 0;
  for (const Thread::LineUser& u : users) {
    Thread::CacheEnt& e = t.dcache[u.idx];
    if (e.stamp != u.stamp || e.gen != t.code_gen) continue;  // stale item
    bool hit = true;
    if (const auto* c = static_cast<const spu_gen::Chunk*>(e.fn)) {
      hit = false;
      for (u32 i = 0; i < c->nranges && !hit; ++i) hit = c->ranges[2 * i] < b && a < c->ranges[2 * i + 1];
    }
    if (hit) {
      if (const auto* c = static_cast<const spu_gen::Chunk*>(e.fn))
        for (auto& f : t.fast)
          if (f.c == c) f.c = nullptr;
      e.gen = 0;
      ++t.code_lookups_dropped;
    } else {
      users[keep++] = u;
    }
  }
  users.resize(keep);
  if (!keep) {
    t.code_lines[l >> 6] &= ~(1ull << (l & 63));
    t.code_map[l] = 0;
  }
}

namespace {

// ---- interpreter ----
// Executes from t.pc until control leaves straight-line flow (taken branch, call, indirect
// branch, resumed stop) or `budget` instructions have run. Returns false if the thread stops.
// Diagnostic counters written only by the SPU's own thread (others just read them): a plain
// add, not a locked one, on every chunk run.
inline void bump(std::atomic<uint64_t>& c, u64 n) {
  c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
}

bool interpret_block(Thread& t, u32 budget) {
  v128* g = t.gpr;
  for (u32 n = 0; n < budget; ++n) {
    if (t.stop_request.load(std::memory_order_relaxed)) return false;
    bump(t.total_inst_count, 1);
    if ((n & 255) == 0) t.last_exec_time_us.store(lv2::system_time_us(), std::memory_order_relaxed);
    const u32 pc = t.pc;
    const u32 w = __builtin_bswap32(*reinterpret_cast<const u32*>(t.ls + (pc & 0x3fffc)));
    const Op op = ::spu::decode(w);
    const ::spu::Fields f = ::spu::fields(w);
    const u32 rt = f.rt, ra = f.ra, rb = f.rb, rrr_t = f.rrr_t, rrr_c = f.rrr_c, i16 = f.i16, i18 = f.i18;
    const s32 i7 = f.i7, i10 = f.i10, s16 = f.s16;
    (void)i16, (void)i18, (void)i7, (void)i10, (void)s16, (void)rrr_t, (void)rrr_c;
    u32 next = pc + 4;
    if ((++t.steps & 0xFFFF) == 0) t.pc_ring[t.pc_ring_pos++ & 63] = pc;
    ++t.op_hist[u32(op) & 255];
    static const bool s_nandiag = std::getenv("ACVD_SPU_NANDIAG") != nullptr;
    const bool nd_on = s_nandiag && nandiag_op(op);
    v128 nd_a, nd_b, nd_c;
    if (nd_on) nd_a = g[ra], nd_b = g[rb], nd_c = g[rrr_c];
    switch (op) {
#define SPU_CASE(name) \
  case Op::name:       \
    SPU_OP_##name;     \
    break;
      SPU_SIMPLE_OPS(SPU_CASE)
#undef SPU_CASE
      case Op::BR: next = pc + u32(s16 << 2); break;
      case Op::BRA: next = u32(s16 << 2); break;
      case Op::BRSL:
        g[rt] = ::spu::ops::scalar(pc + 4);
        next = pc + u32(s16 << 2);
        break;
      case Op::BRASL:
        g[rt] = ::spu::ops::scalar(pc + 4);
        next = u32(s16 << 2);
        break;
      case Op::BRZ: if (SPU_PREF(rt) == 0) next = pc + u32(s16 << 2); break;
      case Op::BRNZ: if (SPU_PREF(rt) != 0) next = pc + u32(s16 << 2); break;
      case Op::BRHZ: if ((SPU_PREF(rt) & 0xffff) == 0) next = pc + u32(s16 << 2); break;
      case Op::BRHNZ: if ((SPU_PREF(rt) & 0xffff) != 0) next = pc + u32(s16 << 2); break;
      case Op::BI:
      case Op::BISL:
      case Op::BISLED:
      case Op::BIZ:
      case Op::BINZ:
      case Op::BIHZ:
      case Op::BIHNZ:
      case Op::IRET: {
        bool take = true;
        if (op == Op::BISLED) take = event_pending(t);  // branches only if an event is pending
        if (op == Op::BIZ) take = SPU_PREF(rt) == 0;
        if (op == Op::BINZ) take = SPU_PREF(rt) != 0;
        if (op == Op::BIHZ) take = (SPU_PREF(rt) & 0xffff) == 0;
        if (op == Op::BIHNZ) take = (SPU_PREF(rt) & 0xffff) != 0;
        u32 target = op == Op::IRET ? t.srr0 : SPU_PREF(ra);
        if (op == Op::BISL || op == Op::BISLED) g[rt] = ::spu::ops::scalar(pc + 4);
        u32 de = (w >> 18) & 3;  // E (bit 13) enables, D (bit 12) disables interrupts
        static const bool s_ediag = std::getenv("ACVD_SPU_EDIAG") != nullptr;
        if (de == 1 && s_ediag) {  // diagnostic: E-bit branches, taken or not
          static std::mutex s_emu;
          static std::unordered_map<u64, u32> s_ecount;
          std::lock_guard lk(s_emu);
          const u32 n = ++s_ecount[(u64(pc) << 1) | (take ? 1u : 0u)];
          if (n <= 3 || (n & (n - 1)) == 0)
            LOG_I("spu-ediag", "%s pc %05x op %u take=%d rt=%08x target=%05x n=%u", t.name.c_str(), pc, u32(op), take ? 1 : 0,
                  SPU_PREF(rt), target & 0x3fffc, n);
        }
        if (!take) de = 0;  // the D/E bits apply only when the branch is taken (RPCS3, ISA 1.2)
        if (de == 1) { t.int_enabled = true; g_ie_pc = pc; }
        if (de == 2) t.int_enabled = false;
        if (take) next = target & 0x3fffc;
        if (de == 1) next = check_interrupt(t, next);  // takes effect after the branch
        break;
      }
      case Op::RDCH:
        t.pc = pc;
        g[rt] = ::spu::ops::scalar(read_channel(t, ra));
        break;
      case Op::RCHCNT:
        t.pc = pc;
        g[rt] = ::spu::ops::scalar(channel_count(t, ra));
        break;
      case Op::WRCH:
        t.pc = pc;
        write_channel(t, ra, SPU_PREF(rt));
        if (t.int_enabled) next = check_interrupt(t, next);
        break;
      case Op::STOP:
      case Op::STOPD:
        t.pc = pc;
        if (!stop_and_signal(t, w & 0x3fff)) return false;
        next = t.pc;  // stop_and_signal sets the resume pc
        break;
      case Op::UNK:
      default: {
        static std::set<u32> s_unimpl_op;
        static std::mutex s_mu;
        bool first = false;
        {
          std::lock_guard lk(s_mu);
          first = s_unimpl_op.insert(w >> 21).second;
        }
        if (first) {
          LOG_E("spu", "SPU %s: unimplemented SPU opcode 0x%08x (op 0x%x) at pc 0x%05x", t.name.c_str(), w, u32(op), pc);
        }
        ::spu::ops::halt(t, "unknown instruction", pc, w);
      }
    }
    if (nd_on) {
      const bool rrr = op == Op::FMA || op == Op::FMS || op == Op::FNMS;
      nandiag_check(t, pc, op, w, nd_a, nd_b, nd_c, g[rrr ? rrr_t : rt]);
    }
    t.pc = next & 0x3fffc;
    if (next != pc + 4) return true;
  }
  return true;
}

// On hybrid processors (more than one efficiency class: P- and E-cores), or with ACVD_K0_PIN=1
// anywhere; ACVD_K0_PIN=0 turns it off. Processors with one core type keep the old scheduling:
// there it is not measured and may hurt. SPURS kernel 0 of the game's
// SPURS instance feeds the three job workers and is busy all the time in a sortie. It gets one
// logical processor of the last core of the fastest efficiency class (a P-core on hybrid CPUs)
// and a higher priority; the process's other threads default to every other logical processor,
// so that core's second hardware thread stays free.
void pin_kernel0(const Thread& t) {
  const char* e = std::getenv("ACVD_K0_PIN");
  const int mode = e && *e ? (std::atoi(e) != 0 ? 1 : 0) : -1;  // -1: by processor type
  if (mode == 0 || t.name != "DLSpursManagerCellSpursKernel0") return;
  thread_local bool done = false;
  if (done) return;
  done = true;
  ULONG len = 0;
  GetSystemCpuSetInformation(nullptr, 0, &len, GetCurrentProcess(), 0);
  std::vector<u8> buf(len);
  auto* info = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buf.data());
  if (!len || !GetSystemCpuSetInformation(info, len, &len, GetCurrentProcess(), 0)) return;
  struct Set { ULONG id; u8 core, eff; };
  std::vector<Set> sets;
  for (ULONG off = 0; off < len;) {
    const auto* s = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.data() + off);
    if (s->Type == CpuSetInformation) sets.push_back({s->CpuSet.Id, s->CpuSet.CoreIndex, s->CpuSet.EfficiencyClass});
    off += s->Size;
  }
  if (sets.size() < 2) return;
  u8 eff = 0, low = 255, core = 0;
  for (const Set& s : sets) eff = std::max(eff, s.eff), low = std::min(low, s.eff);
  if (mode < 0 && eff == low) {
    LOG_I("spu", "ACVD_K0_PIN: one core type, kernel 0 is not pinned (ACVD_K0_PIN=1 forces it)");
    return;
  }
  for (const Set& s : sets)
    if (s.eff == eff) core = std::max(core, s.core);
  std::vector<ULONG> mine, others;
  for (const Set& s : sets) (s.core == core ? mine : others).push_back(s.id);
  if (mine.empty() || others.empty()) return;
  const bool a = SetProcessDefaultCpuSets(GetCurrentProcess(), others.data(), ULONG(others.size()));
  const bool b = SetThreadSelectedCpuSets(GetCurrentThread(), mine.data(), 1);
  const bool c = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  LOG_I("spu", "ACVD_K0_PIN: %s on CPU set %lu (core %u, efficiency class %u, %zu sets on that core kept for it); others on %zu sets; ok %d %d %d",
        t.name.c_str(), mine[0], core, eff, mine.size(), others.size(), a, b, c);
}

}  // namespace

}  // namespace rt::spu
namespace spu::ops {
u32 g_lswatch_lo = 0, g_lswatch_hi = 0;
namespace {
struct LsHit { u32 blk, addr, w[4]; };
thread_local LsHit g_lsh[64];
thread_local u32 g_lshn = 0;
}  // namespace
extern thread_local u32 g_pch_last;
}  // namespace spu::ops
namespace rt::spu { extern thread_local u32 g_pch[256]; extern thread_local u32 g_pchn; }
namespace spu::ops {
using rt::spu::g_pch; using rt::spu::g_pchn;
void lswatch_hit(rt::spu::Thread& t, u32 addr, const v128& v) {
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 400)
    LOG_I("lswatch", "%s st %05x blk %05x (prev %05x) %08x %08x %08x %08x", t.name.c_str(), addr, g_pch_last & 0x3ffff,
          g_pch[(g_pchn - 2) & 255] & 0x3ffff, v.u32x[3], v.u32x[2], v.u32x[1], v.u32x[0]);
  LsHit& h = g_lsh[g_lshn++ & 63];
  h.blk = g_pch_last;
  h.addr = addr;
  for (int i = 0; i < 4; ++i) h.w[i] = v.u32x[3 - i];
}
std::string lswatch_dump();
std::string lswatch_dump() {
  std::string r;
  for (u32 i = 0; i < 64 && i < g_lshn; ++i) {
    const LsHit& h = g_lsh[(g_lshn - (g_lshn < 64 ? g_lshn : 64) + i) & 63];
    r += ac4::strprintf(" [blk %05x st %05x %08x %08x %08x %08x]", h.blk & 0x3ffff, h.addr, h.w[0], h.w[1], h.w[2], h.w[3]);
  }
  return r;
}
thread_local u32 g_pch_last = 0;
}  // namespace spu::ops
namespace rt::spu {
thread_local u32 g_pch[256];
thread_local u32 g_pchn = 0;
thread_local u32 g_ie_pc = 0;
std::string pc_history() {  // W1 diag (round 13): the last block entries on this thread, oldest first
  std::string r;
  for (u32 i = 0; i < 64; ++i) {
    u32 v = g_pch[(g_pchn - 64 + i) & 255];
    r += ac4::strprintf(" %05x%c", v & 0x3ffff, (v >> 31) ? 'c' : 'i');
  }
  return r;
}

void interpret(Thread& t) {
  static const bool lsw = [] {
    if (const char* e = std::getenv("ACVD_LS_WATCH")) {
      unsigned lo = 0, hi = 0;
      if (std::sscanf(e, "%x:%x", &lo, &hi) == 2) {
        ::spu::ops::g_lswatch_lo = lo;
        ::spu::ops::g_lswatch_hi = hi;
      }
    }
    return true;
  }();
  (void)lsw;
  // SPU single precision has no denormals and rounds toward zero: FTZ + DAZ + RZ on this host
  // thread (spu_facts.md §3.8). Recompiled code runs on the same thread.
  _mm_setcsr(_mm_getcsr() | 0xE040);
  pin_kernel0(t);
  if (t.name == "CellSpursKernel0") {  // FMOD's SPURS instance (1 SPU): its mixer task (audio_prio.h)
    thread_local bool raised = false;
    if (!raised) {
      raised = true;
      if (raise_audio_thread(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL))
        LOG_I("spu", "%s: above normal priority, no power throttling (ACVD_AUDIO_PRIO=0 turns it off)", t.name.c_str());
    }
  }
  const bool jq_capture = jq::capture_on();
  if (!t.dcache) t.dcache.reset(new Thread::CacheEnt[kLsSize / 4]());
  if (!t.line_users) t.line_users.reset(new std::vector<Thread::LineUser>[kLsSize >> 7]);
  const auto parking = [] { return true; };
  // last_exec_time_us is for the watchdog dump only: sampled (a host clock read per chunk run
  // took a measurable part of the SPU threads' time in a sortie).
  for (;;) {
    if (t.stop_request.load(std::memory_order_relaxed)) return;
    if (jq::halt_reached(t)) return;  // a native Edge job returned to its sentinel
    if (jq::worker_active() && jq::worker_pc_hook(t)) continue;
    if (t.int_enabled) {
      t.pc = check_interrupt(t, t.pc);
      // A branch to itself with interrupts enabled waits for the next event (SPURS kernels idle
      // this way): block until one is pending instead of looping on a host core (on two logical
      // processors these loops took most of the processor time from the PPU threads that give
      // them work; run 20261024-170850).
      if (t.int_enabled && parking() && self_branch(t, t.pc)) {
        t.spu_state.store(2, std::memory_order_relaxed);
        idle_until_event(t);
        t.spu_state.store(1, std::memory_order_relaxed);
        t.last_exec_time_us.store(lv2::system_time_us(), std::memory_order_relaxed);
        continue;
      }
    } else if (parking() && self_branch(t, t.pc)) {  // interrupts disabled: only a stop ends it
      t.spu_state.store(2, std::memory_order_relaxed);
      park_self_branch(t);
      t.spu_state.store(1, std::memory_order_relaxed);
      t.last_exec_time_us.store(lv2::system_time_us(), std::memory_order_relaxed);
      continue;
    }
    if (t.pc == kPushJob2Pc && code_is(t, kPushJob2Pc, kPushJob2Code, 4) && jq::push_hook(t)) continue;
    if (t.pc == kTrySyncPc) {
      if (code_is(t, kTrySyncPc, kTrySyncCode, 2) && code_is(t, kLockCallPc, kLockCallCode, 12) && jq::trysync_hook(t))
        continue;
      trysync_wait(t);
    }
    if (k0::hook_pc(t.pc) && k0::hook(t)) continue;
    if (edge::candidate(t.pc) && edge::call(t)) continue;  // a native Edge function ran and returned
    if ((t.pc == fmod::kMix8Pc || t.pc == fmod::kLowpassPc) && fmod::call(t)) continue;  // FMOD code ran natively and returned
    if (__builtin_expect(jq_capture, 0) && !jq::worker_active() && (t.pc == edge::kSlotA || t.pc == edge::kSlotB))
      jq::capture_entry(t);
    if (__builtin_expect(t.pc == edge::kSlotA || t.pc == edge::kSlotB, 0)) jq::diag_spu_entry(t);
    // Diagnostic: ACVD_SPU_PROBE=pc,pc,... logs r3..r5 (preferred slots) when a block starts at one
    // of these local-store addresses (a return address shows a call's result); 400 lines at most.
    static const std::vector<u32> probes = [] {
      std::vector<u32> v;
      if (const char* e = std::getenv("ACVD_SPU_PROBE"))
        for (const char* p = e; *p;) {
          char* end = nullptr;
          v.push_back(u32(std::strtoul(p, &end, 16)));
          p = *end ? end + 1 : end;
        }
      return v;
    }();
    static const u64 probe_at = std::getenv("ACVD_SPU_PROBE_AT") ? u64(std::atof(std::getenv("ACVD_SPU_PROBE_AT")) * 1e6) : 0;
    if (!probes.empty() && std::find(probes.begin(), probes.end(), t.pc) != probes.end() && lv2::system_time_us() >= probe_at) {
      static std::atomic<u32> logged{0};
      if (logged.fetch_add(1) < 400) {
        LOG_I("spu-probe", "%s pc %05x: r3 %08x r4 %08x r5 %08x r80 %08x r82 %08x", t.name.c_str(), t.pc, t.gpr[3].u32x[3], t.gpr[4].u32x[3],
              t.gpr[5].u32x[3], t.gpr[80].u32x[3], t.gpr[82].u32x[3]);
        // ACVD_SPU_PROBE_DUMP=<reg>|a<hex address>,...: also 0x200 local-store bytes at each.
        static const std::vector<std::pair<int, u32>> dumps = [] {
          std::vector<std::pair<int, u32>> v;
          if (const char* e = std::getenv("ACVD_SPU_PROBE_DUMP"))
            for (const char* p = e; *p;) {
              char* end = nullptr;
              if (*p == 'a') v.push_back({-1, u32(std::strtoul(p + 1, &end, 16))});
              else v.push_back({int(std::strtol(p, &end, 10)), 0});
              p = *end ? end + 1 : end;
            }
          return v;
        }();
        for (auto [reg, addr] : dumps) {
          const u32 base = (reg >= 0 && reg < 128 ? t.gpr[reg].u32x[3] : addr) & (kLsSize - 16);
          for (u32 q = 0; q < 0x200; q += 32) {
            std::string line;
            for (u32 i = 0; i < 32; i += 4) {
              const u8* p = t.ls + ((base + q + i) & (kLsSize - 1));
              line += ac4::strprintf(" %02x%02x%02x%02x", p[0], p[1], p[2], p[3]);
            }
            LOG_I("spu-probe", "  %05x+%03x:%s", base, q, line.c_str());
          }
        }
      }
    }
    const spu_gen::Chunk* c = lookup(t, t.pc);
    // Keep chunk lookups cold at the hook PCs so SPU_CHAIN always returns to the dispatcher there
    // (otherwise chain_next calls the compiled chunk directly and skips the hook).
    if ((jq::worker_active() && jq::worker_hook_pc(t.pc)) ||
        (jq::native_active() && (t.pc == kPushJob2Pc || t.pc == kTrySyncPc)) ||
        (k0::active() && k0::hook_pc(t.pc))) {
      Thread::CacheEnt& e = t.dcache[(t.pc >> 2) & (kLsSize / 4 - 1)];
      e.gen = 0;
      e.fn = nullptr;
      Thread::FastEnt& f = t.fast[(t.pc >> 2) & 127];
      if (f.pc == t.pc) {
        f.pc = ~0u;
        f.c = nullptr;
      }
    }
    g_pch[g_pchn++ & 255] = t.pc | (c ? 0x80000000u : 0);
    ::spu::ops::g_pch_last = t.pc;
    if (c) {
      // Sampled diagnostics: chunk entries and the last-execution stamp (a host clock read per chunk
      // cost ~10 % of the SPU threads at 1.5-6 M chunks/s, round 25).
      if ((++t.compiled_runs & 255) == 0) {
        t.pc_ring[t.pc_ring_pos++ & 63] = t.pc;
        t.last_exec_time_us.store(lv2::system_time_us(), std::memory_order_relaxed);
      }
      // Only this thread writes the count (others read it for diagnostics): no locked read-modify-write.
      t.total_inst_count.store(t.total_inst_count.load(std::memory_order_relaxed) + 100, std::memory_order_relaxed);
      if (!c->fn(t)) return;
    } else {
      ++t.interp_blocks;
      if (!interpret_block(t, 4096)) return;
    }
  }
}

bool run_to(Thread& t, u32 stop_pc, u64 max_blocks) {
  if (!t.dcache) t.dcache.reset(new Thread::CacheEnt[kLsSize / 4]());
  while (t.pc != stop_pc) {
    if (!max_blocks--) return false;
    const spu_gen::Chunk* c = lookup(t, t.pc);
    if (c ? !c->fn(t) : !interpret_block(t, 4096)) return false;
  }
  return true;
}

}  // namespace rt::spu

namespace rt::spu {
std::string ls_watch_history() { return ::spu::ops::lswatch_dump(); }
}  // namespace rt::spu
