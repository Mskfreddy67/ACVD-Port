// acvd.exe on a CPU below x86-64-v3: a message instead of a crash. The rest of the game is built with
// -march=haswell, so this unit is built for plain x86-64 (CMakeLists.txt) and runs as the first static
// constructor, before any of the game's own code.
#include <windows.h>

#include <cstdio>

#include "common/cpu_check.h"

namespace {

__attribute__((constructor(101))) void cpu_gate() {
  if (ac4::cpu_x86_64_v3()) return;
  std::fprintf(stderr, "%s\n", ac4::cpu_requirement_text());
  MessageBoxA(nullptr, ac4::cpu_requirement_text(), "ARMORED CORE VERDICT DAY", MB_OK | MB_ICONERROR);
  ExitProcess(1);
}

}  // namespace
