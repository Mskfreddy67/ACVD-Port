// The port's minimum CPU: x86-64-v3 (AVX2, FMA3, BMI1/2, SSE4.2, POPCNT; the game is built with
// -march=haswell). Checked by the launcher (status line, Set up, PLAY) and by acvd.exe before any of
// its own code runs (src/runtime/cpu_gate.cpp).
#pragma once

namespace ac4 {

bool cpu_x86_64_v3();
// One sentence for the player: what is missing and which CPUs are enough.
const char* cpu_requirement_text();

}  // namespace ac4
