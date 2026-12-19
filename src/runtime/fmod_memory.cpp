// The game's FMOD memory callbacks for sample data (FMOD_MEMORY_SAMPLEDATA | SECONDARY, 0x400004)
// allocate from one heap of ~10 MB (Dantelion2 heap 4124). Sound banks are released by the game's
// MOMainThread, which polls for requests every 16.7 ms; the next scene's banks are loaded by the
// scene's own thread right after it asks for the release. On the console reading a bank from the
// disc took long enough for the release to run first. Here the files are read at once: leaving a
// sortie, the menu's banks were allocated while the sortie's 4.6 MB were still in the heap, the
// heap ran out (allocSize 29432 / 96824, MaxFree 27904 / 16096) and the game stopped with a
// Dantelion2 panic in MOFmodCallback.cpp(800) (runs 20261211-152758, -164541, -165405).
//
// Leaving a mission that wait does not help (run 20261212-132024: 8.8 MB of the mission's banks
// still held, no release in 3 s): main_thread loads the menu's banks before the mission's are
// released. So a sample-data allocation the heap cannot satisfy is served from runtime memory
// outside the game's heaps instead of panicking, and the game's release of such a block returns
// it there (the callbacks below see every allocation, reallocation and release of sample data).
//
// The first sample-data allocation after a quiet spell (a scene starting to load its banks)
// waits for the pending releases: at least 200 ms (several MOMainThread polls), and for as long as
// frees keep coming, up to 1 s. Allocations within a scene load are not delayed.
//
// The other FMOD memory (type 0: the pool of heap 4133, and the stream buffers) has no such
// fallback: runs of 36, 52 and 40 minutes ended in "FMOD callback memory allocation failed, HeapId
// 4133, allocSize 664, FreeSize 34176, MaxFree 508". The pool allocator (f_012adfa8) tries its own
// pool, then its parent allocator through a virtual call (0x012ae070); when that returns 0 and the
// call comes from one of the callbacks, the block is served from runtime memory as above (variant A,
// ACVD_FMOD_SPILL=0 turns it off). ACVD_FMOD_LOG=1 (variant B) logs, every 60 s, the callbacks'
// allocations, releases, live blocks and bytes by type and request size.
#include "runtime/fmod_memory.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "runtime/log.h"
#include "runtime/memory.h"

namespace rt {
namespace {

constexpr u32 kAlloc = 0x015054c0;    // (size, type, source) -> pointer; panics when the heap is full
constexpr u32 kRealloc = 0x01505130;  // (pointer, size, type, source) -> pointer
constexpr u32 kFree = 0x01504f80;     // (pointer, type, source)
constexpr u32 kSampleTypes = 0x500004;  // SAMPLEDATA, SECONDARY, XBOX360_PHYSICAL
// The sample-data heap's own calls inside the callbacks (virtual calls; see f_015054c0 and
// f_01505130): alloc(heap, size, align 2048) and realloc(heap, pointer, size, align 2048).
constexpr u32 kHeapAllocSite = 0x01505614;
constexpr u32 kHeapReallocSite = 0x0150527c;

constexpr u32 kPoolParentSite = 0x012ae070;   // f_012adfa8: the parent allocator's alloc (vtable slot 44)
constexpr u32 kStreamAllocSite = 0x015056e0;  // f_015054c0: the stream heaps' alloc (vtable slot 40)

bool spill_on() {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_FMOD_SPILL");
    return !(e && *e && std::atoi(e) == 0);
  }();
  return on;
}
bool log_on() {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_FMOD_LOG");
    return e && *e && std::atoi(e) != 0;
  }();
  return on;
}
thread_local int t_in_callback = 0;  // inside one of the game's alloc / realloc callbacks

// Blocks served outside the heap, by guest address: their size.
std::mutex g_mu;
std::unordered_map<u32, u32> g_spill;
std::atomic<u32> g_spill_n{0};  // g_spill.size(), for a lock-free "nothing there" test
u64 g_spill_bytes = 0;

