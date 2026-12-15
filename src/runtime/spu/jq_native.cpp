// Native EdgeGeometry JobQueue runner (T004).
//
// The game's HighGraphics ring consumer (SPURS kernel 0) hands EdgeGeometry jobs to the SPURS
// JobQueue by calling cellSpursJobQueuePort2PushJob2 (LS 0x13110) and waits for them in
// cellSpursJobQueuePort2TrySync (LS 0x13360). Here the push is taken before the JobQueue: the
// 256-byte CellSpursJob256 descriptor is queued to host worker threads which stage it in a private
// LS (same layout as libspurs_jq's policy module) and run the game's Edge job binary directly on
// our recompiled SPU chunks (with the native Edge functions in edge_native.cpp). TrySync reports
// EAGAIN while native jobs are outstanding.
//
// Design, LS contracts and ordering rules: /var/mnt/scratch/acvd-t004-jq/DESIGN.md.
// Ideas and hook addresses from OveredV (port/acv_jq_native.c, port/acv_edge_hooks.c,
// port/acv_spu_hooks.c, MIT); VD-specific offsets from ACVD-Port notes.
#include "runtime/spu/jq_native.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <malloc.h>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <immintrin.h>

#include "ppu/ppu_recomp.h"
#include "runtime/log.h"
#include "runtime/memory.h"
#include "runtime/rsx/rsx.h"

