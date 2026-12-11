// Thin wrappers over Windows CNG (bcrypt): the hashes that check the player's files and the AES
// that decrypts the game's SDATA files. All functions throw std::runtime_error on failure.
#pragma once
#include <array>
#include <map>
#include <string>
#include <vector>

#include "common/bytes.h"

namespace ac4::crypto {

std::array<u8, 20> sha1(const void* data, size_t len);
std::array<u8, 32> sha256(const void* data, size_t len);
std::string sha256_file_hex(const std::string& path);

// AES-128: one block in ECB mode, and CBC decryption of `len` bytes (a multiple of 16).
void aes128_ecb_encrypt(const u8 key[16], const u8 in[16], u8 out[16]);
void aes128_cbc_decrypt(const u8 key[16], const u8 iv[16], const u8* in, u8* out, size_t len);

}  // namespace ac4::crypto
