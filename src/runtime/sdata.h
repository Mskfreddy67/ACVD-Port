// SDATA files (NPD header, the EDAT format's "SDAT" variant): game data that LV2 decrypts when a
// file is opened with cellFsSdataOpen (ACVD: bind/script.bhd.sdat and script.bdt.sdat, the Lua
// scripts of its scenes). A plain open reads the encrypted bytes.
#pragma once
#include <string>
#include <vector>

#include "common/bytes.h"

namespace rt::sdata {

// True when `head` (the first 0x90 bytes or more of a file) is an SDATA header.
bool is_sdata(const u8* head, size_t len);

// Decrypts a whole SDATA file. Returns false with `err` set for anything it cannot decrypt
// (not SDATA, compressed blocks, truncated data).
bool decrypt(const std::vector<u8>& in, std::vector<u8>& out, std::string& err);

}  // namespace rt::sdata
