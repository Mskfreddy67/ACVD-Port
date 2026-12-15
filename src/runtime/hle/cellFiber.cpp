// HLE: cellFiber. The game runs no PPU fibers; libspurs_jq (run natively) only asks whether its
// caller is a fiber (cellFiberPpuSelf) to choose between fiber and thread waits, so every caller
// is a plain PPU thread here.
#include "runtime/hle.h"

namespace rt {
namespace {

u32 cellFiberPpuSelf() { return 0; }  // NULL: not called from a fiber
s32 cellFiberPpuWaitSignal() { return s32(0x80760009); }  // CELL_FIBER_ERROR_PERM: not in a fiber

}  // namespace

static hle::Module s_module("cellFiber", {
    HLE_FN(cellFiberPpuSelf),
    HLE_FN(cellFiberPpuWaitSignal),
});

}  // namespace rt