namespace rt::spu::jq {

thread_local void* t_worker = nullptr;
thread_local u32 t_halt_pc = 0;

namespace {


// ---- policy-module LS staging (confirmed against a real SPU worker by ACVD_JQ_CAPTURE) ----
// Slot A job image 0x7c00..0x128a0 (0xaca0 bytes); VD puts ioBuffer at 0x12900 (ACV: 0x12880).
constexpr u32 kCtxLs = 0x068d0u;   // CellSpursJobContext2 (r3)
constexpr u32 kIoLs = 0x12900u;    // ioBuffer (input DMA list lands here)
constexpr u32 kDescLs = 0x3f000u;  // CellSpursJob256 (r4)
constexpr u32 kRetLs = 0x3ff00u;   // job return sentinel (r0)
constexpr u32 kLimitLs = 0x3ef00u; // stack top must stay below this
constexpr u32 kDescSize = 256u;
constexpr u32 kRing = 4096u;       // descriptors queued at once (power of two)
constexpr u32 kMaxThreads = 12;

constexpr u32 kJobEa = 0x01b7fc00u; // Edge job binary in guest memory (EBOOT file 0x1b6fc00 + 0x10000)
constexpr u32 kJobSizeMin = 0xac00u;
constexpr u32 kJobSizeMax = 0xad00u;
constexpr u32 kJobFileSize = 0xad00u;
// FNV-1a 64 of the VD Edge job image (EBOOT 0x1b6fc00..+0xad00, confirmed identical to job.bin).
constexpr u64 kJobHash = 0x2c67a9f3eebf93cfull;

constexpr u32 kSpinWait = 0x80410a01u; // CELL_SPURS_JQ_ERROR_EAGAIN

// Hooks on worker job code (slot A).
constexpr u32 kAllocGateLs = kSlotA + kAllocGateOff;  // 0x9b28
constexpr u32 kAllocReturnLs = 0xd2b4u;               // return point of the 0xd2b0 BRSL to 0x9b28
constexpr u32 kAllocGateBytes[] = {0x40fe800cu, 0x24ffc0d0u, 0x40800008u, 0x24ff80d1u};
// 0x82b8 is reached by direct branches inside one compiled chunk (the 0x82d0 BR target 0x8190
// is confirmed in job.bin), so a dispatcher hook there never runs; the original SPU delay loop
// executes unchanged. kRingWaitOff is kept only as documentation in jq_native.h.

inline u32 be32(const u8* p) {
  u32 v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}
inline u32 be16(const u8* p) { return (u32(p[0]) << 8) | u32(p[1]); }
inline void put_be32(u8* p, u32 v) {
  p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = u8(v);
}
inline u32 pref(const Thread& t, int r) { return t.gpr[r].u32x[3]; }
inline void set_pref(Thread& t, int r, u32 v) {
  ppu::v128 x{};
  x.u32x[3] = v;
  t.gpr[r] = x;
}
inline void pause_() { _mm_pause(); }
inline void yield_() { std::this_thread::yield(); }

std::string hexline(const u8* p, u32 n) {
  std::string s;
  for (u32 i = 0; i < n; ++i) s += ac4::strprintf("%02x%s", p[i], (i & 15) == 15 && i + 1 < n ? " " : "");
  return s;
}

// ---- configuration ----
int env_int(const char* name, int def) {
  if (const char* e = std::getenv(name)) return std::atoi(e);
  return def;
}

struct Config {
  int mode = -2;  // -2 uninit, -1 starting, 0 off, n threads
  int depth = 40;
  int window = 0;
  int gate_timeout_ms = 1000;
  int job_timeout_ms = 2000;
  bool sync = false;
  bool stats = false;
};
Config g_cfg;
std::mutex g_mode_mu;

// ---- shared queue state ----
struct Worker {
  Thread* t = nullptr;
  u32 idx = 0;
  u32 seq = 0;
  bool holding = false;
  bool waiting = false;
  std::condition_variable cv;  // targeted wake for the alloc-gate turn
  u32 alloc_ret = 0;
  u32 desc_ea = 0;  // private guest copy of the job descriptor (ctx+0x2c eaJobDescriptor)
  u64 hold_start = 0;
};
Worker* g_workers[kMaxThreads] = {};

u8 (*g_ring)[kDescSize] = nullptr;
u8* g_fin = nullptr;
u8* g_adone = nullptr;
std::vector<u8> g_job;
std::mutex g_mu;
std::condition_variable g_cv;
u32 g_head = 0, g_tail = 0, g_base = 0;
int g_sleepers = 0;
std::mutex g_drain_mu;
std::condition_variable g_drain_cv;

std::mutex g_am;
u32 g_alloc_next = 0;
bool g_alloc_inuse = false;

std::atomic<int> g_outstanding{0};
std::atomic<int> g_ready{0};
std::atomic<unsigned long long> g_done{0}, g_declined{0}, g_failed{0}, g_full{0};
std::atomic<unsigned long long> g_gate{0}, g_alloc_done{0}, g_trysync_eagain{0}, g_push{0};
std::atomic<unsigned long long> g_cyc_run{0}, g_cyc_qwait{0}, g_cyc_gate{0}, g_cyc_hold{0};
std::atomic<unsigned long long> g_spu_jobs{0}, g_argdecl{0}, g_r8nz{0};
std::atomic<bool> g_invalid{false};
std::atomic<int> g_gate_holder_idx{-1};
std::atomic<u32> g_gate_holder_seq{0};
// Per-worker watchdog state (a hung job is stopped and the run marked invalid).
std::atomic<Thread*> g_watch_t[kMaxThreads] = {};
std::atomic<unsigned long long> g_watch_start_ms[kMaxThreads] = {};
std::atomic<u32> g_watch_seq[kMaxThreads] = {};
std::atomic<int> g_watch_busy[kMaxThreads] = {};
std::atomic<int> g_watch_triggered[kMaxThreads] = {};
std::atomic<int> g_mode{0};  // mirror of cfg.mode (hooks can stay inactive at zero cost)
inline u64 cyc_now() { return __rdtsc(); }
inline unsigned long long mono_ms() {
  return (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int start_workers(int n);

int native_enabled() {
  int m = __atomic_load_n(&g_cfg.mode, __ATOMIC_ACQUIRE);
  if (m >= 0) return m;
  std::lock_guard lk(g_mode_mu);
  m = g_cfg.mode;
  if (m >= 0) return m;
  const char* e = std::getenv("ACVD_JQ_NATIVE");
  int n = 0;
  // Default on with automatic sizing (6 threads on >=16 hw threads); ACVD_JQ_NATIVE=0 disables.
  if (!e || !std::strcmp(e, "auto")) {
    unsigned hw = std::thread::hardware_concurrency();
    n = hw >= 16 ? 6 : hw >= 12 ? 5 : hw >= 8 ? 4 : hw >= 6 ? 2 : 0;
  } else {
    n = std::atoi(e);
  }
  if (n < 0) n = 0;
  if (n > int(kMaxThreads)) n = int(kMaxThreads);
  if (n == 0) {
    g_cfg.mode = 0;
    return 0;
  }
  g_cfg.mode = -1;
  g_cfg.depth = std::max(1, env_int("ACVD_JQ_NATIVE_DEPTH", 256));  // 256: 18.0 ms vs 18.9 ms @40
  g_cfg.sync = std::getenv("ACVD_JQ_NATIVE_SYNC") != nullptr;
  g_cfg.stats = std::getenv("ACVD_JQ_NATIVE_STATS") != nullptr;
  g_cfg.gate_timeout_ms = std::max(1, env_int("ACVD_JQ_GATE_TIMEOUT_MS", 1000));
  g_cfg.job_timeout_ms = std::max(1, env_int("ACVD_JQ_JOB_TIMEOUT_MS", 2000));
  g_cfg.window = std::min(g_cfg.depth, 2 * n);  // OveredV 2*n safety window (env overrides)
  if (const char* w = std::getenv("ACVD_JQ_NATIVE_WINDOW")) {
    const int v = std::atoi(w);
    if (v > 0) g_cfg.window = v;
  }
  if (g_cfg.window > int(kRing / 2)) g_cfg.window = int(kRing / 2);
  if (!start_workers(n)) {
    g_cfg.mode = 0;
    return 0;
  }
  LOG_I("jq", "native geometry job runner: %d threads, depth %d, window %d%s", n, g_cfg.depth, g_cfg.window,
        g_cfg.sync ? ", synchronous" : "");
  __atomic_store_n(&g_cfg.mode, n, __ATOMIC_RELEASE);
  g_mode.store(n, std::memory_order_release);
  return n;
}

// ---- descriptor validation and staging ----
struct JobInfo {
  u32 top = 0;
  u32 bin_size = 0;
  u32 list = 0;
  u32 io = 0;
  u32 scratch = 0;
  u32 stack = 0;
  u32 s_ls = 0;
};

bool desc_ok(const u8* d, JobInfo* ji) {
  if (be32(d + 0x00) != 0u) return false;
  if ((be32(d + 0x04) & ~1u) != kJobEa) return false;
  const u32 binsz = be16(d + 0x08) << 4;
  if (binsz < kJobSizeMin || binsz > kJobSizeMax) return false;
  const u32 list = be16(d + 0x0a);
  if (list > 0x40u || (list & 7u)) return false;
  if (be32(d + 0x0c) != 0u) return false;
  const u32 io = be32(d + 0x14), out = be32(d + 0x18);
  const u32 stack = be16(d + 0x1c) << 4, scratch = be16(d + 0x1e) << 4;
  if (out != 0u || be32(d + 0x24) != 0u) return false;
  if ((io & 127u) || io > 0x20000u || scratch > 0x30000u) return false;
  const u32 top = kIoLs + io + scratch + (stack ? stack : 0x2000u);
  if (top > kLimitLs) return false;
  u32 used = 0;
  for (u32 i = 0; i < list; i += 8u) {
    const u32 sz = be32(d + 0x30 + i) & 0x7fffu, ea = be32(d + 0x34 + i);
    if (!sz) continue;
    if (ea < 0x10000u || ea > 0xe0000000u) return false;
    // Transfers >= 16 B need 16-byte alignment; smaller ones need natural alignment (1/2/4/8).
    const u32 align = sz >= 16u ? 16u : (1u << (31 - __builtin_clz(sz)));
    if (ea & (align - 1u)) return false;
    used = ((used + 15u) & ~15u) + (ea & 15u) + sz;
    used = (used + 15u) & ~15u;
  }
  if (used > io) return false;
  if (ji) {
    ji->top = top;
    ji->bin_size = binsz;
    ji->list = list;
    ji->io = io;
    ji->scratch = scratch;
    ji->stack = stack;
    ji->s_ls = kIoLs + io;
  }
  return true;
}

void log_desc(const char* why, const u8* d, u32 size) {
  LOG_I("jq", "%s: push size=%u words: %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x",
        why, size, be32(d + 0x00), be32(d + 0x04), be32(d + 0x08), be32(d + 0x0c), be32(d + 0x10), be32(d + 0x14),
        be32(d + 0x18), be32(d + 0x1c), be32(d + 0x20), be32(d + 0x24), be32(d + 0x28), be32(d + 0x2c), be32(d + 0x30),
        be32(d + 0x34), be32(d + 0x38), be32(d + 0x3c));
  LOG_I("jq", "%s: desc +0x40..0x60: %08x %08x %08x %08x | %08x %08x %08x %08x", why, be32(d + 0x40),
        be32(d + 0x44), be32(d + 0x48), be32(d + 0x4c), be32(d + 0x50), be32(d + 0x54), be32(d + 0x58),
        be32(d + 0x5c));
  LOG_I("jq", "%s: desc tail +0x60..0x90: %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x", why,
        be32(d + 0x60), be32(d + 0x64), be32(d + 0x68), be32(d + 0x6c), be32(d + 0x70), be32(d + 0x74),
        be32(d + 0x78), be32(d + 0x7c), be32(d + 0x80), be32(d + 0x84), be32(d + 0x88), be32(d + 0x8c));
}

bool inputs_committed(const u8* d, const JobInfo& ji) {
  for (u32 i = 0; i < ji.list; i += 8u) {
    const u32 sz = be32(d + 0x30 + i) & 0x7fffu, ea = be32(d + 0x34 + i);
    if (!sz) continue;
    if (!vm::committed(ea, sz)) return false;
  }
  return true;
}

bool stage_input(u8* ls, const u8* d, const JobInfo& ji) {
  u32 lsa = kIoLs;
  const u8* gmem = ppu::mem();
  for (u32 i = 0; i < ji.list; i += 8u) {
    const u32 sz = be32(d + 0x30 + i) & 0x7fffu, ea = be32(d + 0x34 + i);
    if (!sz) continue;
    if (!vm::committed(ea, sz)) return false;
    std::memcpy(ls + (lsa | (ea & 15u)), gmem + ea, sz);
    lsa += (sz + 15u) & ~15u;
  }
  return true;
}

bool stage_job(Thread& t, const u8* d, const JobInfo& ji) {
  u8* ls = t.ls;
  std::memcpy(ls + kDescLs, d, kDescSize);
  if (!stage_input(ls, d, ji)) return false;
  u8* c = ls + kCtxLs;
  std::memset(c, 0, 0x30);
  put_be32(c + 0x00, kIoLs);
  put_be32(c + 0x14, 0x20007a10u);
  put_be32(c + 0x18, (ji.list / 8u) << 16);
  put_be32(c + 0x1c, ji.s_ls);
  put_be32(c + 0x20, ji.s_ls);
  const u32 sp = ji.top - 0x60u;
  std::memset(ls + sp, 0, 0x60);
  std::memset(t.gpr, 0, sizeof t.gpr);
  set_pref(t, 0, kRetLs);
  set_pref(t, 1, sp);
  t.gpr[1].u32x[2] = sp - (ji.s_ls + ji.scratch);
  set_pref(t, 3, kCtxLs);
  set_pref(t, 4, kDescLs);
  t.pc = kSlotA;
  t.stop_request = false;
  t.int_enabled = false;  // SPU_CHAIN is enabled; hook PCs are kept cold in the lookup cache
  return true;
}

bool code_words_ok(const Thread& t, u32 pc, const u32* words, size_t n) {
  if (pc + n * 4 > kLsSize) return false;
  for (size_t i = 0; i < n; ++i)
    if (be32(t.ls + pc + 4 * i) != words[i]) return false;
  return true;
}

// ---- ring allocation gate (push order) ----
void advance_adone_locked(u32 seq) {
  if ((int)(seq - g_alloc_next) < 0) return;
  g_adone[seq & (kRing - 1u)] = 1;
  while (g_adone[g_alloc_next & (kRing - 1u)]) {
    g_adone[g_alloc_next & (kRing - 1u)] = 0;
    ++g_alloc_next;
  }
}

// Only the worker whose seq is g_alloc_next may enter the alloc critical section; wake just that
// worker instead of all waiters (notify_all caused a 5-way thundering herd per job).
void wake_alloc_waiters_locked() {
  for (int i = 0; i < int(kMaxThreads); ++i) {
    Worker* o = g_workers[i];
    if (o && o->waiting && !g_alloc_inuse && int(o->seq - g_alloc_next) <= 0) o->cv.notify_one();
  }
}

void alloc_gate(Worker& w, Thread& t) {
  if (w.holding) return;
  g_gate.fetch_add(1, std::memory_order_relaxed);
  w.alloc_ret = pref(t, 0) & 0x3fffc;
  const u64 c0 = g_cfg.stats ? cyc_now() : 0;
  std::unique_lock lk(g_am);
  const auto ready = [&] { return int(w.seq - g_alloc_next) <= 0 && !g_alloc_inuse; };
  if (!ready()) {
    w.waiting = true;
    const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(g_cfg.gate_timeout_ms);
    while (!ready()) {
      if (w.cv.wait_until(lk, dl) == std::cv_status::timeout) {
        if (ready()) break;
        LOG_E("jq", "GATE WATCHDOG: worker %u seq %u blocked >%d ms (alloc_next %u inuse %d holder worker %d seq %u push %llu "
                   "done %llu failed %llu); forcing gate release",
              w.idx, w.seq, g_cfg.gate_timeout_ms, g_alloc_next, int(g_alloc_inuse), g_gate_holder_idx.load(),
              g_gate_holder_seq.load(), (unsigned long long)g_push.load(std::memory_order_relaxed),
              (unsigned long long)g_done.load(std::memory_order_relaxed),
              (unsigned long long)g_failed.load(std::memory_order_relaxed));
        g_failed.fetch_add(1, std::memory_order_relaxed);
        g_invalid.store(true, std::memory_order_relaxed);
        g_alloc_inuse = false;
        g_gate_holder_idx.store(-1);
        g_gate_holder_seq.store(0);
        if (int(w.seq - g_alloc_next) > 0) g_alloc_next = w.seq;
        break;
      }
    }
    w.waiting = false;
  }
  g_alloc_inuse = true;
  g_gate_holder_idx.store(int(w.idx));
  g_gate_holder_seq.store(w.seq);
  w.holding = true;
  if (g_cfg.stats) { g_cyc_gate.fetch_add(cyc_now() - c0, std::memory_order_relaxed); w.hold_start = cyc_now(); }
}

void alloc_done(Worker& w) {
  if (!w.holding) return;
  g_alloc_done.fetch_add(1, std::memory_order_relaxed);
  if (g_cfg.stats && w.hold_start) {
    g_cyc_hold.fetch_add(cyc_now() - w.hold_start, std::memory_order_relaxed);
    w.hold_start = 0;
  }
  w.holding = false;
  {
    std::lock_guard lk(g_am);
    g_alloc_inuse = false;
    g_gate_holder_idx.store(-1);
    g_gate_holder_seq.store(0);
    advance_adone_locked(w.seq);
    wake_alloc_waiters_locked();
  }
}

void finish_alloc_seq(Worker& w) {
  if (w.holding) {
    alloc_done(w);
    return;
  }
  {
    std::lock_guard lk(g_am);
    if (int(w.seq - g_alloc_next) >= 0) advance_adone_locked(w.seq);
    wake_alloc_waiters_locked();
  }
}

// ---- queue client ----
int submit_desc(const u8* desc, u32 size) {
  const int mode = native_enabled();
  if (mode <= 0) return 0;
  JobInfo ji;
  if (size != kDescSize || !desc_ok(desc, &ji)) {
    const unsigned long long n = g_declined.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8) {
      LOG_I("jq", "declined push #%llu", n);
      log_desc("declined", desc, size);
    }
    return 0;
  }
  if (!inputs_committed(desc, ji)) {
    const unsigned long long n = g_argdecl.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8) {
      LOG_I("jq", "argdecl #%llu: input list touches uncommitted guest memory", n);
      log_desc("argdecl", desc, size);
    }
    return 0;
  }
  if (g_outstanding.load(std::memory_order_acquire) >= g_cfg.depth) {
    g_full.fetch_add(1, std::memory_order_relaxed);
    return 2;
  }
  {
    std::lock_guard lk(g_mu);
    if (g_outstanding.load(std::memory_order_relaxed) >= g_cfg.depth) {
      g_full.fetch_add(1, std::memory_order_relaxed);
      return 2;
    }
    if (g_head - g_tail >= kRing) return 2;
    std::memcpy(g_ring[g_head & (kRing - 1u)], desc, kDescSize);
    ++g_head;
    g_outstanding.fetch_add(1, std::memory_order_seq_cst);
    g_push.fetch_add(1, std::memory_order_relaxed);
    if (g_sleepers) g_cv.notify_one();
    if (g_cfg.stats && (g_head & 4095u) == 0) {
      const unsigned long long done = g_done.load(std::memory_order_relaxed) + 1;
      const unsigned long long gate = g_gate.load(std::memory_order_relaxed);
      LOG_I("jq", "stats: push %llu done %llu declined %llu argdecl %llu failed %llu full %llu gate %llu adone %llu trysync_eagain %llu r8nz %llu | per-job kcyc run %.1f qwait %.1f gatewait %.1f hold %.1f",
            (unsigned long long)g_push.load(std::memory_order_relaxed), (unsigned long long)g_done.load(std::memory_order_relaxed),
            (unsigned long long)g_declined.load(std::memory_order_relaxed), (unsigned long long)g_argdecl.load(std::memory_order_relaxed),
            (unsigned long long)g_failed.load(std::memory_order_relaxed),
            (unsigned long long)g_full.load(std::memory_order_relaxed), gate,
            (unsigned long long)g_alloc_done.load(std::memory_order_relaxed), (unsigned long long)g_trysync_eagain.load(std::memory_order_relaxed),
            (unsigned long long)g_r8nz.load(std::memory_order_relaxed),
            double(g_cyc_run.load(std::memory_order_relaxed)) / done / 1000.0, double(g_cyc_qwait.load(std::memory_order_relaxed)) / done / 1000.0,
            double(g_cyc_gate.load(std::memory_order_relaxed)) / done / 1000.0, double(g_cyc_hold.load(std::memory_order_relaxed)) / done / 1000.0);
      if (g_spu_jobs.load(std::memory_order_relaxed))
        LOG_I("jq", "stats: spujobs %llu", (unsigned long long)g_spu_jobs.load(std::memory_order_relaxed));
    }
  }
  if (g_cfg.sync)
    while (g_outstanding.load(std::memory_order_acquire) != 0) yield_();
  return 1;
}

bool wait_until(int limit, u32 usec) {
  if (native_enabled() <= 0) return true;
  if (g_outstanding.load(std::memory_order_acquire) < limit) return true;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(usec);
  unsigned spin = 64;
  unsigned iter = 0;
  while (g_outstanding.load(std::memory_order_acquire) >= limit) {
    for (unsigned k = 0; k < spin; ++k) pause_();
    if (std::chrono::steady_clock::now() >= deadline) break;
    if (spin < 1024) spin <<= 1;
    else if ((++iter & 15u) == 0) yield_();
  }
  return g_outstanding.load(std::memory_order_acquire) < limit;
}

bool wait_drained(u32 usec) {
  if (g_outstanding.load(std::memory_order_acquire) == 0) return true;
  for (int k = 0; k < 64; ++k) {
    pause_();
    if (g_outstanding.load(std::memory_order_acquire) == 0) return true;
  }
  std::unique_lock lk(g_drain_mu);
  return g_drain_cv.wait_for(lk, std::chrono::microseconds(usec),
                             [] { return g_outstanding.load(std::memory_order_acquire) == 0; });
}

// ---- worker thread ----
void run_job(Worker& w, const u8* desc) {
  Thread& t = *w.t;
  JobInfo ji;
  if (!desc_ok(desc, &ji)) {
    const unsigned long long n = g_failed.fetch_add(1, std::memory_order_relaxed) + 1;
    g_invalid.store(true, std::memory_order_relaxed);
    LOG_E("jq", "job seq %u failed descriptor re-validation (#%llu)", w.seq, n);
    return;
  }
  if (!stage_job(t, desc, ji)) {
    const unsigned long long n = g_failed.fetch_add(1, std::memory_order_relaxed) + 1;
    g_invalid.store(true, std::memory_order_relaxed);
    LOG_E("jq", "job seq %u input staging failed (uncommitted guest memory) (#%llu)", w.seq, n);
    return;
  }
  if (w.desc_ea) {
    std::memcpy(ppu::mem() + w.desc_ea, desc, kDescSize);
    put_be32(t.ls + kCtxLs + 0x2c, w.desc_ea);
  }
  // Reset per-job channel/atomic state (the worker thread is reused).
  t.tag_mask = 0;
  t.tag_stat_valid = false;
  t.tag_stat = 0;
  t.tag_update = 0;
  t.mfc_lsa = t.mfc_eah = t.mfc_eal = t.mfc_size = t.mfc_tag = 0;
  t.atomic_valid = false;
  t.atomic_stat = 0;
  t.stall_stat = 0;
  std::memset(t.stalled, 0, sizeof t.stalled);
  t.res_valid = false;
  t.res_addr = 0;
  t.srr0 = 0;
  t.thread_exited = false;
  t.exit_status = 0;
  t.int_enabled = false;
  t_halt_pc = kRetLs;
  interpret(t);
  t_halt_pc = 0;
  if (t.pc != kRetLs) {
    const unsigned long long n = g_failed.fetch_add(1, std::memory_order_relaxed) + 1;
    g_invalid.store(true, std::memory_order_relaxed);
    if (n <= 8 || (n & 255u) == 0)
      LOG_E("jq", "job seq %u did not return: pc=%05x r0=%05x r1=%05x stop=%d failed=%llu (run invalid; geometry lost)",
            w.seq, t.pc & 0x3ffffu, pref(t, 0) & 0x3ffff, pref(t, 1) & 0x3ffff, int(t.stop_request.load()), n);
  }
}

void watchdog_main() {
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const unsigned long long now = mono_ms();
    for (int i = 0; i < int(kMaxThreads); ++i) {
      if (!g_watch_busy[i].load(std::memory_order_acquire)) continue;
      if (g_watch_triggered[i].load(std::memory_order_relaxed)) continue;
      const unsigned long long st = g_watch_start_ms[i].load(std::memory_order_relaxed);
      if (st == 0 || now - st < (unsigned long long)g_cfg.job_timeout_ms) continue;
      g_watch_triggered[i].store(1, std::memory_order_relaxed);
      Thread* t = g_watch_t[i].load(std::memory_order_relaxed);
      LOG_E("jq", "JOB WATCHDOG: worker %d seq %u running %llu ms (>%d ms); stopping job and invalidating run (pc=%05x)",
            i, g_watch_seq[i].load(std::memory_order_relaxed), now - st, g_cfg.job_timeout_ms,
            t ? t->pc & 0x3ffffu : 0u);
      g_invalid.store(true, std::memory_order_relaxed);
      if (t) t->stop_request.store(true, std::memory_order_relaxed);
    }
  }
}

void worker_main(u32 idx) {
  void* mem = _aligned_malloc(sizeof(Thread), 64);
  if (!mem) return;
  Thread* t = new (mem) Thread();
  t->name = ac4::strprintf("jq_%u", idx);
  t->id = 0x4a510000u + idx;
  t->group = nullptr;
  std::memset(t->ls, 0, sizeof t->ls);
  const u32 n = std::min<u32>(u32(g_job.size()), kLsSize - kSlotA);
  std::memcpy(t->ls + kSlotA, g_job.data(), n);
  Worker w;
  w.t = t;
  w.idx = idx;
  w.desc_ea = vm::alloc(vm::Area::Main, 0x1000, 0x1000);
  if (!w.desc_ea) LOG_W("jq", "worker %u: no guest page for eaJobDescriptor scratch; ctx+0x2c stays 0", idx);
  t_worker = &w;
  { std::lock_guard lk(g_am); g_workers[idx] = &w; }
  t_halt_pc = 0;
  g_watch_t[idx].store(t, std::memory_order_relaxed);
  g_ready.fetch_add(1, std::memory_order_release);
  for (;;) {
    u8 desc[kDescSize];
    u32 seq;
    const u64 q0 = g_cfg.stats ? cyc_now() : 0;
    {
      std::unique_lock lk(g_mu);
      while (g_head == g_tail || (g_tail - g_base) >= u32(g_cfg.window)) {
        ++g_sleepers;
        g_cv.wait(lk);
        --g_sleepers;
      }
      seq = g_tail++;
      std::memcpy(desc, g_ring[seq & (kRing - 1u)], kDescSize);
    }
    const u64 r0 = g_cfg.stats ? cyc_now() : 0;
    if (g_cfg.stats) g_cyc_qwait.fetch_add(r0 - q0, std::memory_order_relaxed);
    w.seq = seq;
    w.holding = false;
    w.alloc_ret = 0;
    w.hold_start = 0;
    g_watch_seq[idx].store(seq, std::memory_order_relaxed);
    g_watch_start_ms[idx].store(mono_ms(), std::memory_order_relaxed);
    g_watch_triggered[idx].store(0, std::memory_order_relaxed);
    g_watch_busy[idx].store(1, std::memory_order_release);
    run_job(w, desc);
    g_watch_busy[idx].store(0, std::memory_order_release);
    if (g_cfg.stats) g_cyc_run.fetch_add(cyc_now() - r0, std::memory_order_relaxed);
    finish_alloc_seq(w);
    g_done.fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard lk(g_mu);
      g_fin[seq & (kRing - 1u)] = 1;
      const u32 base0 = g_base;
      while (g_base != g_tail && g_fin[g_base & (kRing - 1u)]) {
        g_fin[g_base & (kRing - 1u)] = 0;
        ++g_base;
      }
      if (g_base != base0 && g_sleepers) g_cv.notify_all();
    }
    if (g_outstanding.fetch_sub(1, std::memory_order_seq_cst) == 1) {
      std::lock_guard lk(g_drain_mu);
      g_drain_cv.notify_all();
    }
  }
}

