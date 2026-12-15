// Local preparation: PARAM.SFO, PRX relocation, the import of the player's decrypted files and SPU
// code records.
#pragma once
#include <map>
#include <string>
#include <variant>
#include <vector>

#include "common/bytes.h"
#include "common/crypto.h"
#include "common/file.h"

namespace ac4::prep {

// ---- PARAM.SFO (little-endian) ----
using SfoValue = std::variant<std::string, u32>;
std::map<std::string, SfoValue> parse_sfo(const std::vector<u8>& data);
std::string sfo_to_text(const std::map<std::string, SfoValue>& sfo);

// Relocates a decrypted PRX to a fixed base; returns a position-dependent ELF image.
std::vector<u8> relocate_prx(const std::vector<u8>& prx, u32 base, std::string* log);
// Module i at kLleBase + i * kLleSlot. AC4's executable maps 0x10000-0xF0C000 and
// 0x10000000-0x15DE3000 (SPU-shared segments), so the slots lie between them (up to 22 modules).
constexpr u32 kLleBase = 0x0A000000, kLleSlot = 0x00400000;

// ---- keyless import (import.cpp): the player's files, verified by SHA-256 ----
// Where the player's decrypted files are: searched by name in the decrypted-files folder (and the
// folders below it); EBOOT.elf also next to EBOOT.BIN in the disc folder. Empty paths: not found.
struct Found {
  fs::path eboot_elf;     // EBOOT.elf (decrypted PS3_GAME/USRDIR/EBOOT.BIN)
  fs::path modules[11];   // <module>.prx (ac4::inputs::kModules order)
  fs::path flash_atrac;   // flashATRAC.pic
  fs::path flash_mp3;     // flashMP3.pic
};
fs::path find_input(const fs::path& dir, const std::string& name);
Found find_inputs(const fs::path& disc, const fs::path& files);
// The disc folder: BLUS31194, disc version 01.00, its EBOOT.BIN by hash, the data archive present.
std::string check_disc(const fs::path& disc);
// Every problem (one "  - ..." line each), or "" when everything matches; throw_first: throw at the first.
std::string check_inputs(const fs::path& disc, const Found& f, bool throw_first);
// Writes <data>/game/BLUS31194/{eboot.elf, lle/*.elf, manifest.txt}, <data>/game/dev_flash/sys/external/*.pic
// and <data>/config/disc_root.txt; returns the manifest. Throws with a precise reason on a missing or wrong file.
std::string import_inputs(const fs::path& disc, const Found& f, const fs::path& data);

// ---- settings and feedback (tester.cpp) ----
// settings.ini defaults for a tester (created when missing: borderless, fps cap 60 = 60 in menus and
// the game's own 30 in missions, render_scale from the primary display's height). Returns a note.
std::string write_default_settings(const fs::path& file);
// The feedback zip (make-report): newest run log trimmed, settings.ini, perf summary, system info.
std::string make_report(const fs::path& install, const fs::path& out_zip);

// ---- SPU code records from the SPU code manifest (spu_records.cpp) ----
struct SpuRecordStats {
  size_t written = 0, unchanged = 0, skipped = 0;
  size_t partial = 0;  // rebuilt without the ranges of another input version
  std::string notes;  // sources missing or with other hashes
};
SpuRecordStats rebuild_spu_records(const fs::path& manifest, const fs::path& prepared, const fs::path& out_dir);

}  // namespace ac4::prep
