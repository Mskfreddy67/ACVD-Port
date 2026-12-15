// Keyless preparation, the player path: files the player decrypted (with their own RPCS3: Utilities >
// Decrypt PS3 Binaries, or `rpcs3 --decrypt`) and the plain files that come with them, each verified
// by SHA-256 against common/known_inputs.h, become the prepared inputs of the recompilers and the
// runtime: eboot.elf, lle/<module>.elf (relocated to their fixed slots) and the dev_flash files the
// game reads. Nothing is decrypted here. (Adapted from the AC4 port's ac4-prep import.)
#include <cstdio>

#include "common/known_inputs.h"
#include "prep/formats.h"

namespace ac4::prep {

namespace {

namespace ki = ac4::inputs;

std::string lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Checks `p` against a known file; the reason names the file, where it was looked for and what is
// wrong with it.
std::string verify(const fs::path& p, const ki::Known& k, const std::string& what) {
  std::error_code ec;
  if (p.empty() || !fs::is_regular_file(p, ec)) throw std::runtime_error(what + " not found" + (p.empty() ? "" : ": " + p.string()));
  std::string h = crypto::sha256_file_hex(p.string());
  if (h != k.sha256)
    throw std::runtime_error(strprintf("%s is not the expected file (%llu bytes, sha256 %s; expected %llu bytes, sha256 %s): %s",
                                       what.c_str(), (unsigned long long)fs::file_size(p, ec), h.c_str(),
                                       (unsigned long long)k.size, k.sha256, p.string().c_str()));
  return h;
}

}  // namespace

fs::path find_input(const fs::path& dir, const std::string& name) {
  std::error_code ec;
  if (dir.empty() || !fs::is_directory(dir, ec)) return {};
  std::string want = lower(name);
  for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
       it != fs::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) break;
    if (it.depth() > 5) {
      it.disable_recursion_pending();
      continue;
    }
    if (it->is_regular_file(ec) && lower(it->path().filename().string()) == want) return it->path();
  }
  return {};
}

std::string check_disc(const fs::path& disc) {
  std::error_code ec;
  fs::path sfo_path = disc / "PS3_GAME" / "PARAM.SFO";
  if (!fs::is_regular_file(sfo_path, ec))
    throw std::runtime_error("not a PS3 disc folder (PS3_GAME/PARAM.SFO missing): " + disc.string() +
                             " (give the folder that holds PS3_GAME, extracted from a decrypted ISO)");
  auto sfo = parse_sfo(read_file(sfo_path));
  auto str = [&](const char* k) {
    auto it = sfo.find(k);
    return it != sfo.end() && std::holds_alternative<std::string>(it->second) ? std::get<std::string>(it->second) : std::string();
  };
  if (str("TITLE_ID") == ki::kAcvdTitleIdEu)
    throw std::runtime_error("this is the European disc (BLES01898); the port is tested only with the USA disc BLUS31194 01.00");
  if (str("TITLE_ID") != ki::kTitleId)
    throw std::runtime_error("the disc folder holds " + str("TITLE_ID") + ", not " + ki::kTitleName + " (USA, " + ki::kTitleId + ")");
  if (str("VERSION") != ki::kDiscVersion)
    throw std::runtime_error("the disc folder is disc version " + str("VERSION") + "; the port supports disc version " + ki::kDiscVersion);
  fs::path bin = disc / "PS3_GAME" / "USRDIR" / "EBOOT.BIN";
  verify(bin, ki::kEbootBin, "the disc's PS3_GAME/USRDIR/EBOOT.BIN");
  fs::path bdt = disc / "PS3_GAME" / "USRDIR" / "bind" / "dvdbnd_layer0.bdt";
  if (!fs::is_regular_file(bdt, ec) || fs::file_size(bdt, ec) < (1ull << 30))
    throw std::runtime_error("the disc folder is incomplete (PS3_GAME/USRDIR/bind/dvdbnd_layer0.bdt missing or short): " + disc.string());
  return "[disc PARAM.SFO]\n" + sfo_to_text(sfo);
}

Found find_inputs(const fs::path& disc, const fs::path& files) {
  Found f;
  fs::path beside = disc / "PS3_GAME" / "USRDIR" / "EBOOT.elf";
  std::error_code ec;
  f.eboot_elf = find_input(files, "EBOOT.elf");
  if (f.eboot_elf.empty() && fs::is_regular_file(beside, ec)) f.eboot_elf = beside;
  for (int i = 0; i < ki::kModuleCount; ++i) f.modules[i] = find_input(files, ki::module(ki::kModules[i])->name);
  f.flash_atrac = find_input(files, ki::kFlashAtrac.name);
  f.flash_mp3 = find_input(files, ki::kFlashMp3.name);
  return f;
}