int start_workers(int n) {
  if (!vm::committed(kJobEa, kJobSizeMax)) {
    LOG_E("jq", "job binary at guest 0x%08x is not committed; staying off", kJobEa);
    return 0;
  }
  const u8* gmem = ppu::mem();
  {
    u64 h = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < kJobFileSize; ++i) h = (h ^ gmem[kJobEa + i]) * 0x100000001b3ull;
    if (h != kJobHash) {
      LOG_E("jq", "job binary at 0x%08x has hash %016llx, expected VD image %016llx; staying off", kJobEa,
            (unsigned long long)h, (unsigned long long)kJobHash);
      return 0;
    }
  }
  g_job.assign(gmem + kJobEa, gmem + kJobEa + kJobFileSize);
  g_ring = static_cast<u8(*)[kDescSize]>(std::calloc(kRing, kDescSize));
  g_fin = static_cast<u8*>(std::calloc(kRing, 1));
  g_adone = static_cast<u8*>(std::calloc(kRing, 1));
  if (!g_ring || !g_fin || !g_adone) return 0;
  g_ready.store(0, std::memory_order_release);
  int started = 0;
  for (int i = 0; i < n; ++i) {
    std::thread th(worker_main, u32(i));
    th.detach();
    ++started;
  }
  while (g_ready.load(std::memory_order_acquire) < started) yield_();
  std::thread(watchdog_main).detach();
  return started;
}

}  // namespace

