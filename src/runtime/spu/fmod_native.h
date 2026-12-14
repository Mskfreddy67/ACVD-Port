// Native versions of hot loops of FMOD's SPU mixer task (FMOD Ex 4.40.05, EBOOT EA 0x1baaa00,
// loaded at LS 0x3000).
#pragma once

#include <string>

#include "runtime/spu/spu.h"

namespace rt::spu::fmod {

// The 8x8 output mix matrix loop (see fmod_native.cpp).
constexpr u32 kMix8Pc = 0x4938;
// The process function of the lowpass_simple DSP plugin, loaded at LS 0x15ec0 (see fmod_native.cpp).
constexpr u32 kLowpassPc = 0x16110;

// Runs the native version of the code at t.pc if the code there is the expected one and the
// arguments are in range. On success the loop has run and t.pc is where the SPU code goes after
// it. False: nothing was done, run the SPU code.
bool call(Thread& t);

// --fmod-selftest [eboot.elf]: runs the native loop and the recompiled SPU code on the same
// random inputs and compares local store and registers. Returns the process exit code.
int selftest(const std::string& eboot);

}  // namespace rt::spu::fmod