u32 spill_alloc(u32 size) {
  const u32 p = vm::alloc(vm::Area::Main, size ? size : 1, size >= 0x800 ? 0x1000 : 0x10);
  if (!p) return 0;
  std::lock_guard lk(g_mu);
  g_spill[p] = size;
  g_spill_n.store(u32(g_spill.size()), std::memory_order_relaxed);
  g_spill_bytes += size;
  static u32 n = 0;  // under g_mu below: the first 20 and then the powers of two
  const u32 k = ++n;
  if (k <= 20 || (k & (k - 1)) == 0)
    LOG_I("fmod", "FMOD memory: a heap is full; %u bytes served outside it (%llu KiB in %zu blocks there now; allocation %u)", size,
          (unsigned long long)(g_spill_bytes >> 10), g_spill.size(), k);
  return p;
}
// The size if `p` was served outside the heap, else -1.
s64 spill_size(u32 p) {
  if (!g_spill_n.load(std::memory_order_relaxed)) return -1;
  std::lock_guard lk(g_mu);
  auto it = g_spill.find(p);
  return it == g_spill.end() ? s64(-1) : s64(it->second);  // (a bare -1 : u32 is 4294967295: every release was taken as ours)
}
void spill_free(u32 p) {
  {
    std::lock_guard lk(g_mu);
    auto it = g_spill.find(p);
    if (it == g_spill.end()) return;
    g_spill_bytes -= it->second;
    g_spill.erase(it);
    g_spill_n.store(u32(g_spill.size()), std::memory_order_relaxed);
  }
  vm::free(vm::Area::Main, p);
}

// Variant B: what the callbacks allocate and release (ACVD_FMOD_LOG=1).
struct LiveBlock {
  u32 size, type;
};
struct TypeStat {
  u64 allocs = 0, frees = 0, live = 0, live_bytes = 0, peak_bytes = 0, spilled = 0;
  u64 hist[8] = {};  // request size: <=64, <=256, <=1K, <=4K, <=16K, <=64K, <=1M, more
};
std::mutex g_log_mu;
std::unordered_map<u32, LiveBlock> g_live;
std::unordered_map<u32, TypeStat> g_stat;  // by the callback's type argument
u64 g_log_next_ms = 0;

int size_class(u32 n) {
  static const u32 lim[7] = {64, 256, 1024, 4096, 16384, 65536, 1u << 20};
  for (int i = 0; i < 7; ++i)
    if (n <= lim[i]) return i;
  return 7;
}
void log_summary_locked() {
  for (const auto& [type, st] : g_stat)
    LOG_I("fmodlog",
          "type 0x%x: %llu allocs, %llu frees, live %llu blocks / %llu KiB (peak %llu KiB), spilled %llu; request sizes <=64 %llu <=256 %llu <=1K %llu <=4K %llu <=16K %llu <=64K %llu <=1M %llu more %llu",
          type, (unsigned long long)st.allocs, (unsigned long long)st.frees, (unsigned long long)st.live,
          (unsigned long long)(st.live_bytes >> 10), (unsigned long long)(st.peak_bytes >> 10), (unsigned long long)st.spilled,
          (unsigned long long)st.hist[0], (unsigned long long)st.hist[1], (unsigned long long)st.hist[2], (unsigned long long)st.hist[3],
          (unsigned long long)st.hist[4], (unsigned long long)st.hist[5], (unsigned long long)st.hist[6], (unsigned long long)st.hist[7]);
}
void log_alloc(u32 p, u32 size, u32 type, bool spilled) {
  std::lock_guard lk(g_log_mu);
  TypeStat& st = g_stat[type];
  ++st.allocs;
  ++st.hist[size_class(size)];
  if (spilled) ++st.spilled;
  if (p) {
    ++st.live;
    st.live_bytes += size;
    st.peak_bytes = std::max(st.peak_bytes, st.live_bytes);
    g_live[p] = {size, type};
  }
  const u64 now = GetTickCount64();
  if (now >= g_log_next_ms) {
    if (g_log_next_ms) log_summary_locked();
    g_log_next_ms = now + 60000;
  }
}
void log_free(u32 p) {
  std::lock_guard lk(g_log_mu);
  auto it = g_live.find(p);
  if (it == g_live.end()) return;
  TypeStat& st = g_stat[it->second.type];
  ++st.frees;
  --st.live;
  st.live_bytes -= it->second.size;
  g_live.erase(it);
}

std::atomic<u64> g_last_alloc_ms{0};  // last sample-data allocation
std::atomic<u64> g_last_free_ms{0};   // last sample-data release

void wait_for_releases() {
  const u64 start = GetTickCount64();
  for (;;) {
    Sleep(10);
    const u64 now = GetTickCount64();
    const bool freeing = now - g_last_free_ms.load() < 50;
    if (now - start >= 1000 || (now - start >= 200 && !freeing)) break;
  }
  LOG_I("fmod", "sample memory: waited %llu ms for the previous scene's sound banks to be released",
        (unsigned long long)(GetTickCount64() - start));
}