// ---- dispatcher hooks ----
bool native_active() { return g_mode.load(std::memory_order_acquire); }

bool push_hook(Thread& t) {
  const u32 eah = pref(t, 3), eal = t.gpr[3].u32x[2];
  const u32 job_ls = pref(t, 4), size = pref(t, 5), tag = pref(t, 6), dma_tag = pref(t, 7);
  if (capture_on()) capture_push(t);
  if (native_enabled() <= 0) return false;
  // The kernel-0 call site (0xb81c) passes r8 = splat(1), r9 = r10 = 0 (verified in 7.5M
  // pushes and disassembly of 0xb75c..0xb81c). Anything else falls back to the lifted code.
  {
    const bool r8ok = t.gpr[8].u32x[0] == 1u && t.gpr[8].u32x[1] == 1u && t.gpr[8].u32x[2] == 1u &&
                      t.gpr[8].u32x[3] == 1u;
    const u32 r9o = t.gpr[9].u32x[0] | t.gpr[9].u32x[1] | t.gpr[9].u32x[2] | t.gpr[9].u32x[3];
    const u32 r10o = t.gpr[10].u32x[0] | t.gpr[10].u32x[1] | t.gpr[10].u32x[2] | t.gpr[10].u32x[3];
    if (!r8ok || r9o || r10o) {
      const unsigned long long n = g_r8nz.fetch_add(1, std::memory_order_relaxed) + 1;
      const unsigned long long a = g_argdecl.fetch_add(1, std::memory_order_relaxed) + 1;
      if (a <= 8)
        LOG_W("jq", "argdecl #%llu: PushJob2 unexpected r8..r10: r8 %08x %08x %08x %08x r9o %08x r10o %08x (r8nz %llu)",
              a, t.gpr[8].u32x[3], t.gpr[8].u32x[2], t.gpr[8].u32x[1], t.gpr[8].u32x[0], r9o, r10o, n);
      return false;
    }
  }
  auto arg_bad = [&]() {
    const unsigned long long n = g_argdecl.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8)
      LOG_I("jq", "argdecl #%llu %s: r3=%08x:%08x job_ls=%05x size=%u tag=%u dma=%u", n, t.name.c_str(), eah, eal, job_ls,
            size, tag, dma_tag);
    return false;
  };
  if (eah != 0u || eal < 0x10000u || (eal & 127u) != 0u) return arg_bad();
  if (job_ls == 0u || (job_ls & 15u) != 0u || job_ls + kDescSize > kLsSize) return arg_bad();
  if (size != kDescSize) return arg_bad();
  if (tag > 15u || dma_tag > 31u) return arg_bad();
  int r = submit_desc(t.ls + job_ls, size);
  if (r == 2) {
    for (int k = 0; k < 64; ++k) pause_();
    r = submit_desc(t.ls + job_ls, size);
    if (r == 2 && wait_until(g_cfg.depth, 500u)) r = submit_desc(t.ls + job_ls, size);
  }
  if (r == 1) {
    set_pref(t, 3, 0u);
    t.pc = pref(t, 0) & 0x3fffc;
    return true;
  }
  if (r == 2) {
    set_pref(t, 3, kSpinWait);
    t.pc = pref(t, 0) & 0x3fffc;
    return true;
  }
  return false;
}

