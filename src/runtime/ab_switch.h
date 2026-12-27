// A/B switch inside one run: ACVD_AB=1 turns the native SPU hooks on and off every half period
// (ACVD_AB_PERIOD, seconds, default 30) so one mission gives paired on/off measurements. The
// perf log lines carry the state ("ab on" / "ab off" / "ab mixed" when it changed inside the
// window). ACVD_AB_SCOPE: "edge" (default: the Edge hooks: normalize, transform, skin, cull, fill),
// "all" (also the render ring and the FMOD hooks), or one of the newer optimizations while the rest
// stays on: "fifo" (rsx-fifo/renderer, fifo_on()), "decomp" (native DecompressVertexes), "combined"
// (both), "park" (jq_native.cpp: jobs set aside while they wait for their ring turn). "idle" (idle SPURS kernels 1-3 sleep, spu_channels.cpp). "idx" (native DecompressIndexes, edge_native.cpp). "skinpos" (SkinVertexes for the positions only, edge_native.cpp). "gpublit" (NV3089 copies of rendered surfaces on the GPU, renderer.cpp). "drawcmd" (kernel 0's draw command body, draw_native.cpp). Off unless ACVD_AB is set. ACVD_V02_OPT=0 keeps both off for the whole run (ACVD_FIFO_OPT=0:
// only the fifo ones; ACVD_EDGE_DECOMP=0: only DecompressVertexes).
#pragma once
#include <atomic>
#include <cstdlib>
#include <cstring>

