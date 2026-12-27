// Native body of kernel 0's draw command (ring command 35; see draw_native.cpp).
#pragma once

#include "runtime/spu/spu.h"

namespace rt::spu::draw {

// The point after the function's call to 0x6178 (brsl at 0xbcfc): the body runs from here to the
// function's return (bi $0 at 0xc378) without calls or channel accesses.
constexpr u32 kBodyPc = 0xbd00;

// Runs the body natively when the code and its constants are the expected ones. True: the body
// ran and the function returned (t.pc is its return address). False: run the SPU code.
bool call(Thread& t);

}  // namespace rt::spu::draw
