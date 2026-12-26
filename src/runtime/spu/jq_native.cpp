#include "runtime/spu/jq_native.h"

#include <windows.h>
#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "runtime/log.h"
#include "runtime/ppu_runtime.h"
#include "runtime/ab_switch.h"
#include "runtime/spu/edge_native.h"

namespace rt::lv2 {
void spu_dump();  // lv2/spu.cpp
}

namespace rt::spu::jq {
namespace {

// The job binary in guest memory and where its pieces go in LS (slot A of the policy module).
constexpr u32 kBinEa = 0x01b7fc00, kBinSize = 0xaca0, kBinLs = 0x7c00;
constexpr u32 kCtxLs = 0x68d0, kIoLs = 0x12900, kDescLs = 0x3f000, kLimitLs = 0x3ef00;
constexpr u32 kReturnLs = 0x3ff00;  // the job's link register: the run ends when it gets there
constexpr u32 kAllocPc = 0x9b28;    // the job's output ring transaction (entry)
constexpr u32 kEagain = 0x80410a01;
constexpr u32 kPushCode[] = {0x327f9500u, 0x00200000u, 0x04000382u, 0x3fe0040au};
constexpr u32 kRing = 4096;  // descriptors queued at once (a power of two)
constexpr int kDepth = 40;   // jobs in flight before a push is answered "full"; the game flushes
                             // to the RSX only then (the real queue reaches ~43 in flight)

u32 be32(const u8* p) { return __builtin_bswap32(*reinterpret_cast<const u32*>(p)); }
u32 be16(const u8* p) { return u32(p[0]) << 8 | p[1]; }
void put32(u8* p, u32 v) { *reinterpret_cast<u32*>(p) = __builtin_bswap32(v); }

// A job being run: its SPU thread state (local store, registers) and where it stands.
struct Job {
  std::unique_ptr<Thread> t;
  void* code_cache = nullptr;
  u32 seq = 0;
  u32 alloc_return = 0;  // while in the ring transaction: where it returns to
};

struct Runner {
  int threads = 0, window = 0;
  SRWLOCK mu = SRWLOCK_INIT;
  CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
  u8 ring[kRing][256];
  u8 fin[kRing] = {};
  u32 head = 0, tail = 0, base = 0;  // under mu: next to push, next to start, oldest unfinished
  int sleepers = 0;                  // under mu
  std::atomic<int> outstanding{0};
  // For the STALL snapshot: what each runner thread is doing (0 asleep or idle, 1 running a job, 2 waiting
  // for its ring turn), its job's sequence number and its thread (the pc is read without a lock).
  std::atomic<u32> w_state[8] = {}, w_seq[8] = {};
  std::atomic<const Thread*> w_thread[8] = {};
  // The ring transactions are made one at a time and in push order.
  SRWLOCK alloc_mu = SRWLOCK_INIT;
  u8 alloc_done[kRing] = {};  // under alloc_mu
  std::atomic<u32> alloc_next{0};
  std::atomic<bool> alloc_busy{false};
  // Jobs set aside at the ring transaction because an earlier job has not made its own yet
  // (ACVD_JQ_PARK=0 turns it off): by sequence number. The thread that passes the turn on picks the next one up.
  std::atomic<Job*> parked[kRing] = {};
  std::vector<Job*> free_jobs;  // under mu; the last used first (warm in the cache)
  std::atomic<u64> set_aside{0};
  // Statistics.
  std::atomic<u64> done{0}, failed{0};
  u64 full = 0, declined = 0;  // kernel 0 only
  bool verify = false;         // ACVD_JQ_VERIFY: every Nth job also runs without the native Edge hooks
  u32 verify_every = 1;
  std::atomic<u64> v_checked{0}, v_differ{0}, v_skipped{0};
};
Runner* g = nullptr;

bool desc_ok(const u8* d, u32* top) {
  if (be32(d) != 0 || (be32(d + 4) & ~1u) != kBinEa || be16(d + 8) << 4 != kBinSize) return false;
  const u32 list = be16(d + 10);
  if (list > 0x40 || (list & 7)) return false;
  if (be32(d + 12) != 0 || be32(d + 24) != 0 || be32(d + 36) != 0) return false;  // eaHighInput, out, cache
  const u32 io = be32(d + 20), stack = be16(d + 28) << 4, scratch = be16(d + 30) << 4;
  if ((io & 127) || io > 0x20000 || scratch > 0x30000) return false;
  const u32 t = kIoLs + io + scratch + (stack ? stack : 0x2000);
  if (t > kLimitLs) return false;
  u32 used = 0;
  for (u32 i = 0; i < list; i += 8) {
    const u32 sz = be32(d + 0x30 + i) & 0x7fff, ea = be32(d + 0x34 + i);
    if (!sz) continue;
    if (ea < 0x10000 || ea > 0xe0000000 || (sz >= 16 && (ea & 15))) return false;
    used = (((used + 15) & ~15u) + (ea & 15) + sz + 15) & ~15u;
  }
  if (used > io) return false;
  *top = t;
  return true;
}

// The calling job's turn at the output ring: waits for the jobs pushed before it.
void alloc_enter(u32 seq) {
  u32 spins = 0;
  while (s32(seq - g->alloc_next.load(std::memory_order_acquire)) > 0) {
    if (++spins < 4000) _mm_pause();
    else SwitchToThread();
  }
  while (g->alloc_busy.exchange(true, std::memory_order_acquire)) SwitchToThread();
}

// Job `seq` has made its transaction, or ended without one: move the turn past it.
void alloc_pass(u32 seq) {
  AcquireSRWLockExclusive(&g->alloc_mu);
  u32 next = g->alloc_next.load(std::memory_order_relaxed);
  if (s32(seq - next) >= 0) {
    g->alloc_done[seq % kRing] = 1;
    while (g->alloc_done[next % kRing]) g->alloc_done[next++ % kRing] = 0;
    g->alloc_next.store(next, std::memory_order_seq_cst);  // before the look at `parked` (claim)
  }
  ReleaseSRWLockExclusive(&g->alloc_mu);
}

thread_local int t_widx = -1;  // this runner thread's index (for the snapshot's states)

// Stages the job of descriptor `d` in the thread's local store.
bool begin_job(Thread& t, const u8* d) {
  u32 top = 0;
  if (!desc_ok(d, &top)) return false;
  const u32 list = be16(d + 10), io = be32(d + 20), s_ls = kIoLs + io;
  std::memcpy(t.ls + kDescLs, d, 256);
  // The input DMA list, as the MFC does it: each element at the running LSA with the low four
  // bits of its EA.
  u32 lsa = kIoLs;
  for (u32 i = 0; i < list; i += 8) {
    const u32 sz = be32(d + 0x30 + i) & 0x7fff, ea = be32(d + 0x34 + i);
    if (!sz) continue;
    std::memcpy(t.ls + (lsa | (ea & 15)), ppu::mem() + ea, sz);
    lsa += (sz + 15) & ~15u;
  }
  u8* c = t.ls + kCtxLs;
  std::memset(c, 0, 0x30);
  put32(c + 0x00, kIoLs);
  put32(c + 0x14, 0x20007a10);
  put32(c + 0x18, (list / 8) << 16);  // numIoBuffer
  put32(c + 0x1c, s_ls);              // oBuffer
  put32(c + 0x20, s_ls);              // sBuffer
  const u32 sp = top - 0x60;
  std::memset(t.ls + sp, 0, 0x60);
  std::memset(t.gpr, 0, sizeof t.gpr);
  t.gpr[0].u32x[3] = kReturnLs;
  t.gpr[1].u32x[3] = sp;
  t.gpr[1].u32x[2] = sp - (s_ls + (be16(d + 30) << 4));
  t.gpr[3].u32x[3] = kCtxLs;
  t.gpr[4].u32x[3] = kDescLs;
  t.pc = kBinLs;
  t.skin_lazy = 1;  // step() checks every chunk: SkinVertexes may leave normals and tangents for later
  t.skin_pend = 0;
  return true;
}

bool turn_soon(u32 seq) {  // about 4 us: most waits are shorter, and setting a job aside costs cache misses
  for (int i = 0; i < 100; ++i) {
    if (s32(seq - g->alloc_next.load(std::memory_order_acquire)) <= 0) return true;
    _mm_pause();
  }
  return false;
}

// Runs a staged job to its end. False (only with may_park): it stands before its ring transaction and
// an earlier job has not made its own yet; nothing of the transaction has run.
bool run_steps(Thread& t, u32 seq, u32& alloc_return, bool ref, bool may_park) {
  u64 ref_steps = 0;
  while (t.pc != kReturnLs) {
    if (ref) {
      if (t.vmismatch || ++ref_steps > 3000000) {  // a replay that went another way must not hang the ring
        t.vmismatch += 1000;
        break;
      }
    } else if (t.pc == kAllocPc && !alloc_return) {
      if (may_park && !turn_soon(seq)) return false;
      if (t_widx >= 0) g->w_state[t_widx].store(2, std::memory_order_relaxed);
      alloc_enter(seq);
      if (t_widx >= 0) g->w_state[t_widx].store(1, std::memory_order_relaxed);
      alloc_return = t.gpr[0].u32x[3] & 0x3fffc;
    } else if (alloc_return && t.pc == alloc_return) {
      alloc_return = 0;
      g->alloc_busy.store(false, std::memory_order_release);
      alloc_pass(seq);
    }
    if (!step(t)) {
      if (g->failed.fetch_add(1) < 8) LOG_E("jq", "native job %u stopped at pc %05x", seq, t.pc);
      break;
    }
  }
  if (ref) return true;
  if (alloc_return) g->alloc_busy.store(false, std::memory_order_release);
  alloc_return = 0;
  alloc_pass(seq);  // a job that made no transaction gives up its turn here
  return true;
}

void run_job(Thread& t, const u8* d, u32 seq, bool ref = false) {
  u32 alloc_return = 0;
  if (begin_job(t, d)) run_steps(t, seq, alloc_return, ref, false);
}

// Jobs may start this far ahead of the oldest unfinished one: enough for every thread to have
// something else to do while its jobs wait for their turn.
bool park() { return !g->verify && ab::park_on(); }
u32 window() { return u32(park() ? 3 * g->threads : g->window); }

// The set-aside job whose turn it is, if any; the caller must run it. Never missed: whoever makes
// it true that a set-aside job has the turn (alloc_pass, or the worker that sets it aside) looks here
// afterwards.
Job* claim() {
  std::atomic<Job*>& p = g->parked[g->alloc_next.load(std::memory_order_seq_cst) % kRing];
  return p.load(std::memory_order_seq_cst) ? p.exchange(nullptr, std::memory_order_seq_cst) : nullptr;
}

Job* new_job(u32 index) {
  Job* j = new Job;
  j->t = std::make_unique<Thread>();
  j->t->name = ac4::strprintf("acvd_jq%u", index);
  std::memset(j->t->ls, 0, sizeof j->t->ls);
  std::memcpy(j->t->ls + kBinLs, ppu::mem() + kBinEa, kBinSize);
  j->t->dcache.reset(new Thread::CacheEnt[kLsSize / 4]());
  j->code_cache = edge::new_code_cache();
  return j;
}

// The self-check: after a normal run (which recorded its DMA writes and atomic commands), the same
// job runs again from the same local store without the native Edge hooks, replaying the atomic
// results and writing nothing; the two sets of writes must be equal.
void verify_job(Thread& real, Thread& ref, const u8* saved_ls, const u8* d, u32 seq) {
  ref.vmode = 2;
  ref.no_native = true;
  ref.vputs.clear();
  ref.vatoms = real.vatoms;
  ref.vgets = real.vgets;
  ref.vgnext = 0;
  ref.vnext = 0;
  ref.vmismatch = 0;
  std::memcpy(ref.ls, saved_ls, sizeof ref.ls);
  run_job(ref, d, seq, true);
  const bool ok_len = real.vputs.size() == ref.vputs.size();
  size_t bad_at = size_t(-1), bad_byte = 0;
  for (size_t i = 0; i < std::min(real.vputs.size(), ref.vputs.size()) && bad_at == size_t(-1); ++i) {
    const auto &a = real.vputs[i], &b = ref.vputs[i];
    if (a.ea != b.ea || a.data.size() != b.data.size()) {
      bad_at = i;
      continue;
    }
    if (std::memcmp(a.data.data(), b.data.data(), a.data.size()) != 0) {
      bad_at = i;
      while (a.data[bad_byte] == b.data[bad_byte]) ++bad_byte;
    }
  }
  const bool replay_ok = ref.vmismatch == 0 && ref.vnext == real.vatoms.size() && ref.vgnext == real.vgets.size();
  g->v_checked.fetch_add(1, std::memory_order_relaxed);
  if (ok_len && bad_at == size_t(-1) && replay_ok) return;
  if (g->v_differ.fetch_add(1) < 12) {
    if (bad_at != size_t(-1)) {
      const auto &a = real.vputs[bad_at], &b = ref.vputs[bad_at];
      LOG_E("jq", "VERIFY: job %u differs: write %zu of %zu/%zu: ea %08x/%08x size %zu/%zu, first different byte %zu (%02x vs %02x); desc %02x%02x%02x%02x", seq,
            bad_at, real.vputs.size(), ref.vputs.size(), a.ea, b.ea, a.data.size(), b.data.size(), bad_byte,
            bad_byte < a.data.size() ? a.data[bad_byte] : 0, bad_byte < b.data.size() ? b.data[bad_byte] : 0, d[0x30], d[0x31], d[0x32], d[0x33]);
    } else {
      LOG_E("jq", "VERIFY: job %u differs: %zu writes (native) against %zu (SPU code); atomic commands %zu, replayed %zu, reads %zu, replayed %zu, mismatches %u", seq,
            real.vputs.size(), ref.vputs.size(), real.vatoms.size(), ref.vnext, real.vgets.size(), ref.vgnext, ref.vmismatch);
    }
    for (const Thread* th : {&real, &ref}) {  // the last MFC commands of each run
      std::string ring;
      for (u32 k = 6; k > 0; --k) {
        const auto& m = th->mfc_ring[(th->mfc_ring_pos - k) & 15];
        ring += ac4::strprintf(" [%02x lsa %05x ea %08x size %x]", m.cmd, m.lsa, m.ea, m.size);
      }
      LOG_E("jq", "VERIFY:   %s last commands:%s", th == &real ? "native" : "SPU code", ring.c_str());
    }
  }
}

// Waits for the next queued job and takes it; its descriptor goes to `d`.
Job* next_job(u8* d) {
  AcquireSRWLockExclusive(&g->mu);
  // A job starts only within the window of the oldest unfinished one: the RSX draws in push
  // order, so jobs that run far ahead of a preempted one could fill the ring with output it
  // cannot reach yet.
  g->w_state[t_widx].store(0, std::memory_order_relaxed);
  while (g->head == g->tail || g->tail - g->base >= window()) {
    ++g->sleepers;
    SleepConditionVariableSRW(&g->cv, &g->mu, INFINITE, 0);
    --g->sleepers;
  }
  const u32 seq = g->tail++;
  std::memcpy(d, g->ring[seq % kRing], 256);
  Job* j = g->free_jobs.back();  // there are as many as the largest window
  g->free_jobs.pop_back();
  ReleaseSRWLockExclusive(&g->mu);
  j->seq = seq;
  j->alloc_return = 0;
  return j;
}

DWORD WINAPI worker(LPVOID arg) {
  _mm_setcsr(_mm_getcsr() | 0xE040);  // SPU float mode (spu_interp.cpp)
  t_widx = int(reinterpret_cast<uintptr_t>(arg) & 7);
  std::unique_ptr<Thread> ref;  // the self-check's reference thread and the local store it starts from
  std::unique_ptr<u8[]> saved;
  if (g->verify) {
    ref = std::make_unique<Thread>();
    ref->name = ac4::strprintf("acvd_jq%dref", t_widx);
    std::memset(ref->ls, 0, sizeof ref->ls);
    ref->dcache.reset(new Thread::CacheEnt[kLsSize / 4]());
    saved.reset(new u8[sizeof ref->ls]);
  }
  u8 d[256];
  for (;;) {
    Job* j = claim();
    const bool resumed = j != nullptr;
    if (!j) j = next_job(d);
    Thread* const t = j->t.get();
    const u32 seq = j->seq;
    edge::bind_code_cache(j->code_cache);
    g->w_thread[t_widx].store(t, std::memory_order_relaxed);
    g->w_seq[t_widx].store(seq, std::memory_order_relaxed);
    g->w_state[t_widx].store(1, std::memory_order_relaxed);
    if (g->verify && seq % g->verify_every == 0) {
      std::memcpy(saved.get(), t->ls, sizeof t->ls);
      t->vmode = 1;
      t->vputs.clear();
      t->vatoms.clear();
      t->vgets.clear();
      run_job(*t, d, seq);
      t->vmode = 0;
      verify_job(*t, *ref, saved.get(), d, seq);
    } else {
      if (!resumed && !begin_job(*t, d)) {
        alloc_pass(seq);
      } else if (!run_steps(*t, seq, j->alloc_return, false, park())) {
        g->set_aside.fetch_add(1, std::memory_order_relaxed);
        g->parked[seq % kRing].store(j, std::memory_order_seq_cst);  // from here on it is another thread's, too
        continue;  // claim() looks again: the turn may have come in between
      }
    }
    g->done.fetch_add(1, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g->mu);
    g->fin[seq % kRing] = 1;
    const u32 base0 = g->base;
    while (g->base != g->tail && g->fin[g->base % kRing]) g->fin[g->base++ % kRing] = 0;
    g->free_jobs.push_back(j);
    if (g->base != base0 && g->sleepers) WakeAllConditionVariable(&g->cv);
    ReleaseSRWLockExclusive(&g->mu);
    g->outstanding.fetch_sub(1, std::memory_order_release);
  }
}

// The state of the queue, the runner threads and the SPU threads, logged when jobs stop finishing
// (passive: reads only; the reads are racy on purpose).
void stall_snapshot(int quiet_ticks) {
  int parked = 0;
  for (const auto& p : g->parked) parked += p.load(std::memory_order_relaxed) != nullptr;
  LOG_I("jq", "STALL snapshot (%.1f s without a finished job): pushed %u, started %u, oldest unfinished %u, next ring turn %u, ring transaction %s, "
              "set aside %d, outstanding %d, start window %d, threads asleep %d, done %llu, failed %llu, full answers %llu",
        quiet_ticks * 0.5, g->head, g->tail, g->base, g->alloc_next.load(), g->alloc_busy.load() ? "in progress" : "free", parked, g->outstanding.load(),
        int(window()), g->sleepers, (unsigned long long)g->done.load(), (unsigned long long)g->failed.load(), (unsigned long long)g->full);
  static const char* const kState[] = {"asleep or idle", "running a job", "waiting for its ring turn"};
  for (int i = 0; i < g->threads && i < 8; ++i) {
    const Thread* w = g->w_thread[i].load(std::memory_order_relaxed);
    const u32 st = g->w_state[i].load(std::memory_order_relaxed);
    LOG_I("jq", "  runner %d: %s, job %u, pc 0x%05x, %llu steps", i, kState[st > 2 ? 0 : st], g->w_seq[i].load(std::memory_order_relaxed),
          w ? w->pc : 0u, (unsigned long long)(w ? w->steps : 0ull));
  }
  rt::log_force_verbose(true);
  rt::lv2::spu_dump();  // every SPU thread: pc, blocked channel, rates; the SPURS kernels' state
  rt::log_force_verbose(false);
}

// Logs the job rate every 5 s, and jobs that stop finishing.
DWORD WINAPI watch(LPVOID) {
  u64 last = 0, logged = 0;
  for (int tick = 1, quiet = 0;; ++tick) {
    Sleep(500);
    const u64 done = g->done.load();
    const int out = g->outstanding.load();
    quiet = (done == last && out) ? quiet + 1 : 0;
    last = done;
    if (quiet == 6) {
      LOG_E("jq", "STALL: %d jobs outstanding, none finished for 3 s (next ring turn %u, oldest %u, started %u, pushed %u)", out,
            g->alloc_next.load(), g->base, g->tail, g->head);
      stall_snapshot(quiet);
    }
    if (quiet == 40) stall_snapshot(quiet);  // 20 s: has anything moved since
    if (tick % 10 == 0 && done != logged) {
      LOG_I("jq", "native jobs: %.0f/s, failed %llu, declined %llu, full answers %llu, set aside %.0f/s", double(done - logged) / 5.0,
            (unsigned long long)g->failed.load(), (unsigned long long)g->declined, (unsigned long long)g->full, double(g->set_aside.exchange(0)) / 5.0);
      if (g->verify)
        LOG_I("jq", "VERIFY: %llu jobs checked against the SPU code, %llu differ", (unsigned long long)g->v_checked.load(),
              (unsigned long long)g->v_differ.load());
      logged = done;
    }
  }
}

bool start() {
  const char* e = std::getenv("ACVD_JQ_NATIVE");
  const int n = e ? std::min(std::atoi(e), 8) : 4;
  if (n <= 0) return false;
  g = new Runner;
  g->threads = n;
  g->window = 2 * n;
  if (const char* v = std::getenv("ACVD_JQ_VERIFY"); v && std::atoi(v) > 0) {
    g->verify = true;
    g->verify_every = u32(std::atoi(v));
  }
  for (int i = 0; i < 3 * n; ++i) g->free_jobs.push_back(new_job(u32(i)));
  for (int i = 0; i < n; ++i)
    CloseHandle(CreateThread(nullptr, 16u << 20, worker, reinterpret_cast<LPVOID>(uintptr_t(i)),
                             STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
  CloseHandle(CreateThread(nullptr, 0, watch, nullptr, 0, nullptr));
  LOG_I("jq", "native Edge job runner: %d threads (ACVD_JQ_NATIVE=0 turns it off)", n);
  if (g->verify)
    LOG_W("jq", "VERIFY on (ACVD_JQ_VERIFY=%u): every %u. job also runs without the native Edge hooks and the DMA writes are compared; slower",
          g->verify_every, g->verify_every);
  return true;
}

void ret(Thread& t, u32 value) {
  for (int i = 0; i < 4; ++i) t.gpr[3].u32x[i] = value;
  t.pc = t.gpr[0].u32x[3] & 0x3fffc;
}

}  // namespace

bool push(Thread& t) {
  for (u32 i = 0; i < 4; ++i)
    if (be32(t.ls + kPushPc + 4 * i) != kPushCode[i]) return false;
  static const bool on = start();  // kernel 0 is the only pusher
  if (!on) return false;
  const u32 ls = t.gpr[4].u32x[3], size = t.gpr[5].u32x[3];
  u32 top = 0;
  if (size != 256 || ls > kLsSize - 256 || (ls & 15) || !desc_ok(t.ls + ls, &top)) {
    if (g->declined++ < 8) LOG_W("jq", "declined a push: size %u, LS %05x", size, ls);
    return false;
  }
  if (g->outstanding.load(std::memory_order_acquire) >= kDepth) {
    for (int k = 0; k < 4000 && g->outstanding.load(std::memory_order_acquire) >= kDepth; ++k) _mm_pause();
    if (g->outstanding.load(std::memory_order_acquire) >= kDepth) {
      ++g->full;
      ret(t, kEagain);
      return true;
    }
  }
  AcquireSRWLockExclusive(&g->mu);
  std::memcpy(g->ring[g->head % kRing], t.ls + ls, 256);
  ++g->head;
  g->outstanding.fetch_add(1, std::memory_order_release);
  if (g->sleepers) WakeConditionVariable(&g->cv);
  ReleaseSRWLockExclusive(&g->mu);
  ret(t, 0);
  return true;
}

bool native_active() { return g != nullptr; }

bool trysync_busy(Thread& t) {
  if (!g || !g->outstanding.load(std::memory_order_acquire)) return false;
  u32 spin = 16;
  for (int i = 0; i < 80; ++i) {
    for (u32 k = 0; k < spin; ++k) _mm_pause();
    if (!g->outstanding.load(std::memory_order_acquire)) return false;
    if (t.stop_request.load(std::memory_order_relaxed)) break;
    if (spin < 256) spin <<= 1;
    else if ((i & 7) == 7) SwitchToThread();
  }
  ret(t, kEagain);
  return true;
}

}  // namespace rt::spu::jq
