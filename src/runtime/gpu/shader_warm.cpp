// Shader warm-up: compiles the game's shader programs into the shader cache before they are needed
// (a program compiled at its first use stops the game for 0.1-0.3 s, whole groups at a scene start
// for seconds). The programs are read from the player's own game archives: shader bundles (BND3) in
// dvdbnd_layer0.bdt. The HLSL comes from the same translators with the same inputs as at run time,
// so the cache keys match. The launcher runs it once (acvd --warm-shaders); the game also starts it
// in the background, for installations whose cache is not complete.
#include "runtime/gpu/shader_warm.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "runtime/config.h"
#include "runtime/gpu/d3d11_device.h"
#include "runtime/gpu/fp_hlsl.h"
#include "runtime/gpu/vp_hlsl.h"
#include "runtime/log.h"
#include "zlib.h"

namespace rt::gpu {
namespace {

using Bytes = std::vector<u8>;

struct Job {
  bool vertex = false;
  Bytes code;
  FpEnv env;
};

// A big-endian word; reads past the end throw (a damaged or different archive ends the warm-up).
u32 be32(const Bytes& b, size_t at) {
  if (at + 4 > b.size()) throw std::runtime_error("unexpected end of a shader archive");
  return u32(b[at]) << 24 | u32(b[at + 1]) << 16 | u32(b[at + 2]) << 8 | b[at + 3];
}
Bytes slice(const Bytes& b, size_t at, size_t n) {
  if (at > b.size() || n > b.size() - at) throw std::runtime_error("unexpected end of a shader archive");
  return Bytes(b.begin() + ptrdiff_t(at), b.begin() + ptrdiff_t(at + n));
}

Bytes read_range(std::ifstream& f, u64 at, u64 n) {
  Bytes b(n);
  f.clear();
  f.seekg(std::streamoff(at));
  if (!f.read(reinterpret_cast<char*>(b.data()), std::streamsize(n))) throw std::runtime_error("cannot read a shader archive");
  return b;
}

// Bundles that hold shaders, by the archive's name hash (h = h * 37 + c over the lower-case path):
// shader/boot_shader.bnd, the start-up bundle (it holds flver_shader.bnd and filter_shader.bnd), the
// bundle with static_shader.bnd and debug_shader.bnd, and the effects' shaders.
constexpr u32 kBundles[] = {0xda7611a9, 0x98db4845, 0x611874d4, 0xe4422271};

bool ends_with(const std::string& s, const char* tail) {
  const size_t n = std::strlen(tail);
  return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

// The textures a program is given, told by its file name (they are bound at run time; the program
// itself does not say). Measured on the shaders of played sessions.
enum Kinds : u32 { kUsual = 0, kCube = 1, kShadow = 2 };
u32 kinds_of(const std::string& path) {
  const std::string name = path.substr(path.find_last_of("\\/") + 1);
  if (name.find("cubemap") != std::string::npos || name.find("cubetex") != std::string::npos) return kCube;
  return name.find("shadow") != std::string::npos ? kShadow : kUsual;
}

using Programs = std::map<Bytes, u32>;  // program file -> Kinds (the same file occurs under several names)

// The .vpo / .fpo programs of a bundle, and of the shader bundles inside it.
void collect(const Bytes& b, Programs* vps, Programs* fps, int depth = 0) {
  if (b.size() < 32 || std::memcmp(b.data(), "BND3", 4) != 0 || depth > 2) return;
  const bool short_entry = b[12] == 0x2c;  // entries without an id
  const u32 count = be32(b, 16), stride = short_entry ? 20 : 24;
  for (u32 i = 0; i < count; ++i) {
    const size_t e = 32 + size_t(i) * stride;
    const u32 flags = be32(b, e), size = be32(b, e + 4), offset = be32(b, e + 8);
    const u32 name_at = be32(b, e + (short_entry ? 12 : 16)), unpacked = be32(b, e + (short_entry ? 16 : 20));
    std::string name;
    for (size_t k = name_at; k < b.size() && b[k]; ++k) name += char(b[k] >= 'A' && b[k] <= 'Z' ? b[k] + 32 : b[k]);
    const bool vp = ends_with(name, ".vpo"), fp = ends_with(name, ".fpo"), nested = ends_with(name, "shader.bnd");
    if (!vp && !fp && !nested) continue;
    Bytes data = slice(b, offset, size);
    if (flags >> 24 == 3) {  // zlib
      if (unpacked > (64u << 20)) throw std::runtime_error("implausible size in a shader archive");
      Bytes out(unpacked);
      uLongf n = unpacked;
      if (uncompress(out.data(), &n, data.data(), uLong(data.size())) != Z_OK || n != unpacked)
        throw std::runtime_error("cannot unpack " + name);
      data = std::move(out);
    }
    if (nested) collect(data, vps, fps, depth + 1);
    else (*(vp ? vps : fps))[std::move(data)] |= kinds_of(name);
  }
}

// Jobs from a program file: a wrapper whose second word is the offset of a Cg binary program.
void add_jobs(const Bytes& file, u32 kinds, bool vertex, std::vector<Job>* jobs) {
  const u32 cg = be32(file, 4);
  const u32 program = be32(file, cg + 20), size = be32(file, cg + 24), ucode = be32(file, cg + 28);
  Job j;
  j.vertex = vertex;
  j.code = slice(file, size_t(cg) + ucode, size);
  if (vertex) {
    jobs->push_back(std::move(j));
    return;
  }
  // Cg fragment program: ..., register count (+18), output from H0 (+19), depth replace (+20).
  if (size_t(cg) + program + 21 > file.size()) throw std::runtime_error("unexpected end of a shader program");
  j.env.fp32_exports = file[cg + program + 19] == 0;
  j.env.depth_export = file[cg + program + 20] != 0;
  for (u32 u = 0; u < 16; ++u) j.env.tex_dim[u] = usual_tex_kind(u);
  if (kinds & kCube) j.env.tex_dim[0] = j.env.tex_dim[1] = 4;
  jobs->push_back(j);
  if (kinds & kShadow) {  // the shadow map in unit 12 with the depth compare on
    j.env.tex_dim[12] = 5;
    jobs->push_back(std::move(j));
  }
}

std::vector<Job> read_programs(const std::string& disc_root, u32* programs) {
  const std::filesystem::path bind = std::filesystem::path(disc_root) / "PS3_GAME" / "USRDIR" / "bind";
  std::ifstream index_file(bind / "dvdbnd5_layer0.bhd", std::ios::binary), data(bind / "dvdbnd_layer0.bdt", std::ios::binary);
  if (!index_file || !data) throw std::runtime_error("the game's archives were not found in " + bind.string());
  const Bytes index((std::istreambuf_iterator<char>(index_file)), std::istreambuf_iterator<char>());
  if (index.size() < 24 || std::memcmp(index.data(), "BHD5", 4) != 0) throw std::runtime_error("unknown archive index");
  Programs vps, fps;
  const u32 buckets = be32(index, 16), table = be32(index, 20);
  for (u32 i = 0; i < buckets; ++i) {
    const u32 n = be32(index, table + 8 * size_t(i)), at = be32(index, table + 8 * size_t(i) + 4);
    for (u32 k = 0; k < n; ++k) {
      const size_t e = at + 16 * size_t(k);
      const u32 hash = be32(index, e), size = be32(index, e + 4);
      if (std::find(std::begin(kBundles), std::end(kBundles), hash) == std::end(kBundles) || size > (64u << 20)) continue;
      collect(read_range(data, u64(be32(index, e + 8)) << 32 | be32(index, e + 12), size), &vps, &fps);
    }
  }
  std::vector<Job> jobs;
  for (const auto& [file, kinds] : vps) add_jobs(file, kinds, true, &jobs);
  for (const auto& [file, kinds] : fps) add_jobs(file, kinds, false, &jobs);
  *programs = u32(vps.size() + fps.size());
  return jobs;
}

bool compile(const Job& j, bool* was_cached) {
  std::string src;
  if (j.vertex) {
    if (j.code.size() % 16 || j.code.size() / 16 > kVpSlots) return false;
    std::vector<u32> slots(kVpSlots * 4, 0);
    for (size_t i = 0; i < j.code.size() / 4; ++i) slots[i] = be32(j.code, 4 * i);
    VpInfo info;
    src = vp_to_hlsl(slots.data(), 0, &info);
    if (!info.error.empty()) return false;
  } else {
    FpInfo info;
    src = fp_to_hlsl(j.code.data(), u32(j.code.size()), j.env, &info);
    if (!info.error.empty()) return false;
  }
  ID3DBlob* b = compile_hlsl(src, "main", j.vertex ? "vs_5_0" : "ps_5_0", true, was_cached);
  if (!b) return false;
  b->Release();
  return true;
}

}  // namespace

WarmResult warm_shaders(const std::string& disc_root, u32 threads, bool background, const std::atomic<bool>* stop) {
  WarmResult r;
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<Job> jobs;
  try {
    jobs = read_programs(disc_root, &r.programs);
  } catch (const std::exception& e) {
    r.error = e.what();
    return r;
  }
  r.variants = u32(jobs.size());
  std::atomic<size_t> next{0};
  std::atomic<u32> compiled{0}, cached{0}, failed{0}, done{0};
  auto worker = [&] {
    if (background) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    for (size_t k; !(stop && stop->load()) && (k = next.fetch_add(1)) < jobs.size();) {
      bool was_cached = false;
      if (!compile(jobs[k], &was_cached)) ++failed;
      else ++(was_cached ? cached : compiled);
      if (const u32 n = ++done; !background && (n % 10 == 0 || n == jobs.size())) {  // the launcher's progress bar
        std::printf("[%u/%u] shaders\n", n, u32(jobs.size()));
        std::fflush(stdout);
      }
    }
  };
  std::vector<std::thread> pool;
  r.threads = std::max(1u, threads);
  for (u32 i = 0; i < r.threads; ++i) pool.emplace_back(worker);
  for (auto& t : pool) t.join();
  r.compiled = compiled;
  r.cached = cached;
  r.failed = failed;
  r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return r;
}

std::string describe(const WarmResult& w) {
  if (!w.error.empty()) return "shader warm-up: " + w.error;
  return ac4::strprintf("shader warm-up: %u programs in %u variants, %u compiled, %u already cached, %u failed; %.1f s on %u threads", w.programs,
                        w.variants, w.compiled, w.cached, w.failed, w.seconds, w.threads);
}

}  // namespace rt::gpu