bool trysync_hook(Thread& t) {
  const int mode = native_enabled();
  if (mode <= 0) return false;
  if (g_outstanding.load(std::memory_order_acquire) > 0) {
    if (!wait_drained(4000u)) {
      g_trysync_eagain.fetch_add(1, std::memory_order_relaxed);
      set_pref(t, 3, kSpinWait);
      t.pc = pref(t, 0) & 0x3fffc;
      return true;
    }
  }
  return false;
}

bool worker_pc_hook(Thread& t) {
  Worker* w = static_cast<Worker*>(t_worker);
  if (!w) return false;
  if (w->holding && (t.pc == w->alloc_ret || t.pc == kAllocReturnLs)) alloc_done(*w);
  if (t.pc == kAllocGateLs) {
    if (code_words_ok(t, kAllocGateLs, kAllocGateBytes, 4)) alloc_gate(*w, t);
    return false;
  }
  return false;
}

// ---- capture diagnostics ----
bool capture_on() {
  static const bool on = std::getenv("ACVD_JQ_CAPTURE") != nullptr;
  return on;
}

void capture_entry(Thread& t) {
  if (!capture_on()) return;
  if (t.pc != kSlotA && t.pc != kSlotB) return;
  static std::atomic<int> n{0};
  const int k = n.fetch_add(1);
  if (k >= 6) return;
  LOG_I("jqcap", "entry #%d %s pc=%05x r0=%05x r1=%05x r3=%05x r4=%05x r5=%05x r6=%05x r7=%05x group=%s", k,
        t.name.c_str(), t.pc, pref(t, 0), pref(t, 1), pref(t, 3), pref(t, 4), pref(t, 5), pref(t, 6), pref(t, 7),
        t.group ? t.group->name.c_str() : "-");
  const u32 ctx = pref(t, 3), desc = pref(t, 4), sp = pref(t, 1);
  if (ctx + 0x40 <= kLsSize) LOG_I("jqcap", " ctx@%05x: %s", ctx, hexline(t.ls + ctx, 0x40).c_str());
  if (desc + 0x100 <= kLsSize) {
    for (u32 row = 0; row < 0x100; row += 0x40)
      LOG_I("jqcap", " desc@%05x+%02x: %s", desc, row, hexline(t.ls + desc + row, 0x40).c_str());
  }
  if (sp >= 0x80 && sp <= kLsSize) LOG_I("jqcap", " stack@%05x..: %s", sp, hexline(t.ls + sp - 0x80, 0x80).c_str());
  LOG_I("jqcap", " LS 7c00+ac40: %s", hexline(t.ls + kSlotA + 0xac40, 0xc0).c_str());
  LOG_I("jqcap", " LS 12840..: %s", hexline(t.ls + 0x12840, 0xc0).c_str());
  LOG_I("jqcap", " LS 342c0..: %s", hexline(t.ls + 0x342c0, 0x80).c_str());
}

