// Guards around guest functions the game calls in states it never reaches on the console
// (data/ppu_hooks.txt routes the function through a hook here; acvd-recomp emit --hooks).
#include <atomic>
#include <cstdlib>

#include "ppu/ppu_recomp.h"
#include "runtime/log.h"

namespace ppu {

// hooks.txt "skip_null_this": the function is skipped when its first argument (this) is null.
// 0x01172f4c draws one piece of an AC model; it returns at once when this+8 is null (nothing to
// draw), but its caller f_010c0a30 (DrawThread) passed this = 0 while the garage was changing a
// part and AcModelResource threads were loading the new one (run 20261215-091344): a guest read at
// 0x8, a crash. Skipping it is the function's own nothing-to-draw path. ACVD_NULL_GUARD=0: off.
void hook_skip_null_this(Ctx& ctx, void (*orig)(Ctx&)) {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_NULL_GUARD");
    return !(e && *e && std::atoi(e) == 0);
  }();
  if (on && u32(ctx.r[3]) == 0) {
    static std::atomic<u32> n{0};
    u32 k = n.fetch_add(1);
    if (k < 10 || (k & (k - 1)) == 0)
      LOG_W("ppu", "null this skipped: call from 0x%08x (%u so far)", u32(ctx.lr), k + 1);
    return;
  }
  orig(ctx);
}

}  // namespace ppu
