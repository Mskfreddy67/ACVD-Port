// Shader warm-up from the game's own archives (acvd --warm-shaders; see shader_warm.cpp).
#pragma once
#include <atomic>
#include <string>

#include "common/bytes.h"

namespace rt::gpu {

struct WarmResult {
  u32 programs = 0, variants = 0;  // programs found; with their texture kinds (cache entries)
  u32 compiled = 0, cached = 0, failed = 0;
  u32 threads = 0;
  double seconds = 0;
  std::string error;  // non-empty if the archives could not be read
};

// Compiles the shader programs of the game folder `disc_root` into the shader cache. Needs no
// device. `background`: lowest thread priority; `stop` ends it early.
WarmResult warm_shaders(const std::string& disc_root, u32 threads, bool background, const std::atomic<bool>* stop = nullptr);
std::string describe(const WarmResult& w);

}  // namespace rt::gpu
