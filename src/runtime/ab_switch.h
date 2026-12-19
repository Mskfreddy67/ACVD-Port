// A/B switch inside one run: ACVD_AB=1 turns the native SPU hooks on and off every half period
// (ACVD_AB_PERIOD, seconds, default 30) so one mission gives paired on/off measurements. The
// perf log lines carry the state ("ab on" / "ab off" / "ab mixed" when it changed inside the
// window). ACVD_AB_SCOPE: "edge" (default: the Edge hooks), "all" (also the render ring and the
// FMOD hooks) or "fifo" (only the rsx-fifo/renderer optimizations, fifo_on(); the rest stays on).
// Off unless ACVD_AB is set. ACVD_FIFO_OPT=0 keeps the fifo optimizations off for the whole run.
#pragma once
#include <atomic>
#include <cstdlib>
#include <cstring>

namespace rt::ab {

struct State {
  bool active = false, all = false, fifo = false, fifo_env = true;
  double half = 30;
  std::atomic<int> on{1};
  std::atomic<double> last_switch{0};  // seconds since start
  State() {
    const char* e = std::getenv("ACVD_AB");
    active = e && *e && std::atoi(e) != 0;
    if (const char* p = std::getenv("ACVD_AB_PERIOD")) half = std::atof(p) > 1 ? std::atof(p) : 30;
    if (const char* s = std::getenv("ACVD_AB_SCOPE")) {
      all = std::strcmp(s, "all") == 0;
      fifo = std::strcmp(s, "fifo") == 0;
    }
    if (const char* f = std::getenv("ACVD_FIFO_OPT")) fifo_env = !*f || std::atoi(f) != 0;
  }
};
inline State& state() {
  static State s;
  return s;
}
// The hooks ask this: true unless the switch is active and in its off phase.
inline bool edge_on() {
  State& s = state();
  return !s.active || s.fifo || s.on.load(std::memory_order_relaxed) != 0;
}
inline bool other_on() {  // the render ring and FMOD: only toggled in the "all" scope
  State& s = state();
  return !s.active || !s.all || s.on.load(std::memory_order_relaxed) != 0;
}
// The rsx-fifo optimizations (renderer.cpp): off with ACVD_FIFO_OPT=0, toggled in the "fifo" scope.
inline bool fifo_on() {
  State& s = state();
  return s.fifo_env && (!s.active || !s.fifo || s.on.load(std::memory_order_relaxed) != 0);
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