void capture_push(Thread& t) {
  if (!capture_on()) return;
  static std::atomic<int> n{0};
  if (n.fetch_add(1) >= 4) return;
  const u32 eah = pref(t, 3), eal = t.gpr[3].u32x[2];
  const u32 job_ls = pref(t, 4), size = pref(t, 5), tag = pref(t, 6), dma_tag = pref(t, 7);
  LOG_I("jqcap", "push %s: r3=%08x:%08x job_ls=%05x size=%u tag=%u dma=%u r8=%08x %08x %08x %08x r0=%05x",
        t.name.c_str(), eah, eal, job_ls, size, tag, dma_tag, t.gpr[8].u32x[3], t.gpr[8].u32x[2], t.gpr[8].u32x[1],
        t.gpr[8].u32x[0], pref(t, 0));
  if (job_ls + kDescSize <= kLsSize) log_desc("jqcap push", t.ls + job_ls, size);
}

void diag_spu_entry(Thread& t) {
  static const bool on = std::getenv("ACVD_JQ_SPUCAP") != nullptr;
  if (!on || !native_active() || worker_active()) return;
  if (t.pc != kSlotA && t.pc != kSlotB) return;
  const unsigned long long n = g_spu_jobs.fetch_add(1, std::memory_order_relaxed);
  if (n >= 6) return;
  LOG_I("jq", "spu entry #%llu %s pc=%05x r0=%05x r1=%05x r3=%05x r4=%05x r5=%05x r6=%05x r7=%05x", n,
        t.name.c_str(), t.pc, pref(t, 0), pref(t, 1), pref(t, 3), pref(t, 4), pref(t, 5), pref(t, 6), pref(t, 7));
  const u32 ctx = pref(t, 3), desc = pref(t, 4);
  if (ctx + 0x30 <= kLsSize) {
    const u8* c = t.ls + ctx;
    LOG_I("jq", "  ctx: io=%08x f14=%08x numio=%08x obuf=%08x sbuf=%08x f24=%08x f28=%08x f2c=%08x",
          be32(c), be32(c + 0x14), be32(c + 0x18), be32(c + 0x1c), be32(c + 0x20), be32(c + 0x24), be32(c + 0x28),
          be32(c + 0x2c));
  }
  if (desc + kDescSize <= kLsSize) log_desc("spu desc", t.ls + desc, kDescSize);
}

