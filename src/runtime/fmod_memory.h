// The game's FMOD memory callbacks (Dantelion2 MagicOrchestra): sample data waits for the sound
// banks of the previous scene to be released before a new scene loads its own (fmod_memory.cpp).
#pragma once
#include "ppu/ppu_recomp.h"

namespace rt {

// Runs the call if `target` is one of the game's FMOD memory callbacks and returns true; false
// for any other target (the caller runs it).
bool fmod_memory_call(ppu::Context& ctx, u32 target, ppu::Fn fn);

}  // namespace rt