// True if `target` is the heap method in vtable slot `slot` of the heap object in r3 (so a stale
// cia from an earlier call cannot match some other call).
bool heap_method(const ppu::Context& ctx, u32 target, u32 slot) {
  const u32 heap = u32(ctx.r[3]);
  if (!heap) return false;
  const u32 vtbl = ppu::r32(heap);
  return vtbl && ppu::r32(ppu::r32(vtbl + slot)) == target;
}

}  // namespace

bool fmod_memory_call(ppu::Context& ctx, u32 target, ppu::Fn fn) {
  if (ctx.cia == kHeapAllocSite && heap_method(ctx, target, 44)) {  // the heap's alloc for sample data
    const u32 size = u32(ctx.r[4]);
    fn(ctx);
    if (u32(ctx.r[3]) == 0) ctx.r[3] = spill_alloc(size);
    return true;
  }
  if (ctx.cia == kHeapReallocSite && heap_method(ctx, target, 52)) {  // the heap's realloc for sample data
    const u32 p = u32(ctx.r[4]), size = u32(ctx.r[5]);
    const s64 old = p ? spill_size(p) : -1;
    if (old < 0) {
      fn(ctx);  // a failed realloc keeps p; the callback returns 0 without a panic
      return true;
    }
    const u32 q = spill_alloc(size);
    if (q) {
      std::memcpy(ppu::mem() + q, ppu::mem() + p, std::min<u64>(u64(old), size));
      spill_free(p);
    }
    ctx.r[3] = q;
    return true;
  }
  // The other memory: the pool's parent allocator and the stream heaps, inside a callback.
  if (t_in_callback &&
      ((ctx.cia == kPoolParentSite && heap_method(ctx, target, 44)) || (ctx.cia == kStreamAllocSite && heap_method(ctx, target, 40)))) {
    const u32 size = u32(ctx.r[4]);
    // ACVD_FMOD_FAIL_EVERY=N (test): every Nth such allocation fails as if the heap were full, to
    // reproduce "FMOD callback memory allocation failed, HeapId 4133" within minutes: with
    // ACVD_FMOD_SPILL=0 the game panics, with the default the block is served outside the heap.
    static const u32 every = [] { const char* e = std::getenv("ACVD_FMOD_FAIL_EVERY"); return e ? u32(std::atoi(e)) : 0u; }();
    static std::atomic<u32> n{0};
    if (every && n.fetch_add(1) % every == every - 1)
      ctx.r[3] = 0;
    else
      fn(ctx);
    if (u32(ctx.r[3]) == 0 && spill_on()) ctx.r[3] = spill_alloc(size);
    return true;
  }
  if (target != kAlloc && target != kRealloc && target != kFree) return false;
  const bool lg = log_on();
  if (target == kFree) {  // (pointer, type, source)
    const u32 p = u32(ctx.r[3]);
    if (spill_size(p) >= 0) {  // a block served outside the heaps, of any type
      spill_free(p);
      if (lg) log_free(p);
      return true;
    }
    if (lg) log_free(p);
  } else if (target == kRealloc) {  // (pointer, size, type, source)
    const u32 p = u32(ctx.r[3]), size = u32(ctx.r[4]), type = u32(ctx.r[5]);
    const s64 old = p ? spill_size(p) : -1;
    if (old >= 0) {  // grow or shrink a block outside the heaps, outside them
      const u32 q = spill_alloc(size);
      if (q) {
        std::memcpy(ppu::mem() + q, ppu::mem() + p, std::min<u64>(u64(old), size));
        spill_free(p);
      }
      ctx.r[3] = q;
      if (lg) {
        log_free(p);
        log_alloc(q, size, type, true);
      }
      return true;
    }
  }
  const u32 type = u32(target == kRealloc ? ctx.r[5] : ctx.r[4]);
  if (target == kFree && (type & kSampleTypes)) {
    g_last_free_ms = GetTickCount64();
  } else if (target != kFree && (type & kSampleTypes)) {
    const u64 now = GetTickCount64();
    if (now - g_last_alloc_ms.exchange(now) > 2000) {
      wait_for_releases();
      g_last_alloc_ms = GetTickCount64();
    }
  }
  const u32 req = u32(target == kAlloc ? ctx.r[3] : ctx.r[4]);  // the size asked for
  const u32 old_p = target == kRealloc ? u32(ctx.r[3]) : 0;
  if (target != kFree) ++t_in_callback;
  fn(ctx);
  if (target != kFree) --t_in_callback;
  if (lg && target != kFree) {
    if (old_p) log_free(old_p);
    log_alloc(u32(ctx.r[3]), req, type, spill_size(u32(ctx.r[3])) >= 0);
  }
  return true;
}

}  // namespace rt
