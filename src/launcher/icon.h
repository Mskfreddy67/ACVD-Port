// The game's icon, made on the player's PC from the player's own game folder (PS3_GAME\ICON0.PNG):
// <data>\icon\game.ico, put into the locally built acvd.exe, the shortcuts and the launcher's window.
// Nothing of it is in the repository or in the release launcher (which keeps Windows' default icon).
#pragma once
#include <filesystem>
#include <string>

namespace fs = std::filesystem;

fs::path game_icon_file(const fs::path& data);   // <data>\icon\game.ico
fs::path game_icon_source(const fs::path& disc);  // <disc>\PS3_GAME\ICON0.PNG
// Writes game_icon_file(data) from ICON0.PNG (16, 32, 48 and 256 px). Without ICON0.PNG it removes
// an older game.ico and returns true (the neutral icon stays). Returns false with `err` set when the
// picture cannot be read or the file cannot be written.
bool make_game_icon(const fs::path& disc, const fs::path& data, std::string* err);
