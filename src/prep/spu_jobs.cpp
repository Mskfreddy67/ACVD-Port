// SPU code records for the SPURS job binaries in the player's eboot.elf, found without running the
// game (findings 2026-12-26, "static survey"). A job binary starts with a 0x60-byte header ("JOBCRT
// Ver14" at +0x30, total size at +0x3c, code size at +0x40) followed by position-independent code.
// The main job manager loads a job at one of two places in local store: 0x7c00, or the top slot
// (0x3efa0 - size) & ~0x7f (this held for every job seen at a high address). Entry points: the
// job's entry (+0x60), every function prologue (stqd $lr,16($sp)) and every word after a return
// (bi $lr), each with its call closure: on the jobs the game ran this finds 98-99 % of the code it
// recorded. Jobs that the SPU code manifest already covers (records with code in the job's bytes)
// are skipped: the manifest has what the game ran there, and a second split of the same code into
// chunks would only add duplicates to compile. The records go to their own folder, translated as
// their own group (acvd-spurecomp).
#include <algorithm>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>

#include "prep/formats.h"
#include "spu/spu_isa.h"

namespace ac4::prep {

namespace {

constexpr u32 kHeader = 0x60;
constexpr char kMagic[] = "JOBCRT Ver14";
constexpr u32 kLowSlot = 0x7c00, kTopEnd = 0x3efa0;

u32 be32(const std::vector<u8>& d, size_t o) { return (u32(d[o]) << 24) | (u32(d[o + 1]) << 16) | (u32(d[o + 2]) << 8) | d[o + 3]; }

// eboot.elf byte ranges [off, off + len) of the manifest's records (ranges of 0x40 bytes and more:
// shorter ones are common instruction runs that the manifest may place anywhere).
std::vector<std::pair<size_t, size_t>> manifest_eboot_ranges(const fs::path& manifest) {
  std::vector<std::pair<size_t, size_t>> out;
  std::ifstream in(manifest);
  if (!in) return out;
  std::set<std::string> eboot;  // source indices of eboot.elf
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string kind;
    ls >> kind;
    if (kind == "source") {
      std::string idx, rel;
      ls >> idx >> rel;
      if (rel == "eboot.elf") eboot.insert(idx);
    } else if (kind == "record") {
      std::string name, entries, r;
      ls >> name >> entries;
      while (ls >> r) {
        size_t a = r.find(':'), b = r.find(':', a + 1), c = r.find(':', b + 1);
        if (c == std::string::npos || !eboot.count(r.substr(b + 1, c - b - 1))) continue;
        const u32 s = u32(std::stoul(r.substr(0, a), nullptr, 16)), e = u32(std::stoul(r.substr(a + 1, b - a - 1), nullptr, 16));
        if (e >= s + 0x40) out.push_back({std::stoul(r.substr(c + 1), nullptr, 16), e - s});
      }
    }
  }
  return out;
}

}  // namespace

SpuJobStats write_spu_job_records(const fs::path& prepared, const fs::path& manifest, const fs::path& out_dir) {
  const fs::path eboot = prepared / "eboot.elf";
  if (!fs::exists(eboot)) throw std::runtime_error("missing " + eboot.string());
  const std::vector<u8> d = read_file(eboot);
  SpuJobStats st;
  std::error_code ec;
  fs::create_directories(out_dir, ec);
  std::set<fs::path> keep;
  const auto known = manifest.empty() ? std::vector<std::pair<size_t, size_t>>{} : manifest_eboot_ranges(manifest);
  const size_t mlen = std::strlen(kMagic);
  for (size_t m = 0x30; m + mlen <= d.size(); ++m) {
    if (d[m] != 'J' || std::memcmp(d.data() + m, kMagic, mlen) != 0) continue;
    const size_t job = m - 0x30;
    if (m + 0x14 > d.size()) continue;
    const u32 size = be32(d, job + 0x3c), code = be32(d, job + 0x40);
    const u32 len = kHeader + code;
    if (code == 0 || code > size || size > 0x30000 || job + len > d.size()) continue;
    ++st.jobs;
    if (std::any_of(known.begin(), known.end(), [&](auto r) { return r.first >= job && r.first + r.second <= job + len; })) {
      ++st.covered;
      continue;
    }
    std::set<u32> slots{kLowSlot, (kTopEnd - size) & ~0x7fu};
    for (u32 base : slots) {
      if (base < 0x100 || base + len > spu::kLsSize) continue;
      std::vector<u8> ls(spu::kLsSize, 0);
      std::memcpy(ls.data() + base, d.data() + job, len);
      const u32 lo = base + kHeader, hi = base + len;
      std::set<u32> starts{lo};
      for (u32 a = lo; a + 4 <= hi; a += 4) {
        const u32 w = spu::ls_word(ls.data(), a);
        if (w == 0x24004080u) starts.insert(a);                      // stqd $lr,16($sp): a function's prologue
        if (w == 0x35000000u && a + 4 < hi) starts.insert(a + 4);   // after bi $lr: the next function
      }
      std::set<u64> seen;
      std::set<u32> entries;
      std::vector<std::pair<u32, u32>> lines;
      for (u32 s : starts)
        for (const spu::Chunk& c : spu::discover_closure(ls.data(), s)) {
          // Only chunks wholly inside the job's bytes (no walk into the zeros around it).
          if (!c.insns || std::any_of(c.ranges.begin(), c.ranges.end(), [&](auto r) { return r.first < lo || r.second > hi; })) continue;
          if (!seen.insert(spu::chunk_hash(ls.data(), c)).second) continue;
          entries.insert(c.entry);
          for (auto r : c.ranges) lines.push_back(r);
        }
      if (entries.empty()) continue;
      std::sort(lines.begin(), lines.end());
      std::vector<std::pair<u32, u32>> merged;
      for (auto r : lines) {
        if (!merged.empty() && r.first <= merged.back().second) merged.back().second = std::max(merged.back().second, r.second);
        else merged.push_back(r);
      }
      std::vector<u8> out;
      auto put32 = [&](u32 v) {
        for (int i = 0; i < 4; ++i) out.push_back(u8(v >> (8 * i)));
      };
      out.insert(out.end(), {'S', 'P', 'U', 'R', 'E', 'C', '1', 0});
      put32(u32(entries.size()));
      put32(u32(merged.size()));
      for (u32 e : entries) put32(e);
      for (auto [s, e] : merged) {
        put32(s);
        put32(e);
      }
      for (auto [s, e] : merged) out.insert(out.end(), ls.begin() + s, ls.begin() + e);
      // Named by the record's own hash: the jobs share their start-up code, so their first chunks are alike.
      const auto h = crypto::sha256(out.data(), out.size());
      std::string name;
      for (int i = 0; i < 8; ++i) name += strprintf("%02x", h[i]);
      const fs::path dst = out_dir / (name + "j.spurec");
      keep.insert(dst);
      ++st.records;
      st.chunks += seen.size();
      if (fs::exists(dst, ec) && read_file(dst) == out) {
        ++st.unchanged;
        continue;
      }
      write_file(dst, out);
      ++st.written;
    }
  }
  for (const auto& e : fs::directory_iterator(out_dir, ec))  // records of an older scan go
    if (e.path().extension() == ".spurec" && !keep.count(e.path())) fs::remove(e.path(), ec);
  return st;
}

}  // namespace ac4::prep