// ---- self-test ----
int selftest(const std::string& eboot, u64 job_offset) {
  std::ifstream f(eboot, std::ios::binary);
  if (!f) {
    std::printf("cannot open %s\n", eboot.c_str());
    return 2;
  }
  std::vector<u8> job(kJobFileSize);
  f.seekg(std::streamoff(job_offset));
  f.read(reinterpret_cast<char*>(job.data()), std::streamsize(job.size()));
  if (!f) {
    std::printf("cannot read job image at 0x%llx\n", (unsigned long long)job_offset);
    return 2;
  }
  // Descriptor validation cases.
  u8 d[kDescSize];
  std::memset(d, 0, sizeof d);
  put_be32(d + 0x04, kJobEa);
  d[0x08] = u8((0xaca0u >> 4) >> 8);
  d[0x09] = u8((0xaca0u >> 4) & 0xff);
  d[0x0a] = 0;
  d[0x0b] = 8;
  put_be32(d + 0x14, 256);
  d[0x1c] = 0x02;
  d[0x1d] = 0x00;
  d[0x1e] = 0x00;
  d[0x1f] = 0x10;
  put_be32(d + 0x30, 64);
  put_be32(d + 0x34, 0x20000);
  JobInfo ji;
  if (!desc_ok(d, &ji)) {
    std::printf("jq selftest: valid synthetic descriptor rejected\n");
    return 1;
  }
  u8 bad[kDescSize];
  std::memcpy(bad, d, sizeof d);
  put_be32(bad + 0x34, 0x20004);
  if (desc_ok(bad, &ji)) {
    std::printf("jq selftest: unaligned >=16 B input accepted\n");
    return 1;
  }
  std::memcpy(bad, d, sizeof d);
  put_be32(bad + 0x04, kJobEa + 0x100);
  if (desc_ok(bad, &ji)) {
    std::printf("jq selftest: wrong binary EA accepted\n");
    return 1;
  }
  std::printf("jq selftest: descriptor validation ok (top=0x%x s_ls=0x%x)\n", ji.top, ji.s_ls);
  {
    u8 small_ok[kDescSize];
    std::memcpy(small_ok, d, sizeof d);
    put_be32(small_ok + 0x30, 4);
    put_be32(small_ok + 0x34, 0x20004);
    if (!desc_ok(small_ok, &ji)) {
      std::printf("jq selftest: naturally aligned small input rejected\n");
      return 1;
    }
    put_be32(small_ok + 0x34, 0x20002);
    if (desc_ok(small_ok, &ji)) {
      std::printf("jq selftest: misaligned small input accepted\n");
      return 1;
    }
  }
  // Staging check needs guest memory for the input list.
  if (!vm::init()) {
    std::printf("jq selftest: vm init failed\n");
    return 1;
  }
  vm::commit(0x20000, 0x1000);
  u8* g = ppu::mem();
  for (u32 i = 0; i < 64; ++i) g[0x20000 + i] = u8(0xa0 + i);
  void* mem = _aligned_malloc(sizeof(Thread), 64);
  Thread* t = new (mem) Thread();
  std::memset(t->ls, 0, sizeof t->ls);
  std::memcpy(t->ls + kSlotA, job.data(), std::min<size_t>(job.size(), kLsSize - kSlotA));
  std::memset(t->gpr, 0x5a, sizeof t->gpr);
  if (!stage_job(*t, d, ji)) {
    std::printf("jq selftest: staging failed\n");
    return 1;
  }
  bool ok = true;
  const u8* c = t->ls + kCtxLs;
  ok &= be32(c + 0x00) == kIoLs;
  ok &= be32(c + 0x14) == 0x20007a10u;
  ok &= be32(c + 0x18) == (1u << 16);
  ok &= be32(c + 0x1c) == kIoLs + 256;
  ok &= be32(c + 0x20) == kIoLs + 256;
  ok &= std::memcmp(t->ls + kIoLs, g + 0x20000, 64) == 0;
  ok &= std::memcmp(t->ls + kDescLs, d, kDescSize) == 0;
  const u32 sp = kIoLs + 256 + 0x100 + 0x2000 - 0x60;
  ok &= pref(*t, 0) == kRetLs;
  ok &= pref(*t, 1) == sp;
  ok &= t->gpr[1].u32x[2] == sp - (kIoLs + 256 + 0x100);
  ok &= pref(*t, 3) == kCtxLs;
  ok &= pref(*t, 4) == kDescLs;
  ok &= t->pc == kSlotA;
  if (!ok) {
    std::printf("jq selftest: staging mismatch (sp=%05x r1=%05x r1lo=%05x ctx=%05x io=%08x)\n", sp, pref(*t, 1),
                t->gpr[1].u32x[2], pref(*t, 3), be32(c));
    return 1;
  }
  std::printf("jq selftest: staging ok\n");
  return 0;
}

