// The player's game files in the keyless setup (docs/INPUTS.md): the game's disc folder
// (BLUS31194, disc VERSION 01.00, read in place) and files the player decrypted themselves (for
// example with RPCS3's Utilities > Decrypt PS3 Binaries): EBOOT.elf (from PS3_GAME\USRDIR\
// EBOOT.BIN) and the 11 system modules of PS3 system software 4.93 as .prx with flashATRAC.pic
// and flashMP3.pic from the same folder. Each file is accepted only with its SHA-256 (common/known_inputs.h); the
// port contains no keys and decrypts nothing.
#pragma once
#include <filesystem>
#include <string>

namespace launcher {

namespace fs = std::filesystem;

// Warn: a game version the port has not been tested with; setup may continue (the window says so).
enum class Verdict { Empty, Ok, Optional, Warn, Bad };
struct Status {
  Verdict verdict = Verdict::Empty;
  std::string text;     // one line for the window
  std::string details;  // every problem, for the log
};

// Where the files are: EBOOT.elf next to EBOOT.BIN in the game folder or in the decrypted files'
// folder; the modules and flashATRAC.pic in that folder or a folder below it.
// Empty paths: not found.
struct Found {
  fs::path eboot_elf;    // EBOOT.elf
  fs::path modules_dir;  // the folder holding the .prx files and flashATRAC.pic
  bool encrypted_modules = false;  // only the encrypted .sprx files were found
};
Found find_files(const fs::path& disc, const fs::path& files);

Status check_disc(const fs::path& disc, const Found& f);    // the disc and its decrypted EBOOT.elf
Status check_modules(const fs::path& files, const Found& f);  // the 11 modules and the two .pic files

// The player's keys.txt (the keys of the game's script files, which the port does not provide):
// three lines "NAME = 32 hex digits" for SDAT_KEY, EDAT_KEY_0 and EDAT_KEY_1, "#" starts a comment.
// Only the format is checked; the values are never logged or shown. Empty: no such file.
Status check_keys(const fs::path& file);

// The files the port needs and where they come from (shown when some are missing).
std::wstring files_help();

}  // namespace launcher