namespace rt::ab {

struct State {
  bool active = false, all = false, fifo = false, fifo_env = true, decomp_env = true, only_new = false, new_decomp = false;
  bool skinchk = false, skinchk_env = true, idx = false, skinpos = false, skinpos_env = true, gpublit = false, drawcmd = false;
  bool park = false, park_env = true, idle = false, idle_env = true, cdepth = false, cdepth_env = true;
  double half = 30;
  std::atomic<int> on{1};
  std::atomic<double> last_switch{0};  // seconds since start
  State() {
    const char* e = std::getenv("ACVD_AB");
    active = e && *e && std::atoi(e) != 0;
    if (const char* p = std::getenv("ACVD_AB_PERIOD")) half = std::atof(p) > 1 ? std::atof(p) : 30;
    if (const char* s = std::getenv("ACVD_AB_SCOPE")) {
      all = std::strcmp(s, "all") == 0;
      fifo = !std::strcmp(s, "fifo") || !std::strcmp(s, "combined");
      new_decomp = !std::strcmp(s, "decomp") || !std::strcmp(s, "combined");
      park = !std::strcmp(s, "park");
      idle = !std::strcmp(s, "idle");
      cdepth = !std::strcmp(s, "cdepth");
      skinchk = !std::strcmp(s, "skinchk");
      idx = !std::strcmp(s, "idx");
      skinpos = !std::strcmp(s, "skinpos");
      gpublit = !std::strcmp(s, "gpublit");
      drawcmd = !std::strcmp(s, "drawcmd");
      only_new = fifo || new_decomp || park || idle || cdepth || skinchk || idx || skinpos || gpublit || drawcmd;
    }
    if (const char* f = std::getenv("ACVD_FIFO_OPT")) fifo_env = !*f || std::atoi(f) != 0;
    if (const char* p = std::getenv("ACVD_JQ_PARK"); p && *p) park_env = std::atoi(p) != 0;
    if (const char* k = std::getenv("ACVD_SKIN_FASTCHECK"); k && *k) skinchk_env = std::atoi(k) != 0;
    if (const char* k = std::getenv("ACVD_SKIN_POSONLY"); k && *k) skinpos_env = std::atoi(k) != 0;
    if (const char* c = std::getenv("ACVD_COLOR_DEPTH"); c && *c) cdepth_env = std::atoi(c) != 0;
    if (const char* i = std::getenv("ACVD_IDLE_SLEEP"); i && *i) idle_env = std::atoi(i) != 0;
    if (const char* v = std::getenv("ACVD_V02_OPT"); v && *v && std::atoi(v) == 0) fifo_env = decomp_env = false;
  }
};
inline State& state() {
  static State s;
  return s;
}
// The hooks ask this: true unless the switch is active and in its off phase.
inline bool edge_on() {
  State& s = state();
  return !s.active || s.only_new || s.on.load(std::memory_order_relaxed) != 0;
}
// The newer optimizations: toggled in their own scopes only.
inline bool decomp_on() {
  State& s = state();
  return s.decomp_env && (!s.active || !s.new_decomp || s.on.load(std::memory_order_relaxed) != 0);
}
inline bool fifo_on() {  // the rsx-fifo optimizations (renderer.cpp)
  State& s = state();
  return s.fifo_env && (!s.active || !s.fifo || s.on.load(std::memory_order_relaxed) != 0);
}
inline bool idle_on() {  // idle SPURS kernels 1-3 sleep (spu_channels.cpp)
  State& s = state();
  return s.active && s.idle ? s.on.load(std::memory_order_relaxed) != 0 : s.idle_env;
}
inline bool color_depth_on() {  // a color surface bound as depth keeps its bytes (renderer.cpp)
  State& s = state();
  return s.active && s.cdepth ? s.on.load(std::memory_order_relaxed) != 0 : s.cdepth_env;
}
inline bool skinchk_on() {  // the shorter overflow checks in skin / normalize8 (edge_native.cpp); ACVD_SKIN_FASTCHECK=0: the full ones
  State& s = state();
  return s.active && s.skinchk ? s.on.load(std::memory_order_relaxed) != 0 : s.skinchk_env;
}
inline bool idx_on() {  // native DecompressIndexes (edge_native.cpp); ACVD_EDGE_IDX=0 keeps it off
  State& s = state();
  return !s.active || !s.idx || s.on.load(std::memory_order_relaxed) != 0;
}
inline bool skinpos_on() {  // SkinVertexes for the positions only (edge_native.cpp); ACVD_SKIN_POSONLY=0: everything at once
  State& s = state();
  return s.active && s.skinpos ? s.on.load(std::memory_order_relaxed) != 0 : s.skinpos_env;
}
inline bool gpublit_on() {  // NV3089 copies of rendered surfaces on the GPU (renderer.cpp); ACVD_GPU_BLIT=0 keeps them on the CPU
  State& s = state();
  return !s.active || !s.gpublit || s.on.load(std::memory_order_relaxed) != 0;
}
inline bool drawcmd_on() {  // kernel 0's draw command body natively (draw_native.cpp); ACVD_DRAW_NATIVE=0 keeps it off
  State& s = state();
  if (s.active && s.drawcmd) return s.on.load(std::memory_order_relaxed) != 0;
  return !s.active || !s.all || s.on.load(std::memory_order_relaxed) != 0;  // as other_on()
}
inline bool park_on() {  // jobs set aside while they wait for their ring turn (jq_native.cpp)
  State& s = state();
  return s.active && s.park ? s.on.load(std::memory_order_relaxed) != 0 : s.park_env;
}
inline bool other_on() {  // the render ring and FMOD: only toggled in the "all" scope
  State& s = state();
  return !s.active || !s.all || s.on.load(std::memory_order_relaxed) != 0;
}
// Called from the watchdog: now = seconds since start. Returns true when the state changed.
inline bool tick(double now) {
  State& s = state();
  if (!s.active) return false;
  const int want = (long long)(now / s.half) % 2 == 0 ? 1 : 0;  // on first
  if (want == s.on.load(std::memory_order_relaxed)) return false;
  s.on.store(want, std::memory_order_relaxed);
  s.last_switch.store(now, std::memory_order_relaxed);
  return true;
}
// The state for a log window [from, to].
inline const char* window_label(double from, double to) {
  State& s = state();
  (void)to;
  if (!s.active) return "";
  if (s.last_switch.load(std::memory_order_relaxed) > from) return " ab mixed";
  return s.on.load(std::memory_order_relaxed) ? " ab on" : " ab off";
}

}  // namespace rt::ab