void summary() {
  static std::atomic<bool> done{false};
  if (done.exchange(true)) return;
  // Drain in-flight jobs before auditing so push == done at a clean stop (report loudly if stuck).
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
  while (g_outstanding.load(std::memory_order_acquire) != 0 && std::chrono::steady_clock::now() < deadline) yield_();
  const unsigned long long outstanding = g_outstanding.load(std::memory_order_relaxed);
  if (outstanding != 0) g_invalid.store(true, std::memory_order_relaxed);
  const unsigned long long failed = g_failed.load(std::memory_order_relaxed);
  const bool bad = failed != 0 || g_invalid.load(std::memory_order_relaxed);
  const char* fmt = "summary: push %llu done %llu declined %llu argdecl %llu failed %llu full %llu gate %llu adone %llu "
                    "trysync_eagain %llu spujobs %llu r8nz %llu outstanding %llu%s";
  if (bad)
    LOG_E("jq", fmt, (unsigned long long)g_push.load(std::memory_order_relaxed),
          (unsigned long long)g_done.load(std::memory_order_relaxed),
          (unsigned long long)g_declined.load(std::memory_order_relaxed),
          (unsigned long long)g_argdecl.load(std::memory_order_relaxed), failed,
          (unsigned long long)g_full.load(std::memory_order_relaxed),
          (unsigned long long)g_gate.load(std::memory_order_relaxed),
          (unsigned long long)g_alloc_done.load(std::memory_order_relaxed),
          (unsigned long long)g_trysync_eagain.load(std::memory_order_relaxed),
          (unsigned long long)g_spu_jobs.load(std::memory_order_relaxed),
          (unsigned long long)g_r8nz.load(std::memory_order_relaxed), outstanding, " (INVALID RUN)");
  else
    LOG_I("jq", fmt, (unsigned long long)g_push.load(std::memory_order_relaxed),
          (unsigned long long)g_done.load(std::memory_order_relaxed),
          (unsigned long long)g_declined.load(std::memory_order_relaxed),
          (unsigned long long)g_argdecl.load(std::memory_order_relaxed), failed,
          (unsigned long long)g_full.load(std::memory_order_relaxed),
          (unsigned long long)g_gate.load(std::memory_order_relaxed),
          (unsigned long long)g_alloc_done.load(std::memory_order_relaxed),
          (unsigned long long)g_trysync_eagain.load(std::memory_order_relaxed),
          (unsigned long long)g_spu_jobs.load(std::memory_order_relaxed),
          (unsigned long long)g_r8nz.load(std::memory_order_relaxed), outstanding, "");
}

}  // namespace rt::spu::jq
