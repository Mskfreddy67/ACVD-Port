// SDATA decryption (sdata.h). Layout: NPD header (0x80), EDAT header (flags, block size, plain
// size), hashes and signatures up to 0x100, then the blocks. Every block is AES-128-CBC with its own
// key: E(dev_hash ^ SDAT_KEY, dev_hash[0..12] || be32(block)), itself AES-128-CBC encrypted with
// EDAT_KEY_0 when the encrypted-key flag is set; the IV is the NPD digest.
#include "runtime/sdata.h"

#include <cstring>

#include "common/crypto.h"

namespace rt::sdata {
namespace {

constexpr u32 FLAG_COMPRESSED = 0x00000001;
constexpr u32 FLAG_PLAIN = 0x00000002;          // blocks are not encrypted
constexpr u32 FLAG_ENCRYPTED_KEY = 0x00000008;  // the block key is encrypted with EDAT_KEY
constexpr u32 FLAG_META_PER_BLOCK = 0x00000020; // 0x20 bytes of metadata precede each block
constexpr u32 FLAG_SDAT = 0x01000000;

constexpr u8 SDAT_KEY[16] = {0x0D, 0x65, 0x5E, 0xF8, 0xE6, 0x74, 0xA9, 0x8A, 0xB8, 0x50, 0x5C, 0xFA, 0x7D, 0x01, 0x29, 0x33};
constexpr u8 EDAT_KEY_0[16] = {0xBE, 0x95, 0x9C, 0xA8, 0x30, 0x8D, 0xEF, 0xA2, 0xE5, 0xE1, 0x80, 0xC6, 0x37, 0x12, 0xA9, 0xAE};
constexpr u8 EDAT_KEY_1[16] = {0x4C, 0xA9, 0xC1, 0x4B, 0x01, 0xC9, 0x53, 0x09, 0x96, 0x9B, 0xEC, 0x68, 0xAA, 0x0B, 0xC0, 0x81};
constexpr u8 ZERO16[16] = {};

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

  u8 crypt_key[16];
  for (int i = 0; i < 16; i++) crypt_key[i] = dev_hash[i] ^ SDAT_KEY[i];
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
    if (flags & FLAG_ENCRYPTED_KEY) ac4::crypto::aes128_cbc_decrypt(version == 4 ? EDAT_KEY_1 : EDAT_KEY_0, ZERO16, key, key, 16);

    if (flags & FLAG_PLAIN) std::memcpy(buf.data(), d + off, padded);
    else ac4::crypto::aes128_cbc_decrypt(key, iv, d + off, buf.data(), padded);
    std::memcpy(out.data() + i * bsize, buf.data(), len);
  }
  return true;
}

}  // namespace rt::sdata
