// Looks for the player's game folder, own RPCS3 (rpcs3.exe) and PS3 system software update (PS3UPDAT.PUP) in the
// usual places, so Prepare files does not have to ask for them. Bounded: a few folders, shallow,
// a time limit; nothing is read from the files found here (the caller checks them).
#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace launcher {

namespace fs = std::filesystem;

// rpcs3.exe, or an empty path.
fs::path find_rpcs3();
// Every PS3UPDAT.PUP found (any version; the caller reads each one's version).
std::vector<fs::path> find_pups();
// Folders of a PS3 disc game with one of these title ids (the folder holding PS3_GAME, whose
// PARAM.SFO names the title): first RPCS3's game list (config/games.yml or games.yml beside
// rpcs3_exe, when given), then the usual places. Each folder once, in that order.
std::vector<fs::path> find_games(const std::vector<std::string>& title_ids, const fs::path& rpcs3_exe);
// The folder holding PS3_GAME at p or above it (p is a folder inside a game: PS3_GAME, USRDIR...),
// else empty.
fs::path game_root(const fs::path& p);

}  // namespace launcher
