// SPU execution: dispatcher for recompiled chunks (spu_gen) with the interpreter as fallback.
// Registers use the PPU VMX host layout (byte-reversed): the host little-endian 128-bit value
// equals the SPU's big-endian quadword and the preferred-slot word is host word 3.
//
// Recompiled chunks are validated against the current LS bytes before use; the validation is
// cached per LS word and invalidated when a DMA or store writes into a validated code line.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

#include <immintrin.h>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "common/file.h"
#include "ppu/ppu_recomp.h"
#include "runtime/config.h"
#include "runtime/log.h"
#include "runtime/lv2/lv2.h"
#include "runtime/spu/draw_native.h"
#include "runtime/spu/edge_native.h"
#include "runtime/spu/ring_native.h"
#include "runtime/spu/fmod_native.h"
#include "runtime/audio_prio.h"
#include "runtime/spu/jq_native.h"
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

using ::spu::Op;
using ppu::v128;

const char* op_name(u32 op) { return ::spu::op_name(Op(op)); }

namespace {

// ---- recompiled chunk registry ----
struct Registry {
  std::unordered_map<u32, std::vector<const spu_gen::Chunk*>> by_entry;
  Registry() {
    for (u32 i = 0; i < spu_gen::g_chunk_count; ++i) by_entry[spu_gen::g_chunks[i].entry].push_back(&spu_gen::g_chunks[i]);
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

void mark_code(Thread& t, const spu_gen::Chunk& c) {
  for (u32 i = 0; i < c.nranges; ++i)
    for (u32 l = c.ranges[2 * i] >> 7; l <= (c.ranges[2 * i + 1] - 1) >> 7; ++l) t.code_lines[l >> 6] |= 1ull << (l & 63);
}

// ---- code collection (--spu-collect): records chunk closures that have no compiled version ----
std::mutex g_collect_mu;
std::set<u64> g_collected;

void collect(Thread& t, u32 pc) {
  // The record's name is the hash of its first chunk (the one at pc): check it before walking the
  // whole closure. Job code that is loaded again and again (the mission jobs at 0x00a00, closures of
  // ~100 chunks) comes back here at every load; walking the closure each time held the jobs up so
  // long that a mission never finished loading (m3530 / 06-5, 2026-12-25).
  const ::spu::Chunk first = ::spu::discover_chunk(t.ls, pc & (::spu::kLsSize - 4));
  if (!first.insns) return;
  const u64 h = ::spu::chunk_hash(t.ls, first);
  {
    std::lock_guard lk(g_collect_mu);
    if (g_collected.count(h)) return;
  }
  std::vector<::spu::Chunk> chunks = ::spu::discover_closure(t.ls, pc);
  if (chunks.empty()) return;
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

// A validated chunk none of whose LS lines was written since (Thread::line_seq) is still valid.
bool unchanged_since(const Thread& t, const spu_gen::Chunk& c, u64 seq) {
  for (u32 i = 0; i < c.nranges; ++i)
    for (u32 l = c.ranges[2 * i] >> 7; l <= (c.ranges[2 * i + 1] - 1) >> 7; ++l)
      if (t.line_seq[l] > seq) return false;
  return true;
}

const spu_gen::Chunk* lookup(Thread& t, u32 pc) {
  Thread::CacheEnt& e = t.dcache[pc >> 2];
  if (e.gen == t.code_gen) return static_cast<const spu_gen::Chunk*>(e.fn);
  if (e.fn && unchanged_since(t, *static_cast<const spu_gen::Chunk*>(e.fn), e.seq)) {
    e.gen = t.code_gen;
    return static_cast<const spu_gen::Chunk*>(e.fn);
  }
  const spu_gen::Chunk* found = nullptr;
  auto it = registry().by_entry.find(pc);
  if (it != registry().by_entry.end() && !cfg().spu_interp)
    for (const spu_gen::Chunk* c : it->second)
      if (matches(t, *c)) {
        found = c;
        mark_code(t, *c);
        break;
      }
  if (!found && cfg().spu_collect) collect(t, pc);
  else if (!found && !cfg().spu_interp) note_interpreted(t, pc);
  e.gen = t.code_gen;
  e.fn = found;
  e.seq = t.write_seq;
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
    if ((__atomic_load_n(&t.event_stat, __ATOMIC_RELAXED) & t.event_mask) & ~ev0) return;  // a new event
    if (spin < 256) spin <<= 1;
    else if ((i & 7) == 7) std::this_thread::yield();
  }
}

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
        // E (bit 13) enables, D (bit 12) disables interrupts, only when the branch is taken: a
        // conditional branch that falls through leaves the interrupt state alone (SPU ISA;
        // libspurs_jq's DMA helper re-enables interrupts with "bihz rSaved, ..., E" only if they
        // were enabled before).
        u32 de = take ? (w >> 18) & 3 : 0;
        if (de == 1) t.int_enabled = true;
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

// FMOD's SPU mixer thread on the fast cores (hybrid CPUs only; ACVD_FMOD_PCORE=0 leaves it to
// Windows, which tends to put it on the E-cores: a calm mix round took 3.5 ms there and 1.3 ms on
// a P-core, and in heavy combat the thread has no headroom, notes/findings.md 2026-12-13 / 17).
// Any logical processor of the fastest class except the last core, which kernel 0 keeps; no core
// is reserved for FMOD (that cost a fifth of the arena's frames). Also which logical processors
// are E-cores, for the share logged by fmod_core_sample.
u8 s_slow_cpu[64];  // by logical processor number; written once, before the samples

void place_fmod(const Thread& t) {
  ULONG len = 0;
  GetSystemCpuSetInformation(nullptr, 0, &len, GetCurrentProcess(), 0);
  std::vector<u8> buf(len);
  auto* info = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buf.data());
  if (!len || !GetSystemCpuSetInformation(info, len, &len, GetCurrentProcess(), 0)) return;
  std::vector<const SYSTEM_CPU_SET_INFORMATION*> sets;
  u8 eff = 0, low = 255, core = 0;
  for (ULONG off = 0; off < len;) {
    const auto* s = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.data() + off);
    if (s->Type == CpuSetInformation) {
      sets.push_back(s);
      eff = std::max(eff, s->CpuSet.EfficiencyClass), low = std::min(low, s->CpuSet.EfficiencyClass);
    }
    off += s->Size;
  }
  if (eff == low) return;  // one core type
  for (const auto* s : sets)
    if (s->CpuSet.EfficiencyClass == eff) core = std::max(core, s->CpuSet.CoreIndex);
  std::vector<ULONG> fast;
  for (const auto* s : sets) {
    if (s->CpuSet.LogicalProcessorIndex < 64) s_slow_cpu[s->CpuSet.LogicalProcessorIndex] = s->CpuSet.EfficiencyClass != eff;
    if (s->CpuSet.EfficiencyClass == eff && s->CpuSet.CoreIndex != core) fast.push_back(s->CpuSet.Id);
  }
  const char* e = std::getenv("ACVD_FMOD_PCORE");
  if ((e && *e && std::atoi(e) == 0) || fast.empty()) return;
  const bool ok = SetThreadSelectedCpuSets(GetCurrentThread(), fast.data(), ULONG(fast.size())) != 0;
  LOG_I("spu", "%s: on the fast cores (%zu logical processors, ok %d; ACVD_FMOD_PCORE=0 turns it off)", t.name.c_str(), fast.size(), ok);
}

// Every 1024 chunk runs of FMOD's SPU thread: which kind of core it is on; logged every 5 s.
void fmod_core_sample() {
  static u32 slow = 0, all = 0;  // one thread
  static u64 next = 0;
  const DWORD cpu = GetCurrentProcessorNumber();
  slow += cpu < 64 && s_slow_cpu[cpu];
  ++all;
  const u64 now = lv2::system_time_us();
  if (now < next) return;
  if (next) LOG_I("spu", "FMOD SPU thread: %u%% of its work on E-cores (%u samples)", slow * 100 / all, all);
  next = now + 5'000'000;
  slow = all = 0;
}

}  // namespace

