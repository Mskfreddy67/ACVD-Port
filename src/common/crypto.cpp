#include "common/crypto.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#include <cstdio>
#include <fstream>
#include <stdexcept>

namespace ac4::crypto {
namespace {

#ifndef NT_SUCCESS
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#endif

void check(NTSTATUS st, const char* what) {
  if (!NT_SUCCESS(st)) throw std::runtime_error(strprintf("bcrypt %s failed: 0x%08lx", what, (unsigned long)st));
}

template <size_t N>
std::array<u8, N> hash_with(const wchar_t* algname, const void* data, size_t len) {
  BCRYPT_ALG_HANDLE alg = nullptr;
  check(BCryptOpenAlgorithmProvider(&alg, algname, nullptr, 0), "open hash");
  std::array<u8, N> out{};
  NTSTATUS st = BCryptHash(alg, nullptr, 0, (PUCHAR)data, (ULONG)len, out.data(), (ULONG)N);
  BCryptCloseAlgorithmProvider(alg, 0);
  check(st, "hash");
  return out;
}

// AES-128 with the given key in ECB mode; each call is one CNG key (SDATA needs few).
struct Aes {
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_KEY_HANDLE key = nullptr;
  explicit Aes(const u8 k[16]) {
    check(BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0), "open aes");
    check(BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0),
          "aes ecb");
    check(BCryptGenerateSymmetricKey(alg, &key, nullptr, 0, (PUCHAR)k, 16, 0), "aes key");
  }
  ~Aes() {
    if (key) BCryptDestroyKey(key);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  }
  void run(bool enc, const u8* in, u8* out, size_t len) {
    ULONG n = 0;
    NTSTATUS st = enc ? BCryptEncrypt(key, (PUCHAR)in, (ULONG)len, nullptr, nullptr, 0, out, (ULONG)len, &n, 0)
                      : BCryptDecrypt(key, (PUCHAR)in, (ULONG)len, nullptr, nullptr, 0, out, (ULONG)len, &n, 0);
    check(st, enc ? "aes encrypt" : "aes decrypt");
  }
};

}  // namespace

void aes128_ecb_encrypt(const u8 key[16], const u8 in[16], u8 out[16]) { Aes(key).run(true, in, out, 16); }

void aes128_cbc_decrypt(const u8 key[16], const u8 iv[16], const u8* in, u8* out, size_t len) {
  if (len % 16) throw std::runtime_error("aes128_cbc_decrypt: length is not a multiple of 16");
  std::vector<u8> plain(len);
  Aes(key).run(false, in, plain.data(), len);
  const u8* prev = iv;
  for (size_t i = 0; i < len; i += 16) {
    for (int j = 0; j < 16; j++) plain[i + j] ^= prev[j];
    prev = in + i;  // the ciphertext block (read before `out` may overwrite it when in == out)
  }
  std::copy(plain.begin(), plain.end(), out);
}

std::array<u8, 20> sha1(const void* data, size_t len) { return hash_with<20>(BCRYPT_SHA1_ALGORITHM, data, len); }
std::array<u8, 32> sha256(const void* data, size_t len) { return hash_with<32>(BCRYPT_SHA256_ALGORITHM, data, len); }

std::string sha256_file_hex(const std::string& path) {
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE h = nullptr;
  check(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0), "open sha256");
  check(BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0), "create hash");
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open " + path);
  std::vector<char> buf(1 << 20);
  while (f) {
    f.read(buf.data(), (std::streamsize)buf.size());
    std::streamsize n = f.gcount();
    if (n > 0) check(BCryptHashData(h, (PUCHAR)buf.data(), (ULONG)n, 0), "hash data");
  }
  u8 out[32];
  check(BCryptFinishHash(h, out, 32, 0), "finish hash");
  BCryptDestroyHash(h);
  BCryptCloseAlgorithmProvider(alg, 0);
  return hex(out, 32);
}

}  // namespace ac4::crypto
