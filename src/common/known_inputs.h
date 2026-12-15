// The player's inputs in the keyless setup (PACKAGING.md): the disc folder (read in place) and the
// files the player decrypted with their own tools (RPCS3: File > Install Firmware, then Utilities >
// Decrypt PS3 Binaries, or `rpcs3 --decrypt`). Each file is accepted only with its SHA-256; the
// port holds no keys and decrypts nothing.
#pragma once
#include <string>

#include "common/bytes.h"

namespace ac4::inputs {

struct Known {
  const char* name;    // file name as RPCS3 writes it
  const char* sha256;  // lower-case hex
  u64 size;
};

// The game: ARMORED CORE: VERDICT DAY, USA disc BLUS31194, disc version 01.00 (the only one tested;
// the EUR disc BLES01898 has other files and is refused until someone verifies it).
constexpr const char* kTitleName = "ARMORED CORE: VERDICT DAY";
constexpr const char* kTitleId = "BLUS31194";
constexpr const char* kDiscVersion = "01.00";

constexpr const char* kAcvdTitleIdUs = "BLUS31194";  // North America
constexpr const char* kAcvdTitleIdEu = "BLES01898";  // Europe (not supported yet)
constexpr const char* kAcvdTitleName = "ARMORED CORE: VERDICT DAY";

// PS3_GAME/PARAM.SFO, PS3_GAME/USRDIR/EBOOT.BIN (encrypted, as on the disc) and its decryption.
extern const Known kParamSfo;
extern const Known kEbootBin;
extern const Known kEbootElf;

// The system modules run natively, in load order (each gets the next fixed address slot), as
// decrypted from PS3 system software 4.93: RPCS3 writes <name>.prx next to <name>.sprx in
// dev_flash/sys/external.
constexpr const char* kSystemSoftware = "4.93";
constexpr int kModuleCount = 11;
extern const char* const kModules[kModuleCount];
// The accepted 4.93 decryption of a module (nullptr: not one of kModules).
const Known* module(const std::string& name);
// The system software version a decrypted module comes from when it is not the accepted one, as
// far as known ("4.89"); "" when unknown.
std::string module_other_version(const std::string& name, const std::string& sha256);

// dev_flash/sys/external/flashATRAC.pic: not encrypted, the same in every version; the ATRAC3plus
// decoder reads it at run time. ACVD's FMOD also opens dev_flash/sys/external/flashMP3.pic (its
// SPU MP3 decoder; most sound banks are MP3) and runs without sound when it is missing (vfs.cpp).
extern const Known kFlashAtrac;
extern const Known kFlashMp3;

// The PS3 system software update file 4.93 (PS3UPDAT.PUP) the modules above come from: known so the
// setup can say "this is the right file"; another 4.93 download with a different hash still works
// when the decrypted modules match.
extern const Known kPup493;

}  // namespace ac4::inputs
