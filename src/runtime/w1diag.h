// W1 diagnostics gate (round 16). The round 11-13 diagnostics (SPU ring-write tracking, guard reports, the
// DL job poll log, the LS watch) cost real time in the garage; they are off unless ACVD_W1_DIAG is set.
#pragma once
#include <cstdlib>

namespace rt {
// One shared bool instead of a function-local static: the guard check on every call showed up on
// the per-command FIFO path.
inline bool g_w1_diag = std::getenv("ACVD_W1_DIAG") != nullptr;
inline bool w1_diag() { return g_w1_diag; }
}  // namespace rt
