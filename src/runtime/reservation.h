// Striped locks over 128-byte guest memory lines. PPU stwcx/stdcx and the SPU lock-line commands
// (GETLLAR/PUTLLC/PUTLLUC) take the lock of the line they access, so an SPU's 128-byte conditional
// store and a PPU's conditional store to the same line cannot interleave.
//
// Line writes made under the lock also bump a global sequence number that SPUs waiting for a
// reservation-lost event sleep on, so they wake promptly instead of polling - but only when an SPU
// waits on a line of the written stripe (round 27: the DL manager kernel's try-lock loop made
// ~3 M conditional stores a second, each bumping the shared sequence and waking the three waiting
// job kernels for nothing). (Plain PPU stores do not bump it; waiters therefore also poll with a
// bounded timeout.)
#pragma once
#include <atomic>
#include <cstdlib>
#include <immintrin.h>

#include "common/bytes.h"

namespace rt::res {

constexpr u32 kStripes = 1024;
struct alignas(64) Stripe {
  std::atomic<u32> v{0};
  std::atomic<u32> waiters{0};  // SPUs waiting for a reservation loss on a line of this stripe
};
extern Stripe g_stripes[kStripes];
struct alignas(64) Seq {
  std::atomic<u32> v{0};
};
extern Seq g_seq;
extern std::atomic<u32> g_sleepers;  // waiters inside WaitOnAddress (only those need a wake call)

inline Stripe& stripe(u32 ea) { return g_stripes[(ea >> 7) & (kStripes - 1)]; }

class LineLock {
 public:
  explicit LineLock(u32 ea) : s_(stripe(ea)) {
    for (;;) {
      if (!s_.v.exchange(1, std::memory_order_acquire)) return;
      while (s_.v.load(std::memory_order_relaxed)) _mm_pause();
    }
  }
  ~LineLock() { s_.v.store(0, std::memory_order_release); }
  LineLock(const LineLock&) = delete;
  LineLock& operator=(const LineLock&) = delete;

 private:
  Stripe& s_;
};

// Wakes waiters: bumps the sequence that spinning/yielding waiters poll, and calls WakeByAddressAll
// only when one sleeps in WaitOnAddress. notify_slow() is for events other than line writes (signal
// notifications, stops): every waiter re-checks.
void notify_slow();
// After a write to the line at `ea` (made visible before the call): wakes waiters only if one waits
// on a line of its stripe. The fence orders the write before the waiter-count load (a waiter counts
// itself, then reads the sequence, then compares its line: one of the two sees the other).
inline void notify(u32 ea) {
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (stripe(ea).waiters.load(std::memory_order_relaxed)) notify_slow();
}
// The same after a write made by a locked read-modify-write (PUTLLC's and stwcx's compare-exchange): that
// instruction is already a full barrier, so no fence is needed.
inline void notify_after_rmw(u32 ea) {
  if (stripe(ea).waiters.load(std::memory_order_seq_cst)) notify_slow();
}
inline void notify_range(u32 ea, u32 size) {
  std::atomic_thread_fence(std::memory_order_seq_cst);
  for (u32 l = ea & ~127u; l < ea + size; l += 128)
    if (stripe(l).waiters.load(std::memory_order_relaxed)) {
      notify_slow();
      return;
    }
}
// Waiter protocol: watch_line(line) when the wait is for a reservation loss on `line` (else no
// call), then per pass: seq = sequence(), re-check the condition, wait(seq, timeout_us) unless
// satisfied; unwatch_line(line) at the end.
inline void watch_line(u32 line) { stripe(line).waiters.fetch_add(1, std::memory_order_seq_cst); }
inline void unwatch_line(u32 line) { stripe(line).waiters.fetch_sub(1, std::memory_order_relaxed); }
inline u32 sequence() { return g_seq.v.load(std::memory_order_seq_cst); }
void wait(u32 seq, u64 timeout_us);
// Logical processors this process may run on (its affinity mask; re-read about once a second):
// waiters spin and yield less where the threads they wait for need those processors.
u32 host_processors();

// Diagnostics (ACVD_SPU_PROF, round 27): the last atomic/DMA writer of each stripe's line, so an SPU
// woken by a reservation loss can say who changed its line. Value: (kind << 24) | (writer id & 0xffffff);
// kind 'S' SPU PUTLLC, 'U' SPU PUTLLUC, 'D' SPU DMA put, 'C' PPU stwcx/stdcx. Bumped seq in the high
// bits is not needed: a waiter compares the value before and after its wait.
extern bool g_writer_diag;
// Same value as g_writer_diag (set once from ACVD_SPU_PROF at startup, never changed), but as an
// inline variable so hot paths load it RIP-relative instead of through a GOT/refptr indirection.
inline bool g_writer_diag_fast = std::getenv("ACVD_SPU_PROF") != nullptr;
extern std::atomic<u32> g_line_writer[kStripes];
inline void note_writer(u32 ea, char kind, u32 id) {
  if (__builtin_expect(g_writer_diag, 0))
    g_line_writer[(ea >> 7) & (kStripes - 1)].store((u32(u8(kind)) << 24) | (id & 0xffffff), std::memory_order_relaxed);
}

// Diagnostics (--watch-lines): a ring of the atomic operations on watched address ranges, written
// to the log at shutdown. kind: 'C' PPU conditional store, 'G' GETLLAR, 'P' PUTLLC, 'U' PUTLLUC.
extern std::atomic<int> g_watch_ranges;
// Mirror of g_watch_ranges (0 unless watch_add ran at startup) with direct inline-variable access.
inline std::atomic<int> g_watch_ranges_fast{0};
bool watched_slow(u32 line);
inline bool watched(u32 ea) { return g_watch_ranges_fast.load(std::memory_order_relaxed) && watched_slow(ea & ~127u); }
void watch_add(u32 begin, u32 size);
// Records the doublewords that differ between `before` and `after` (128-byte line images; null
// images record no change list), with the operation's outcome.
void watch_record(char kind, u32 thread, u32 ea, bool ok, const u8* before, const u8* after);
void watch_dump(const std::string& path);  // writes the recorded operations to `path`

}  // namespace rt::res