std::string check_inputs(const fs::path& disc, const Found& f, bool throw_first) {
  std::string problems;
  auto run = [&](auto fn) {
    try {
      fn();
    } catch (const std::exception& e) {
      if (throw_first) throw;
      problems += std::string("  - ") + e.what() + "\n";
    }
  };
  run([&] { check_disc(disc); });
  run([&] { verify(f.eboot_elf, ki::kEbootElf, "the decrypted executable EBOOT.elf (decrypt PS3_GAME/USRDIR/EBOOT.BIN)"); });
  for (int i = 0; i < ki::kModuleCount; ++i) {
    run([&] {
      const ki::Known* k = ki::module(ki::kModules[i]);
      std::error_code ec;
      if (f.modules[i].empty() || !fs::is_regular_file(f.modules[i], ec))
        throw std::runtime_error(std::string("the decrypted system module ") + k->name + " not found (decrypt dev_flash/sys/external/" +
                                 ki::kModules[i] + ".sprx of system software 4.93)");
      std::string h = crypto::sha256_file_hex(f.modules[i].string());
      if (h != k->sha256) {
        std::string other = ki::module_other_version(ki::kModules[i], h);
        throw std::runtime_error(other.empty() ? strprintf("%s is not the expected decrypted module of system software %s (sha256 %s): %s",
                                                           k->name, ki::kSystemSoftware, h.c_str(), f.modules[i].string().c_str())
                                               : strprintf("%s comes from system software %s; the port needs %s: %s", k->name,
                                                           other.c_str(), ki::kSystemSoftware, f.modules[i].string().c_str()));
      }
    });
  }
  run([&] { verify(f.flash_atrac, ki::kFlashAtrac, "flashATRAC.pic (dev_flash/sys/external)"); });
  run([&] { verify(f.flash_mp3, ki::kFlashMp3, "flashMP3.pic (dev_flash/sys/external)"); });
  return problems;
}

std::string import_inputs(const fs::path& disc, const Found& f, const fs::path& data) {
  for (const fs::path& p : {disc, f.eboot_elf.parent_path(), f.modules[0].parent_path(), f.flash_atrac.parent_path()})
    if (!p.empty()) add_protected_root(p);  // inputs are only read
  check_inputs(disc, f, true);
  fs::path out = data / "game" / ki::kTitleId, flash = data / "game" / "dev_flash" / "sys" / "external";
  std::string m = "# acvd-prep manifest (keyless import of the player's decrypted files; machine-local)\n" + check_disc(disc);

  write_file(out / "eboot.elf", read_file(f.eboot_elf));
  m += strprintf("[inputs]\nEBOOT.elf sha256=%s\n", ki::kEbootElf.sha256);

  // The system modules: relocated to their slots, as the recompiler and runtime expect them.
  std::string lle;
  for (int i = 0; i < ki::kModuleCount; ++i) {
    std::string name = ki::kModules[i];
    u32 base = kLleBase + u32(i) * kLleSlot;
    std::string log;
    std::vector<u8> img = relocate_prx(read_file(f.modules[i]), base, &log);
    write_file(out / "lle" / (name + ".elf"), img);
    auto ih = crypto::sha256(img.data(), img.size());
    lle += strprintf("%s base=0x%08x prx_sha256=%s elf_sha256=%s\n", name.c_str(), base, ki::module(name)->sha256, hex(ih.data(), 32).c_str());
  }
  write_text(out / "lle" / "manifest.txt", lle);
  m += "[system modules " + std::string(ki::kSystemSoftware) + "]\n" + lle;

  // The dev_flash files the game reads.
  write_file(flash / ki::kFlashAtrac.name, read_file(f.flash_atrac));
  write_file(flash / ki::kFlashMp3.name, read_file(f.flash_mp3));
  m += strprintf("[dev_flash]\nsys/external/flashATRAC.pic sha256=%s\nsys/external/flashMP3.pic sha256=%s\n", ki::kFlashAtrac.sha256,
                 ki::kFlashMp3.sha256);

  // The runtime reads the game's files from the disc folder in place.
  std::string dr = disc.string();
  write_text(data / "config" / "disc_root.txt", dr + "\n");
  write_text(out / "manifest.txt", m);
  return m;
}

}  // namespace ac4::prep
