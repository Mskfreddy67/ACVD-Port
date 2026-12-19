// Looks for the player's own RPCS3 (rpcs3.exe) and PS3 system software update (PS3UPDAT.PUP) in the
// usual places, so Prepare files does not have to ask for them. Bounded: a few folders, shallow,
// a time limit; nothing is read from the files found here (the caller checks them).
#pragma once
#include <filesystem>
#include <vector>

namespace launcher {

namespace fs = std::filesystem;

// rpcs3.exe, or an empty path.
fs::path find_rpcs3();
// Every PS3UPDAT.PUP found (any version; the caller reads each one's version).
std::vector<fs::path> find_pups();

}  // namespace launcher
