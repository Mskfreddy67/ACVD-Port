// The game's FMOD memory callbacks for sample data (FMOD_MEMORY_SAMPLEDATA | SECONDARY, 0x400004)
// allocate from one heap of ~10 MB (Dantelion2 heap 4124). Sound banks are released by the game's
// MOMainThread, which polls for requests every 16.7 ms; the next scene's banks are loaded by the
// scene's own thread right after it asks for the release. On the console reading a bank from the
// disc took long enough for the release to run first. Here the files are read at once: leaving a
// sortie, the menu's banks were allocated while the sortie's 4.6 MB were still in the heap, the
// heap ran out (allocSize 29432 / 96824, MaxFree 27904 / 16096) and the game stopped with a
// Dantelion2 panic in MOFmodCallback.cpp(800) (runs 20261211-152758, -164541, -165405).
//
// So the first sample-data allocation after a quiet spell (a scene starting to load its banks)
// waits for the pending releases: at least 200 ms (several MOMainThread polls), and for as long as
// frees keep coming, up to 1 s. Allocations within a scene load are not delayed.
#include "runtime/fmod_memory.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>

#include "runtime/log.h"

namespace rt {
namespace {

constexpr u32 kAlloc = 0x015054c0;    // (size, type, source) -> pointer; panics when the heap is full
constexpr u32 kRealloc = 0x01505130;  // (pointer, size, type, source) -> pointer
constexpr u32 kFree = 0x01504f80;     // (pointer, type, source)
constexpr u32 kSampleTypes = 0x500004;  // SAMPLEDATA, SECONDARY, XBOX360_PHYSICAL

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

}  // namespace

bool fmod_memory_call(ppu::Context& ctx, u32 target, ppu::Fn fn) {
  if (target != kAlloc && target != kRealloc && target != kFree) return false;
  const u32 type = u32(target == kRealloc ? ctx.r[5] : ctx.r[4]);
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
