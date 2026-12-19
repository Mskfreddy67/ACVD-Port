// Hooks on the game's frame pacing and time step (listed in data/ppu_hooks.txt; docs/p2-research.md
// and W1.md "P2" hold the facts).
//
// The game paces itself by counting vblanks (a display controller's SetVSync interval: 1 = flip every
// vblank, 2 = every 2nd) and the scenes of Workshop, AC Test and missions ask for 2 (30 fps). Its
// main loop (0x00275b70) steps the simulation with a measured time step: 0x002756f8 takes the frame
// timer (timebase since the previous step), converts it to 60 Hz frames, clamps it and returns the
// step (f1, game seconds) that the loop hands to the update (0x00278994). So running the loop at
// 60 steps/s needs nothing but the flip interval 1; the step halves by itself and the game keeps its
// speed. The [display] fps setting decides: 30 keeps the game's own interval.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "ppu/ppu_recomp.h"
#include "runtime/log.h"
#include "runtime/memory.h"
#include "runtime/ppu_runtime.h"
#include "runtime/settings.h"

namespace ppu {
namespace {

// Off by default here: the game keeps its own flip interval 2 (30 steps/s). ACVD_VSYNC_FORCE=1 asks for
// 60 steps/s (local\run_60hz.bat); =0 is the same as the default. (The upstream PR turned it on for any
// display fps setting above 45; the display fps setting is the presentation rate and stays separate.)
bool want_60() {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_VSYNC_FORCE");
    return e && *e && std::atoi(e) != 0;
  }();
  return on;
}

float f32_at(u32 a) {
  u32 w = r32(a);
  float f;
  std::memcpy(&f, &w, 4);
  return f;
}

}  // namespace

// The display controller's SetVSync (0x01486928, r3 controller, r4 mode): the scene's wish. Mode 2
// (flip every 2nd vblank = 30 fps) becomes 1 for the 60 fps setting.
void hook_vsync_set(Ctx& ctx, void (*orig)(Ctx&)) {
  u32 asked = u32(ctx.r[4]);
  if (asked == 2 && want_60()) ctx.r[4] = 1;
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 60)
    LOG_I("sim", "vsync mode %u%s from 0x%08x chain%s", asked, asked != u32(ctx.r[4]) ? " -> 1 (60 steps/s)" : "",
          u32(ctx.lr), rt::guest_backtrace(ctx).c_str());
  orig(ctx);
}

// The main loop's time step (0x002756f8, r3 frame timer; returns the step in f1 = f1 * elapsed 60 Hz
// frames, clamped: game seconds, the game's own measure). One call per simulation step. Logs every
// 5 s: steps, steps/s, the mean step and game speed = sum of the steps / wall time.
void hook_frame_dt(Ctx& ctx, void (*orig)(Ctx&)) {
  using clock = std::chrono::steady_clock;
  static bool described = false;
  if (!described) {
    described = true;
    u32 toc = u32(ctx.r[2]);
    u32 freq_p = r32(toc - 21724u), base_p = r32(toc - 21732u);
    LOG_I("sim", "frame step: base %g s (0x%08x), unit %g, clamp above %g frames -> x%g, else x%g; timer ticks per 60 Hz frame %u (0x%08x)",
          double(f32_at(base_p)), base_p, double(f32_at(toc - 21728u)), double(f32_at(toc - 21720u)), double(f32_at(toc - 21716u)),
          double(f32_at(toc - 21712u)), r32(freq_p), freq_p);
  }
  orig(ctx);
  static std::atomic<u64> steps{0};
  static double sum_dt = 0;
  static clock::time_point t0 = clock::now();
  steps.fetch_add(1, std::memory_order_relaxed);
  sum_dt += ctx.f[1];
  auto now = clock::now();
  double wall = std::chrono::duration<double>(now - t0).count();
  if (wall >= 5.0) {
    u64 n = steps.exchange(0);
    LOG_I("sim", "%.1f s: %llu steps, steps/s %.1f, dt %.3f ms, game speed %.3f", wall, (unsigned long long)n, n / wall,
          n ? 1000.0 * sum_dt / double(n) : 0.0, sum_dt / wall);
    sum_dt = 0;
    t0 = now;
  }
}

}  // namespace ppu
