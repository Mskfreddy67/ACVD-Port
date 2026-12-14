// Native iteration of the HighGraphics render ring consumer on SPURS kernel 0 (see ring_native.cpp).
#pragma once

#include "runtime/spu/spu.h"

namespace rt::spu::ring {

// The consumer loop's head (0x5420) and the return point after the command handlers' common post
// call (0x56f8: lqr r46,0x16b80; brz r46,0x5420).
constexpr u32 kLoopPc = 0x5420, kReturnPc = 0x56f8;

// Runs one iteration of the loop natively when the code is the expected one and the local copy of
// the producer line already shows a pending command. True: t.pc is where the SPU code would go
// (the command's handler, or 0x5420 / 0x5700 from kReturnPc). False: run the SPU code.
bool call(Thread& t);

}  // namespace rt::spu::ring