void interpret(Thread& t) {
  // SPU single precision has no denormals and rounds toward zero: FTZ + DAZ + RZ on this host
  // thread (spu_facts.md §3.8). Recompiled code runs on the same thread.
  _mm_setcsr(_mm_getcsr() | 0xE040);
  pin_kernel0(t);
  const bool fmod_thread = t.name == "CellSpursKernel0";
  if (fmod_thread) {  // FMOD's SPURS instance (1 SPU): its mixer task (audio_prio.h)
    thread_local bool raised = false;
    if (!raised) {
      raised = true;
      place_fmod(t);
      if (raise_audio_thread(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL))
        LOG_I("spu", "%s: above normal priority, no power throttling (ACVD_AUDIO_PRIO=0 turns it off)", t.name.c_str());
    }
  }
  if (!t.dcache) t.dcache.reset(new Thread::CacheEnt[kLsSize / 4]());
  const auto parking = [] { return true; };
  // last_exec_time_us is for the watchdog dump only: a clock read (QueryPerformanceCounter) on
  // every chunk run took ~7% of the SPU threads' time in a sortie (run 20261211); once every
  // 1024 runs is still far below the watchdog's resolution.
  u32 runs = 0;
  for (;;) {
    if (t.stop_request.load(std::memory_order_relaxed)) return;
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
    if (t.pc == jq::kPushPc && jq::push(t)) continue;  // an Edge job went to the host threads
    if (t.pc == kTrySyncPc) {
      if (jq::trysync_busy(t)) continue;
      trysync_wait(t);
    }
    if (edge::candidate(t.pc) && edge::call(t)) continue;  // a native Edge function ran and returned
    if ((t.pc == fmod::kMix8Pc || t.pc == fmod::kLowpassPc) && fmod::call(t)) continue;  // FMOD code ran natively and returned
    if ((t.pc == ring::kLoopPc || t.pc == ring::kReturnPc) && ring::call(t)) continue;  // a render ring command fetched natively
    if (t.pc == draw::kBodyPc && draw::call(t)) continue;  // kernel 0's draw command written natively
    const spu_gen::Chunk* c = lookup(t, t.pc);
    if ((++runs & 1023) == 0) {
      t.last_exec_time_us.store(lv2::system_time_us(), std::memory_order_relaxed);
      if (fmod_thread) fmod_core_sample();
    }
    if (c) {
      ++t.compiled_runs;
      bump(t.total_inst_count, 100);
      if (!c->fn(t)) return;
    } else {
      ++t.interp_blocks;
      if (!interpret_block(t, 4096)) return;
    }
  }
}

bool step(Thread& t) {
  if (t.skin_pend && !edge::skin_path_ok(t)) edge::skin_finish(t);  // leaving the known path: normals and tangents first
  if (!t.no_native && edge::candidate(t.pc) && edge::call(t)) return true;
  const spu_gen::Chunk* c = lookup(t, t.pc);
  if (!c && t.skin_pend) edge::skin_finish(t);  // the interpreter runs on through calls: no check per function there
  return c ? c->fn(t) : interpret_block(t, 4096);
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
