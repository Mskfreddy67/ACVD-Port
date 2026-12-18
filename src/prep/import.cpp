// Keyless preparation, the player path: files the player decrypted (for example with RPCS3's
// Utilities > Decrypt PS3 Binaries) and the plain files that come with them, each verified by
// SHA-256 against common/known_inputs.h, become the prepared inputs of the recompilers and the
// runtime: eboot.elf, lle/<module>.elf (relocated to their fixed slots) and the dev_flash files
// the game reads. Nothing is decrypted here.
#include <cstdio>
#include <cstdlib>

#include "common/known_inputs.h"
#include "prep/formats.h"

namespace ac4::prep {

namespace {

namespace ki = ac4::inputs;

// Checks `p` against a known file; the reason names the file, where it was looked for and what is
// wrong with it.
std::string verify(const fs::path& p, const ki::Known& k, const std::string& what) {
  std::error_code ec;
  if (!fs::is_regular_file(p, ec)) throw std::runtime_error(what + " not found: " + p.string());
  std::string h = crypto::sha256_file_hex(p.string());
  if (h != k.sha256 && std::getenv("ACVD_ALLOW_UNVERIFIED")) {  // the launcher's player chose to go on with an untested version
    std::fprintf(stderr, "warning: %s is not the tested file (sha256 %s, tested %s): going on, crashes or slow running are possible\n",
                 what.c_str(), h.c_str(), k.sha256);
    return h;
  }
  if (h != k.sha256)
    throw std::runtime_error(strprintf("%s is not the expected file (%llu bytes, sha256 %s; expected %llu bytes, sha256 %s): %s",
                                       what.c_str(), (unsigned long long)fs::file_size(p, ec), h.c_str(),
                                       (unsigned long long)k.size, k.sha256, p.string().c_str()));
  return h;
}

void copy_verified(const fs::path& from, const fs::path& to) {
  std::vector<u8> d = read_file(from);
  write_file(to, d);
}

}  // namespace

std::string import_inputs(const ImportInputs& in, const fs::path& out, const fs::path& flash_out) {
  fs::path mp3 = in.flash_mp3.empty() ? in.flash_atrac.parent_path() / ki::kFlashMp3.name : in.flash_mp3;
  for (const fs::path& p : {in.disc, in.eboot_elf.parent_path(), in.modules_dir, in.flash_atrac.parent_path(), mp3.parent_path()})
    if (!p.empty()) add_protected_root(p);  // inputs are only read
  std::string m = "# acvd-prep manifest (keyless import of the player's decrypted files; machine-local)\n";

  // The disc folder: read in place by the runtime for the game's assets.
  fs::path sfo_path = in.disc / "PS3_GAME" / "PARAM.SFO";
  std::error_code ec;
  if (!fs::is_regular_file(sfo_path, ec)) throw std::runtime_error("not a PS3 disc folder (PS3_GAME/PARAM.SFO missing): " + in.disc.string());
  auto sfo = parse_sfo(read_file(sfo_path));
  auto str = [&](const char* k) {
    auto it = sfo.find(k);
    return it != sfo.end() && std::holds_alternative<std::string>(it->second) ? std::get<std::string>(it->second) : std::string();
  };
  std::string title_id = str("TITLE_ID"), version = str("VERSION");
  const bool lenient = std::getenv("ACVD_ALLOW_UNVERIFIED") != nullptr;
  if (title_id == ki::kAcvdTitleIdEu && lenient)
    std::fprintf(stderr, "warning: the European disc (%s) has not been tested: going on\n", title_id.c_str());
  else if (title_id == ki::kAcvdTitleIdEu)
    throw std::runtime_error("the disc folder holds the European disc (" + title_id + "); the port supports the USA disc " +
                             ki::kTitleId + " so far");
  if (title_id != ki::kTitleId && title_id != ki::kAcvdTitleIdEu)
    throw std::runtime_error("the disc folder holds " + title_id + ", not " + ki::kTitleName + " (" + ki::kTitleId + ")");
  if (version != ki::kDiscVersion && lenient)
    std::fprintf(stderr, "warning: disc version %s has not been tested: going on\n", version.c_str());
  else if (version != ki::kDiscVersion)
    throw std::runtime_error("the disc folder is disc version " + version + "; the port supports disc version " + ki::kDiscVersion);
  m += "[disc PARAM.SFO]\n" + sfo_to_text(sfo);

  // The executable.
  std::string eh = verify(in.eboot_elf, ki::kEbootElf, "the decrypted executable (EBOOT.elf)");
  copy_verified(in.eboot_elf, out / "eboot.elf");
  m += strprintf("[inputs]\nEBOOT.elf sha256=%s\n", eh.c_str());
  m += strprintf("[outputs]\neboot.elf size=%llu sha256=%s\n", (unsigned long long)fs::file_size(in.eboot_elf, ec), eh.c_str());

  // The system modules: relocated to their slots, as the recompiler and runtime expect them.
  std::string lle;
  for (int i = 0; i < ki::kModuleCount; ++i) {
    std::string name = ki::kModules[i];
    const ki::Known* k = ki::module(name);
    fs::path p = in.modules_dir / k->name;
    if (!fs::is_regular_file(p, ec)) throw std::runtime_error("the decrypted system module " + std::string(k->name) + " not found: " + p.string());
    std::string h = crypto::sha256_file_hex(p.string());
    if (h != k->sha256) {
      std::string other = ki::module_other_version(name, h);
      throw std::runtime_error(other.empty() ? strprintf("%s is not the expected decrypted module of system software %s (sha256 %s): %s", k->name,
                                                         ki::kSystemSoftware, h.c_str(), p.string().c_str())
                                             : strprintf("%s comes from system software %s; the port needs %s: %s", k->name, other.c_str(),
                                                         ki::kSystemSoftware, p.string().c_str()));
    }
    u32 base = kLleBase + u32(i) * kLleSlot;
    std::string log;
    std::vector<u8> img = relocate_prx(read_file(p), base, &log);
    write_file(out / "lle" / (name + ".elf"), img);
    auto ih = crypto::sha256(img.data(), img.size());
    lle += strprintf("%s base=0x%08x prx_sha256=%s elf_sha256=%s\n", name.c_str(), base, h.c_str(), hex(ih.data(), 32).c_str());
  }
  write_text(out / "lle" / "manifest.txt", lle);
  m += "[system modules " + std::string(ki::kSystemSoftware) + "]\n" + lle;

  // The dev_flash files the game reads: the ATRAC3plus decoder and FMOD's MP3 decoder.
  m += "[dev_flash]\n";
  for (const auto& [from, k] : {std::pair<fs::path, const ki::Known*>{in.flash_atrac, &ki::kFlashAtrac}, {mp3, &ki::kFlashMp3}}) {
    std::string fh = verify(from, *k, k->name);
    copy_verified(from, flash_out / "sys" / "external" / k->name);
    m += strprintf("sys/external/%s sha256=%s\n", k->name, fh.c_str());
  }

  write_text(out / "manifest.txt", m);
  return m;
}

}  // namespace ac4::prep
