// Host priority for the threads that make the game's sound (roadmap: audio item 3).
//
// Every 5.33 ms cellAudio asks for a block; FMOD's event thread wakes, its SPU task mixes, and a
// late block is an audible gap. At normal priority these threads wait behind the busy game and
// job threads, and on a hybrid CPU Windows puts them on the E-cores (a calm FMOD mix round took
// 3.5 ms there and 1.3 ms on a P-core, notes/findings.md 2026-12-13). They get a higher priority
// and are opted out of power throttling (EcoQoS), which keeps Windows from preferring the E-cores
// for them. The levels follow OveredV (shameless-vibecoder/OveredV, patches 0028 and 0052, MIT):
// the cellAudio mixer time-critical, FMOD's SPU mixer thread above normal, guest threads with
// priority below 1000 above normal and FMOD's event receive thread highest. These threads sleep
// between blocks, so going ahead of the game's own threads costs those little.
// ACVD_AUDIO_PRIO=0 leaves them at normal priority.
#pragma once

#include <windows.h>

#include <cstdlib>

namespace rt {

inline bool audio_prio_enabled() {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_AUDIO_PRIO");
    return !(e && *e && std::atoi(e) == 0);
  }();
  return on;
}

// Raises thread `h` to `priority` (a THREAD_PRIORITY_* value) and turns off power throttling for
// it. True if both calls succeeded.
inline bool raise_audio_thread(HANDLE h, int priority) {
  if (!audio_prio_enabled()) return false;
  THREAD_POWER_THROTTLING_STATE s{};
  s.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
  s.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
  s.StateMask = 0;  // controlled, and off: never throttled
  const bool a = SetThreadInformation(h, ThreadPowerThrottling, &s, sizeof s) != 0;
  const bool b = SetThreadPriority(h, priority) != 0;
  return a && b;
}

}  // namespace rt
