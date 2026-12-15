// SDATA decryption (sdata.h). Layout: NPD header (0x80), EDAT header (flags, block size, plain
// size), hashes and signatures up to 0x100, then the blocks. Every block is AES-128-CBC with its own
// key: E(dev_hash ^ SDAT_KEY, dev_hash[0..12] || be32(block)), itself AES-128-CBC encrypted with
// EDAT_KEY_0 when the encrypted-key flag is set; the IV is the NPD digest.
//
// The three keys are not part of this source: the player supplies them in keys.txt (see
// README), read from <data>\config\keys.txt or next to the executable. Decrypted files are
// cached (sys_fs.cpp), so the keys are needed once per installation.
#include "runtime/sdata.h"

#include <windows.h>

#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "common/crypto.h"
#include "runtime/config.h"

namespace rt::sdata {
namespace {

constexpr u32 FLAG_COMPRESSED = 0x00000001;
constexpr u32 FLAG_PLAIN = 0x00000002;          // blocks are not encrypted
constexpr u32 FLAG_ENCRYPTED_KEY = 0x00000008;  // the block key is encrypted with EDAT_KEY
constexpr u32 FLAG_META_PER_BLOCK = 0x00000020; // 0x20 bytes of metadata precede each block
constexpr u32 FLAG_SDAT = 0x01000000;

constexpr u8 ZERO16[16] = {};

// keys.txt: lines "NAME = 32 hex digits" for SDAT_KEY, EDAT_KEY_0 and EDAT_KEY_1; "#" starts a
// comment.
struct Keys {
  u8 sdat[16] = {}, edat0[16] = {}, edat1[16] = {};
  bool ok = false;
  std::string path;  // where keys.txt was looked for first (for the error message)
};

bool parse_hex16(const std::string& s, u8* out) {
  std::string h;
  for (char ch : s)
    if (std::isxdigit(static_cast<unsigned char>(ch))) h += ch;
    else if (ch != ' ' && ch != '\t') return false;
  if (h.size() != 32) return false;
  for (int i = 0; i < 16; ++i) out[i] = u8(std::stoul(h.substr(2 * i, 2), nullptr, 16));
  return true;
}

const Keys& keys() {
  static const Keys k = [] {
    namespace fs = std::filesystem;
    Keys r;
    std::vector<fs::path> where{fs::path(cfg().data_dir) / "config" / "keys.txt"};
    wchar_t exe[MAX_PATH];
    if (DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH); n && n < MAX_PATH) where.push_back(fs::path(exe).parent_path() / "keys.txt");
    r.path = where[0].string();
    for (const fs::path& p : where) {
      std::ifstream f(p);
      if (!f) continue;
      bool have[3] = {};
      for (std::string line; std::getline(f, line);) {
        if (size_t c = line.find('#'); c != std::string::npos) line.resize(c);
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string name = line.substr(0, eq);
        name.erase(0, name.find_first_not_of(" \t"));
        name.erase(name.find_last_not_of(" \t\r") + 1);
        const std::string value = line.substr(eq + 1);
        if (name == "SDAT_KEY") have[0] = parse_hex16(value, r.sdat);
        else if (name == "EDAT_KEY_0") have[1] = parse_hex16(value, r.edat0);
        else if (name == "EDAT_KEY_1") have[2] = parse_hex16(value, r.edat1);
      }
      if (have[0] && have[1] && have[2]) {
        r.ok = true;
        r.path = p.string();
        break;
      }
    }
    return r;
  }();
  return k;
}

u32 be32at(const u8* p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }
u64 be64at(const u8* p) { return u64(be32at(p)) << 32 | be32at(p + 4); }

}  // namespace

bool is_sdata(const u8* head, size_t len) {
  return len >= 0x90 && std::memcmp(head, "NPD\0", 4) == 0 && (be32at(head + 0x80) & FLAG_SDAT);
}

bool decrypt(const std::vector<u8>& in, std::vector<u8>& out, std::string& err) {
  if (!is_sdata(in.data(), in.size())) return err = "not an SDATA file", false;
  const u8* d = in.data();
  u32 version = be32at(d + 4);
  const u8* digest = d + 0x40;
  const u8* dev_hash = d + 0x60;
  u32 flags = be32at(d + 0x80), bsize = be32at(d + 0x84);
  u64 fsize = be64at(d + 0x88);
  if (flags & FLAG_COMPRESSED) return err = "compressed SDATA is not supported", false;
  if (!bsize || bsize % 16) return err = "bad block size", false;
  const Keys& k = keys();
  if (!k.ok) return err = "no SDATA keys: put SDAT_KEY, EDAT_KEY_0 and EDAT_KEY_1 into " + k.path + " (see README)", false;

  u8 crypt_key[16];
  for (int i = 0; i < 16; i++) crypt_key[i] = dev_hash[i] ^ k.sdat[i];
  const u8* iv = version > 1 ? digest : ZERO16;
  u64 blocks = (fsize + bsize - 1) / bsize;
  u32 meta = (flags & FLAG_META_PER_BLOCK) ? 0x20 : 0x10;

  out.assign(fsize, 0);
  std::vector<u8> buf(bsize);
  for (u64 i = 0; i < blocks; i++) {
    u64 len = (i + 1 < blocks || fsize % bsize == 0) ? bsize : fsize % bsize;
    u64 padded = (len + 15) & ~u64(15);
    u64 off = (flags & FLAG_META_PER_BLOCK) ? 0x100 + i * (meta + bsize) + meta : 0x100 + blocks * 0x10 + i * bsize;
    if (off + padded > in.size()) return err = "truncated", false;

    u8 block_key[16] = {}, key[16];
    if (version > 1) std::memcpy(block_key, dev_hash, 12);
    block_key[12] = u8(i >> 24), block_key[13] = u8(i >> 16), block_key[14] = u8(i >> 8), block_key[15] = u8(i);
    ac4::crypto::aes128_ecb_encrypt(crypt_key, block_key, key);
    if (flags & FLAG_ENCRYPTED_KEY) ac4::crypto::aes128_cbc_decrypt(version == 4 ? k.edat1 : k.edat0, ZERO16, key, key, 16);

    if (flags & FLAG_PLAIN) std::memcpy(buf.data(), d + off, padded);
    else ac4::crypto::aes128_cbc_decrypt(key, iv, d + off, buf.data(), padded);
    std::memcpy(out.data() + i * bsize, buf.data(), len);
  }
  return true;
}

}  // namespace rt::sdata
