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
#include "runtime/fmod_memory.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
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

// Blocks served outside the heap, by guest address: their size.
std::mutex g_mu;
std::unordered_map<u32, u32> g_spill;
u64 g_spill_bytes = 0;

u32 spill_alloc(u32 size) {
  const u32 p = vm::alloc(vm::Area::Main, size ? size : 1, 0x1000);
  if (!p) return 0;
  std::lock_guard lk(g_mu);
  g_spill[p] = size;
  g_spill_bytes += size;
  LOG_I("fmod", "sample memory: the heap is full; %u bytes served outside it (%llu KiB there now)", size,
        (unsigned long long)(g_spill_bytes >> 10));
  return p;
}
// The size if `p` was served outside the heap, else -1.
s64 spill_size(u32 p) {
  std::lock_guard lk(g_mu);
  auto it = g_spill.find(p);
  return it == g_spill.end() ? -1 : it->second;
}
void spill_free(u32 p) {
  {
    std::lock_guard lk(g_mu);
    auto it = g_spill.find(p);
    if (it == g_spill.end()) return;
    g_spill_bytes -= it->second;
    g_spill.erase(it);
  }
  vm::free(vm::Area::Main, p);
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
  if (target != kAlloc && target != kRealloc && target != kFree) return false;
  const u32 type = u32(target == kRealloc ? ctx.r[5] : ctx.r[4]);
  if (target == kFree && (type & kSampleTypes) && spill_size(u32(ctx.r[3])) >= 0) {
    spill_free(u32(ctx.r[3]));
    return true;
  }
  if (type & kSampleTypes) {
    const u64 now = GetTickCount64();
    if (target == kFree) {
      g_last_free_ms = now;
    } else if (now - g_last_alloc_ms.exchange(now) > 2000) {
      wait_for_releases();
      g_last_alloc_ms = GetTickCount64();
    }
  }
  fn(ctx);
  return true;
}

}  // namespace rt
