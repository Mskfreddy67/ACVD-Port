// acvd: runtime host for the recompiled Armored Core: Verdict Day (BLUS31194) executable.
//   ac4 [--data <dir>] [--user <dir>] [--disc <dir>] [--flash <dir>] [--seconds N] [--fps N|display|uncapped] ...; options below
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#include "ac4_version.h"  // AC4_VERSION (generated from VERSION)
#include "common/file.h"
#include "common/sfo.h"
#include "runtime/bindings.h"
#include "runtime/config.h"
#include "runtime/gpu/d3d11_device.h"
#include "runtime/gpu/display.h"
#include "runtime/gpu/png.h"
#include "runtime/gpu/shader_warm.h"
#include "runtime/gpu/window.h"
#include "runtime/rsx/rsx.h"
#include "runtime/settings.h"
#include "runtime/spu/edge_native.h"
#include "runtime/spu/fmod_native.h"
#include "runtime/sysutil.h"
#include "runtime/hle.h"
#include "runtime/input.h"
#include "runtime/loader.h"
#include "runtime/lv2/lv2.h"
#include "runtime/lv2/memory.h"
#include "runtime/log.h"
#include "runtime/w1diag.h"
#include "runtime/memory.h"
#include "runtime/ppu_runtime.h"
#include "runtime/ppu_thread.h"
#include "runtime/profiler.h"
#include "runtime/spurs_jq_diag.h"
#include "runtime/reservation.h"
#include "runtime/spu/jq_native.h"
#include "runtime/spu/k0_ring.h"
#include "runtime/vfs.h"

namespace rt {
Config& cfg() {
  static Config c;
  return c;
}
void vdec_dump();
std::string audio_report();  // cellAudio.cpp: output statistics since the last call
void lv2_init();  // lv2 subsystems that need setup after memory/loader
namespace lv2 {
void spu_dump();
void spu_ls_dump_all();
void spu_log_second(double now);
void sync_dump();
}
void lwmutex_dump();
s32 sdata_open_by_fd(u32 fd, u64 offset, u32* out_fd);  // hle/sys_fs.cpp (cellFsSdataOpenByFd)
namespace gpu {
extern std::atomic<int> g_capture_requests;
}
}  // namespace rt

using namespace rt;
namespace fs = std::filesystem;

namespace {

// Run directories are named after their UTC start time (YYYYMMDD-HHMMSS); with --keep-runs N only
// the newest N stay (the launcher's runs keep their logs without filling the disk).
void prune_runs(const fs::path& runs, unsigned keep) {
  std::error_code ec;
  std::vector<fs::path> dirs;
  for (const auto& e : fs::directory_iterator(runs, ec)) {
    std::string n = e.path().filename().string();
    if (e.is_directory(ec) && n.size() == 15 && n[8] == '-' &&
        std::all_of(n.begin(), n.end(), [](char ch) { return ch == '-' || (ch >= '0' && ch <= '9'); }))
      dirs.push_back(e.path());
  }
  if (dirs.size() <= keep) return;
  std::sort(dirs.begin(), dirs.end());
  for (size_t i = 0; i + keep < dirs.size(); ++i) {
    ac4::guard_write(dirs[i]);
    fs::remove_all(dirs[i], ec);
  }
}

// --control FILE: commands appended to FILE while the game runs, one per line (scripted input for
// automated runs; every command is logged with its time):
//   pad BUTTON[+BUTTON...] [MS]   hold pad buttons on port 0 (cross circle square triangle start
//                                 select up down left right l1 r1 l2 r2 l3 r3), default 200 ms
//   key NAME [MS]                 a key press through the window (system dialogs, PC SETTINGS):
//                                 names as in the settings file (Enter, Escape, Up, ...) or a letter
//   shot PATH                     save the last presented frame as PNG
//   memscan / memnext / memset / memw / memfind / memdump   dev aids: guest memory search, poke and dump
//   quit                          stop the run
std::string g_control_path;
std::streamoff g_control_pos = 0;
struct PendingKeyUp {
  u32 vk;
  std::chrono::steady_clock::time_point at;
};
std::vector<PendingKeyUp> g_key_ups;

LPARAM key_lparam(u32 vk, bool up) {
  LPARAM lp = 1 | (LPARAM(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC)) << 16);
  if (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_PRIOR || vk == VK_NEXT || vk == VK_HOME ||
      vk == VK_END || vk == VK_INSERT || vk == VK_DELETE)
    lp |= LPARAM(1) << 24;
  if (up) lp |= (LPARAM(1) << 30) | (LPARAM(1) << 31);
  return lp;
}

// Runs the commands added since the previous call; true when "quit" was read.
bool control_poll(double el) {
  auto now = std::chrono::steady_clock::now();
  HWND hwnd = HWND(gpu::window_handle());
  for (auto it = g_key_ups.begin(); it != g_key_ups.end();) {
    if (now >= it->at) {
      if (hwnd) PostMessageW(hwnd, WM_KEYUP, it->vk, key_lparam(it->vk, true));
      it = g_key_ups.erase(it);
    } else {
      ++it;
    }
  }
  if (g_control_path.empty()) return false;
  std::ifstream f(g_control_path, std::ios::binary);
  if (!f) return false;
  f.seekg(0, std::ios::end);
  std::streamoff end = f.tellg();
  if (end < g_control_pos) g_control_pos = 0;  // the file was replaced
  if (end == g_control_pos) return false;
  f.seekg(g_control_pos);
  std::string chunk(size_t(end - g_control_pos), '\0');
  f.read(chunk.data(), std::streamsize(chunk.size()));
  size_t last_nl = chunk.rfind('\n');
  if (last_nl == std::string::npos) return false;  // wait for a complete line
  g_control_pos += std::streamoff(last_nl + 1);
  chunk.resize(last_nl + 1);
  std::istringstream lines(chunk);
  bool quit = false;
  for (std::string line; std::getline(lines, line);) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::istringstream ws(line);
    std::string cmd, arg;
    ws >> cmd >> arg;
    if (cmd.empty() || cmd[0] == '#') continue;
    u32 ms = 200;
    if (std::string m; ws >> m) ms = u32(std::strtoul(m.c_str(), nullptr, 10));
    if (cmd == "pad") {
      static const struct { const char* n; u16 d1, d2; } kButtons[] = {
          {"select", 0x1, 0}, {"l3", 0x2, 0}, {"r3", 0x4, 0}, {"start", 0x8, 0}, {"up", 0x10, 0}, {"right", 0x20, 0},
          {"down", 0x40, 0}, {"left", 0x80, 0}, {"l2", 0, 0x1}, {"r2", 0, 0x2}, {"l1", 0, 0x4}, {"r1", 0, 0x8},
          {"triangle", 0, 0x10}, {"circle", 0, 0x20}, {"cross", 0, 0x40}, {"square", 0, 0x80}};
      u16 d1 = 0, d2 = 0;
      bool ok = !arg.empty();
      std::istringstream parts(arg);
      for (std::string b; std::getline(parts, b, '+');) {
        bool found = false;
        for (const auto& k : kButtons)
          if (b == k.n) d1 |= k.d1, d2 |= k.d2, found = true;
        ok = ok && found;
      }
      if (!ok) {
        LOG_W("control", "[%.2fs] unknown pad button in '%s'", el, line.c_str());
        continue;
      }
      pad_inject(d1, d2, ms);
      LOG_I("control", "[%.2fs] pad %s for %u ms (d1=0x%04x d2=0x%04x)", el, arg.c_str(), ms, d1, d2);
    } else if (cmd == "stick") {  // "stick lx,ly,rx,ry [ms]": 0..255 (128 centre, y down), '-' leaves an axis alone
      int v[4] = {-1, -1, -1, -1}, n = 0;
      std::istringstream parts(arg);
      for (std::string a; n < 4 && std::getline(parts, a, ','); ++n) v[n] = a == "-" || a.empty() ? -1 : std::atoi(a.c_str());
      if (n != 4) {
        LOG_W("control", "[%.2fs] stick needs lx,ly,rx,ry in '%s'", el, line.c_str());
        continue;
      }
      stick_inject(v[0], v[1], v[2], v[3], ms);
      LOG_I("control", "[%.2fs] stick %d,%d,%d,%d for %u ms", el, v[0], v[1], v[2], v[3], ms);
    } else if (cmd == "key") {
      u32 vk = arg.size() == 1 && std::isalnum(u8(arg[0])) ? u32(std::toupper(u8(arg[0]))) : bindings::key_code(arg);
      if (!vk || vk >= 0x100 || !hwnd) {
        LOG_W("control", "[%.2fs] cannot press key '%s'", el, arg.c_str());
        continue;
      }
      PostMessageW(hwnd, WM_KEYDOWN, vk, key_lparam(vk, false));
      g_key_ups.push_back({vk, now + std::chrono::milliseconds(ms)});
      LOG_I("control", "[%.2fs] key %s (vk 0x%02x) for %u ms", el, arg.c_str(), vk, ms);
    } else if (cmd == "shot") {
      std::vector<u8> rgba;
      u32 w = 0, h = 0;
      if (gpu::read_back_last_frame(rgba, w, h) && gpu::write_png(arg, w, h, rgba))
        LOG_I("control", "[%.2fs] saved screenshot (%ux%u) to %s", el, w, h, arg.c_str());
      else
        LOG_W("control", "[%.2fs] screenshot to %s failed", el, arg.c_str());
    } else if (cmd == "lsdump") {
      lv2::spu_ls_dump_all();
    } else if (cmd == "rtlog") {
      int n = std::clamp(std::atoi(arg.c_str()), 1, 30);
      rsx::rtlog_request(n);
      LOG_I("control", "[%.2fs] frame report for %d frame(s)", el, n);
    } else if (cmd == "rtdump") {
      u32 off = arg.size() >= 6 ? u32(std::strtoul(arg.c_str(), nullptr, 16)) : 0;
      int n = off ? 1 : std::clamp(std::atoi(arg.c_str()), 1, 4);
      rsx::rtdump_request(n, off);
      LOG_I("control", "[%.2fs] surface dumps for %d frame(s) %s", el, n, arg.c_str());
    } else if (cmd == "memfind") {  // dev: "memfind w0,w1,..." (hex big-endian words) in main and local memory
      std::vector<u32> pat;
      std::istringstream parts(arg);
      for (std::string w; std::getline(parts, w, ',');) pat.push_back(u32(std::strtoul(w.c_str(), nullptr, 16)));
      u32 hits = 0;
      for (u64 base : {0x00010000ull, 0xC0000000ull})
        for (u64 a = base; a < (base == 0xC0000000ull ? 0xD0000000ull : 0x40000000ull) && hits < 32; a += 0x10000)
          if (!pat.empty() && vm::committed(u32(a), 0x10000))
            for (u32 o = 0; o + 4 * pat.size() <= 0x10000 && hits < 32; o += 4) {
              bool ok = true;
              for (size_t k = 0; k < pat.size() && ok; ++k) ok = ppu::r32(u32(a + o + 4 * k)) == pat[k];
              if (ok) {
                LOG_I("control", "memfind %s at %08x", arg.c_str(), u32(a + o));
                if (hits < 4)
                  for (u32 r = u32(a + o) - 0x40; r < u32(a + o) + 0x40; r += 32) {
                    std::string line;
                    for (u32 k = 0; k < 32; k += 4)
                      line += vm::committed(r + k, 4) ? ac4::strprintf(" %08x", ppu::r32(r + k)) : std::string(" --------");
                    LOG_I("control", "  %08x:%s", r, line.c_str());
                  }
                ++hits;
              }
            }
      LOG_I("control", "[%.2fs] memfind %s: %u hit(s)", el, arg.c_str(), hits);
    } else if (cmd == "memscan" || cmd == "memnext" || cmd == "memset") {
      // dev (round 29): value search in main memory. "memscan u32|u16|f32,VALUE" starts a candidate list,
      // "memnext VALUE" keeps the candidates that hold VALUE now, "memset VALUE" writes VALUE to all of them (<= 64).
      static std::vector<u32> cand;
      static int width = 4;
      static bool is_f32 = false;
      std::string v = arg;
      if (cmd == "memscan") {
        size_t c = arg.find(',');
        std::string ty = arg.substr(0, c);
        v = c == std::string::npos ? "" : arg.substr(c + 1);
        width = ty == "u16" ? 2 : 4;
        is_f32 = ty == "f32";
      }
      u32 want = 0;
      if (is_f32) {
        float fv = std::strtof(v.c_str(), nullptr);
        std::memcpy(&want, &fv, 4);
      } else {
        want = u32(std::strtoul(v.c_str(), nullptr, 0));
      }
      auto rd = [&](u32 a) { return width == 2 ? u32(ppu::r16(a)) : ppu::r32(a); };
      if (cmd == "memscan") {
        cand.clear();
        for (u64 a = 0x00010000ull; a < 0x40000000ull; a += 0x10000)
          if (vm::committed(u32(a), 0x10000))
            for (u32 o = 0; o < 0x10000; o += u32(width))
              if (rd(u32(a + o)) == want) cand.push_back(u32(a + o));
      } else if (cmd == "memnext") {
        std::vector<u32> keep;
        for (u32 a : cand)
          if (vm::committed(a, 4) && rd(a) == want) keep.push_back(a);
        cand.swap(keep);
      } else if (cand.size() <= 64) {
        for (u32 a : cand)
          if (vm::committed(a, 4)) width == 2 ? ppu::w16(a, u16(want)) : ppu::w32(a, want);
      }
      std::string list;
      for (size_t k = 0; k < cand.size() && k < 16; ++k) list += ac4::strprintf(" %08x", cand[k]);
      LOG_I("control", "[%.2fs] %s %s: %zu candidate(s)%s", el, cmd.c_str(), arg.c_str(), cand.size(), list.c_str());
    } else if (cmd == "memw") {  // dev (round 29): "memw addr,value" (hex) writes one big-endian word
      u32 a = u32(std::strtoul(arg.c_str(), nullptr, 16)) & ~3u, v = 0;
      if (size_t c = arg.find(','); c != std::string::npos) v = u32(std::strtoul(arg.c_str() + c + 1, nullptr, 16));
      if (a >= 0x10000 && vm::committed(a, 4)) {
        ppu::w32(a, v);
        LOG_I("control", "[%.2fs] memw %08x = %08x", el, a, v);
      }
    } else if (cmd == "memdump") {  // dev: "memdump addr,bytes" (hex): big-endian words, 8 per line
      u32 a = u32(std::strtoul(arg.c_str(), nullptr, 16)), n = 0x100;
      if (size_t c = arg.find(','); c != std::string::npos) n = std::min<u32>(u32(std::strtoul(arg.c_str() + c + 1, nullptr, 16)), 0x2000);
      a &= ~3u;
      for (u32 o = 0; o < n; o += 32) {
        std::string line;
        for (u32 k = 0; k < 32; k += 4)
          line += vm::committed(a + o + k, 4) ? ac4::strprintf(" %08x", ppu::r32(a + o + k)) : std::string(" --------");
        LOG_I("control", "memdump %08x:%s", a + o, line.c_str());
      }
    } else if (cmd == "sdatfd") {  // test aid: "sdatfd <guest path>,<hex offset>" = cellFsSdataOpenByFd on that file
      size_t c = arg.find(',');
      std::string path = arg.substr(0, c);
      u64 off = c == std::string::npos ? 0 : std::strtoull(arg.c_str() + c + 1, nullptr, 16);
      u32 fd = 0, sfd = 0;
      s32 r = vfs::open(path, 0, &fd);
      s32 r2 = r == CELL_OK ? sdata_open_by_fd(fd, off, &sfd) : r;
      u64 total = 0, h = 0xcbf29ce484222325ull;  // FNV-1a 64 over the decrypted bytes, read through the new fd
      std::string head;
      if (r2 == CELL_OK) {
        std::vector<u8> buf(1 << 16);
        for (u64 got = 0; vfs::read(sfd, buf.data(), buf.size(), &got) == CELL_OK && got; total += got)
          for (u64 i = 0; i < got; ++i) {
            if (total + i < 16) head += ac4::strprintf("%02x", buf[i]);
            h = (h ^ buf[i]) * 0x100000001b3ull;
          }
        vfs::close(sfd);
      }
      if (r == CELL_OK) vfs::close(fd);
      LOG_I("control", "[%.2fs] sdatfd %s @0x%llx -> 0x%x, %llu bytes, fnv1a64 %016llx, head %s", el, path.c_str(),
            (unsigned long long)off, u32(r2), (unsigned long long)total, (unsigned long long)h, head.c_str());
    } else if (cmd == "fpprobe") {
      rsx::fp_probe_request(arg);
      LOG_I("control", "[%.2fs] fragment program probe %s", el, arg.c_str());
    } else if (cmd == "quit") {
      LOG_I("control", "[%.2fs] quit", el);
      quit = true;
    } else {
      LOG_W("control", "[%.2fs] unknown command '%s'", el, line.c_str());
    }
  }
  return quit;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::string(argv[1]) == "--edge-selftest")  // tests, not the game (edge_native.cpp)
    return rt::spu::edge::selftest(argc >= 3 ? argv[2] : "local/game/BLUS31194/eboot.elf",
                                   argc >= 4 ? std::strtoull(argv[3], nullptr, 0) : 0x1b6fc00);
  if (argc >= 2 && std::string(argv[1]) == "--fmod-selftest")  // tests, not the game (fmod_native.cpp)
    return rt::spu::fmod::selftest(argc >= 3 ? argv[2] : "local/game/BLUS31194/eboot.elf");
  if (argc >= 2 && std::string(argv[1]) == "--jq-selftest")  // native Edge job runner self-test
    return rt::spu::jq::selftest(argc >= 3 ? argv[2] : "local/game/BLUS31194/eboot.elf",
                                 argc >= 4 ? std::strtoull(argv[3], nullptr, 0) : 0x1b6fc00);
  Config& c = cfg();
  fs::path root = fs::current_path();
  // Where everything machine-local lives: --data DIR (the launcher's data folder), by default
  // local\ in the current directory (the development layout). --settings FILE replaces the
  // shared settings file for a run (tests).
  fs::path data = root / "local", user;
  std::string settings_override;
  for (int i = 1; i + 1 < argc; ++i) {
    std::string a = argv[i];
    if (a == "--data") data = fs::absolute(argv[i + 1]);
    else if (a == "--user") user = fs::absolute(argv[i + 1]);
    else if (a == "--settings") settings_override = argv[i + 1];
    else if (a == "--keep-runs") c.keep_runs = unsigned(std::strtoul(argv[i + 1], nullptr, 10));
  }
  c.data_dir = data.string();
  // The user's game folder: by default the disc folder inside the current directory; the first
  // line of <data>\config\disc_root.txt names another one; --disc overrides both.
  c.disc_root = (root / "Armored Core Verdict Day (USA)").string();
  if (std::ifstream f(data / "config" / "disc_root.txt"); f) {
    std::string line;
    std::getline(f, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '"')) line.pop_back();
    size_t b = line.find_first_not_of(" \"");
    if (b != std::string::npos && !line.empty()) c.disc_root = line.substr(b);
  }
  // prepared dir: use the title_id subdirectory when available; fall back to BLUS31194 for ACVD.
  c.prepared = (data / "game" / "BLUS31194").string();
  c.hdd0 = (data / "hdd0").string();
  c.hdd1 = (data / "hdd1").string();
  c.flash = (data / "game" / "dev_flash").string();  // the dev_flash file(s) imported from the player's RPCS3
  c.spu_cache = (data / "spu_cache").string();
  c.shader_cache = (data / "shader_cache").string();
  // The player's own folder (--user, from the launcher): settings.ini and savedata\ there. Without
  // it both stay in the data folder (development runs, test profiles).
  // ACVD-Port: default user directory for Saved Games
  if (user.empty()) {
    wchar_t* path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_SavedGames, 0, nullptr, &path))) {
      user = fs::path(path) / "ARMORED CORE VERDICT DAY";
      CoTaskMemFree(path);
    }
  }
  c.settings_file = !settings_override.empty() ? settings_override
                    : !user.empty()            ? (user / "settings.ini").string()
                                               : ac4::settings::file_in(data).string();
  if (!user.empty()) c.saves = (user / "savedata").string();
  std::string shader_manifest = (root / "data" / "shader_manifest.txt").string();
  // Run directory: <data>\runs\<UTC timestamp>
  std::time_t now = std::time(nullptr);
  std::tm tm{};
  gmtime_s(&tm, &now);
  char stamp[32];
  std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
  fs::path run = data / "runs" / stamp;
  try {
    ac4::guard_write(run);
    fs::create_directories(run);
    if (c.keep_runs) prune_runs(data / "runs", c.keep_runs);
    c.run_dir = run.string();
    log_open((run / "acvd.log").string());
  } catch (const std::exception& e) {
    std::fprintf(stderr, "cannot create the run directory %s: %s\n", run.string().c_str(), e.what());
    return 1;
  }
  // Shared settings (launcher and PC SETTINGS), before the command line overrides them.
  std::vector<std::string> settings_notes;
  settings::init(c.settings_file, &settings_notes);
  bool safe_mode = std::any_of(argv + 1, argv + argc, [](const char* a) { return std::string(a) == "--safe-mode"; });
  if (safe_mode) {
    settings::use_safe_display();
    settings_notes.push_back("safe mode: default display settings in a 1280x720 window for this run (the settings file is unchanged)");
  }
  {
    ac4::settings::Display d = settings::display();
    c.fps = d.fps;
    c.pacing = d.pacing;
    c.fullscreen = d.mode == ac4::settings::Mode::Borderless;
    c.window_w = d.width;
    c.window_h = d.height;
  }
  std::string level = "info";
  [[maybe_unused]] bool pad_selftest = false;  // --pad-selftest (developer builds)
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
    if (a == "--data" || a == "--user" || a == "--settings" || a == "--keep-runs") next();  // read above
    else if (a == "--safe-mode") continue;  // read above
    else if (a == "--disc") c.disc_root = next();
    else if (a == "--log-level") level = next();
    else if (a == "--warm-shaders") c.warm_shaders = true;
    else if (a == "--shader-manifest") shader_manifest = next();
    else if (a == "--pacing") c.pacing = next();
    else if (a == "--fps") {
      std::string v = next();
      c.fps = v == "display" ? 0 : v == "uncapped" ? ac4::settings::kFpsUncapped : std::max(30.0, std::atof(v.c_str()));
    }
    else if (a == "--auto-confirm") c.auto_confirm = true;
    else if (a == "--auto-name") c.auto_name = next();
    else if (a == "--diag-shots") c.diag_shots = true;
    else if (a == "--control") g_control_path = next();
    else if (a == "--windowed") c.fullscreen = false, c.windowed = true;
    else if (a == "--fullscreen") c.fullscreen = true;
    else if (a == "--priority") c.priority = next();
    else if (a == "--flash") c.flash = next();  // the launcher's folder for the chosen system software
    else if (a == "--regulation") c.regulation = next();  // the launcher's Game update row (vfs.h)
    // ---- ACVD / diagnostic flags (Stage 1.1) ----
    else if (a == "--lenient") c.lenient = true;
    else if (a == "--trace-hle") c.trace_hle = true;
    else if (a == "--trace-lle") c.trace_lle = true;
    else if (a == "--trace-rsx") {
      // Optional numeric level: --trace-rsx [N]. If the next token starts with '-' or is absent,
      // treat it as a flag (level = 1) so --trace-rsx --lenient doesn't swallow --lenient.
      if (i + 1 < argc && argv[i + 1][0] != '-') {
        ++i;
        c.trace_rsx = unsigned(std::strtoul(argv[i], nullptr, 10));
        if (!c.trace_rsx) c.trace_rsx = 1u;  // "0" or non-numeric → still enable
      } else {
        c.trace_rsx = 1u;
      }
    }
    else if (a == "--verbose-diag") c.verbose_diag = true;
    else if (a == "--dump-surface") {
      std::string v = next();
      c.dump_surface = unsigned(std::strtoul(v.c_str(), nullptr, 0));
    }
    else if (a == "--dump-shaders") c.dump_shaders = true;
    else if (a == "--shader-collect") c.shader_collect = true;
    else if (a == "--spu-collect") c.spu_collect = true;
    else if (a == "--spu-interp") c.spu_interp = true;
    else if (a == "--skip-fp") {
      std::string v = next();
      c.skip_fp = unsigned(std::strtoul(v.c_str(), nullptr, 10));
    }
    else if (a == "--seconds") {
      std::string v = next();
      c.seconds = std::atof(v.c_str());
    }
    else if (a == "--shot") {
      c.shot_path = next();
    }
    else if (a == "--headless") c.headless = true;
    else if (a == "--help" || a == "-h") {
      std::printf("Armored Core: Verdict Day PC port %s\n"
                  "Usage: acvd [options]\n\n"
                  "Options:\n"
                  "  --data <dir>         Local data directory (default: local)\n"
                  "  --disc <dir>         Game disc directory\n"
                  "  --user <dir>         Player save directory\n"
                  "  --windowed           Run in windowed mode\n"
                  "  --fullscreen         Run in fullscreen mode\n"
                  "  --fps <n>            Frame rate limit (e.g. 60, display, uncapped)\n"
                  "  --trace-hle          Log every HLE call with args/return: hle: name(args) -> ret [thread]\n"
                  "  --trace-rsx [level]  Trace RSX methods\n"
                  "  --spu-collect        Record SPU code traces to local/spu_cache\n"
                  "  --spu-interp         Run SPU via interpreter instead of compiled code\n"
                  "  --lenient            Unimplemented HLE calls return 0 instead of asserting\n"
                  "  --help, -h           Show this help message\n",
                  AC4_VERSION);
      return 0;
    }
    else {
      std::fprintf(stderr, "unknown argument %s (use --help for options)\n", a.c_str());
      return 2;
    }
  }
  ac4::add_protected_root(c.disc_root);
  log_set_level(level == "trace" ? Level::Trace : level == "debug" ? Level::Debug : Level::Info);
  LOG_I("main", "Armored Core: Verdict Day PC port %s", AC4_VERSION);
  LOG_I("main", "run dir %s", c.run_dir.c_str());
  if (const char* w = std::getenv("ACVD_WATCH_LINES")) {  // W1 diag (round 13): "begin:size,..." hex, atomics on those lines
    std::string v = w;
    size_t i = 0;
    while (i < v.size()) {
      size_t j = v.find(',', i);
      if (j == std::string::npos) j = v.size();
      std::string it = v.substr(i, j - i);
      size_t c2 = it.find(':');
      if (c2 != std::string::npos)
        rt::res::watch_add(u32(std::stoul(it.substr(0, c2), nullptr, 16)), u32(std::stoul(it.substr(c2 + 1), nullptr, 16)));
      i = j + 1;
    }
  }
  if (c.affinity) {  // --affinity MASK (hex): fewer logical CPUs, to estimate smaller machines
    if (SetProcessAffinityMask(GetCurrentProcess(), DWORD_PTR(c.affinity)))
      LOG_I("main", "--affinity: limited to logical CPUs 0x%llx (%d of them)", c.affinity, __builtin_popcountll(c.affinity));
    else
      LOG_W("main", "--affinity 0x%llx not applied (error %lu)", c.affinity, GetLastError());
  }
  if (c.warm_shaders) {  // pipeline step: shader cache from the manifest, no game run
    gpu::WarmResult w = gpu::warm_shaders(shader_manifest, c.disc_root, c.prepared);
    if (!w.error.empty()) {
      LOG_E("warm", "%s", w.error.c_str());
      std::fprintf(stderr, "%s\n", w.error.c_str());
      return 1;
    }
    std::string s = ac4::strprintf("shader warm-up: %u programs, %u compiled, %u already cached, %u skipped, %u failed; %.1f s on %u threads",
                                    w.programs, w.compiled, w.cached, w.skipped, w.failed, w.seconds, w.threads);
    LOG_I("warm", "%s", s.c_str());
    std::printf("%s\n", s.c_str());
    return w.failed ? 1 : 0;
  }
  for (const auto& n : settings_notes) LOG_I("main", "%s", n.c_str());
  // Optional process priority: with other programs keeping every core busy, each handoff between
  // the game's threads otherwise waits for a time slice (the frame rate collapses); above normal,
  // the game's threads run when they become ready. Off by default: it takes CPU time from other
  // programs while the game runs.
  if (!c.priority.empty()) {
    DWORD cls = c.priority == "high" ? HIGH_PRIORITY_CLASS : c.priority == "above-normal" ? ABOVE_NORMAL_PRIORITY_CLASS : 0;
    if (cls && SetPriorityClass(GetCurrentProcess(), cls))
      LOG_I("main", "process priority: %s", c.priority.c_str());
    else
      LOG_W("main", "--priority %s not applied (use above-normal or high)", c.priority.c_str());
  }
  if (c.isolate_input) LOG_I("input", "--isolate-input: the real keyboard, mouse and pads are ignored (scripted input only)");
  if (c.lenient) LOG_W("main", "SURVEY MODE (--lenient): unimplemented calls return 0; results are not evidence of working behaviour");
  LOG_I("main", "disc %s, prepared %s, hdd0 %s, saves %s, settings %s", c.disc_root.c_str(), c.prepared.c_str(), c.hdd0.c_str(),
        c.saves.empty() ? "in hdd0" : c.saves.c_str(), c.settings_file.c_str());
  try {
    auto sfo = ac4::sfo::parse(ac4::read_file(fs::path(c.disc_root) / "PS3_GAME" / "PARAM.SFO"));
    c.title_id = ac4::sfo::get_string(sfo, "TITLE_ID");
    c.title = ac4::sfo::get_string(sfo, "TITLE");
    LOG_I("main", "title %s (%s), version %s", c.title.c_str(), c.title_id.c_str(), ac4::sfo::get_string(sfo, "VERSION").c_str());
    // ACVD-Port: resolve the prepared directory from the disc's title_id (BLUS31194/BLES01898)
    {
      fs::path prepared_by_id = fs::path(data) / "game" / c.title_id;
      if (fs::exists(prepared_by_id))
        c.prepared = prepared_by_id.string();
      else
        LOG_W("main", "prepared dir for %s not found at %s; using %s",
              c.title_id.c_str(), prepared_by_id.string().c_str(), c.prepared.c_str());
    }
  } catch (const std::exception& e) {
    LOG_E("main", "cannot read the disc's PARAM.SFO: %s", e.what());
    return 1;
  }

  if (!vm::init()) return 1;
  install_fault_handler();
  ppu_runtime_init();
  ExecInfo ex;
  try {
    // Firmware modules relocated by ac4-prep (LLE) load first so the game binds to them.
    fs::path lle = fs::path(c.prepared) / "lle";
    if (fs::exists(lle))
      for (const auto& e : fs::directory_iterator(lle))
        if (e.path().extension() == ".elf") load_lle_module(ac4::read_file(e.path()));
    bind_lle_imports();
    ex = load_exec(ac4::read_file(fs::path(c.prepared) / "eboot.elf"));
    lv2::g_sdk_version = ex.sdk_version;
    lv2::memory_init(ex.sdk_version, u64(ex.segs_size) + ex.primary_stack);
    fs::path self = fs::path(c.disc_root) / "PS3_GAME" / "USRDIR" / "EBOOT.BIN";
    if (lv2::read_self_identity(self.string()))
      LOG_I("main", "SELF auth id 0x%016llx, control flags 0x%08x", (unsigned long long)lv2::g_auth_id, lv2::g_ctrl_flags1);
    else
      LOG_W("main", "cannot read the SELF header of %s; program authority ID unknown", self.string().c_str());
  } catch (const std::exception& e) {
    LOG_E("main", "load failed: %s", e.what());
    return 1;
  }
  lv2_init();
  if (!c.headless) gpu::window_dpi_aware();
  if (!c.headless && !gpu::window_create("ARMORED CORE: VERDICT DAY", c.window_w, c.window_h, !c.hidden_window)) {
    LOG_E("main", "window creation failed; running without presentation");
  } else if (!c.headless) {
    ac4::settings::Display d = settings::display();
    if (!d.monitor.empty()) gpu::window_move_to_monitor(d.monitor);  // the chosen monitor, before any fullscreen mode
    if (c.fullscreen)
      gpu::window_set_fullscreen(true);
    else if (!c.windowed && d.mode == ac4::settings::Mode::Fullscreen)  // exclusive fullscreen from the first frame
      gpu::request_exclusive(true, u32(d.fs_width), u32(d.fs_height), u32(d.fs_hz));
  }
  start_main_thread(ex.entry_opd, ex.primary_stack, ex.primary_prio, ex.tls_vaddr, ex.tls_filesz, ex.tls_memsz,
                    ex.malloc_pagesize, "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN");
  auto t0 = std::chrono::steady_clock::now();
  double close_at = -1, next_shot = c.shot_interval > 0 ? c.shot_interval : -1, next_title = 1;
  static std::mutex stop_mu;  // the watchdog and the main loop may both decide to stop
  static bool s_shot_taken = false;
  auto stop = [&](const char* why) {
    stop_mu.lock();  // never released: the process ends here
    LOG_I("main", "%s; stopping", why);
    LOG_I("main", "%s", rsx::stats().c_str());
    if (!c.shot_path.empty() && !s_shot_taken) {
      std::vector<u8> rgba;
      u32 w = 0, h = 0;
      if (gpu::read_back_last_frame(rgba, w, h)) {
        if (gpu::write_png(c.shot_path, w, h, rgba)) {
          LOG_I("main", "saved screenshot (%ux%u) to %s", w, h, c.shot_path.c_str());
        }
      }
    }
    {
      u32 compiled = 0, cached = 0;
      double secs = 0;
      gpu::shader_stats(&compiled, &cached, &secs);
      LOG_I("main", "shaders: %u compiled (%.1f s), %u from the shader cache", compiled, secs, cached);
    }
    thread_dump();
    lwmutex_dump();
    lv2::sync_dump();
    lv2::spu_dump();
    vdec_dump();
    LOG_I("dump", "PPU conditional stores refused by a change elsewhere in the 128-byte granule: %llu",
          (unsigned long long)ppu::granule_conflicts());
    rsx::dump();
    dump_hle_stats();
    rt::spu::jq::summary();
    rt::spu::k0::summary();
    log_flush();
    ExitProcess(0);
  };
  // Watchdog: the time limit and log flushing keep working while the main thread is busy in a
  // modal system dialog (or stuck), so bounded runs stay bounded and keep their logs.
  if (std::getenv("ACVD_STALLDUMP")) {  // diagnostics (T004): the PPU threads' state while the frame counter stands still > 100 ms
    std::thread([] {
      u64 seen = rsx::flips();
      int still = 0, dumps = 0;
      for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        u64 f = rsx::flips();
        if (f != seen) seen = f, still = 0;
        else if (++still == 6 && rsx::initialized() && dumps < 12) {
          ++dumps;
          LOG_I("stalldump", "no flip for 120 ms (flips %llu)", (unsigned long long)f);
          thread_dump();
        }
      }
    }).detach();
  }
  std::thread([&] {
    u64 last_flips = 0;
    double last_fps_at = 0;
    double last_black_screen_dump_at = 0;
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      static double last_spu_sec_log = 0;
      if (now - last_spu_sec_log >= 1.0) {
        last_spu_sec_log = now;
        lv2::spu_log_second(now);
      }
      static const bool dump_always = std::getenv("ACVD_DUMP_ALWAYS") != nullptr;
      // W1 diag: the dump block reads the RSX control register and label area; before cellGcmInit
      // (rsx::init) the device area is not mapped yet, and a dump at startup faulted here.
      if ((dump_always || (g_draw_dropped_to_one.load(std::memory_order_acquire) && w1_diag())) && rsx::initialized()) {
        if (last_black_screen_dump_at == 0 || now - last_black_screen_dump_at >= 5.0) {
          last_black_screen_dump_at = now;
          LOG_I("watchdog", "=== WATCHDOG 5s BLACK SCREEN DUMP (t=%.2fs) ===", now);
          LOG_I("watchdog", "fifo put 0x%08x get 0x%08x label0xff 0x%08x flips %llu lastflip_us %llu",
                ppu::r32(rsx::kControlAddr), ppu::r32(rsx::kControlAddr + 4), ppu::r32(rsx::kLabelAddr + 0xff0),
                (unsigned long long)rsx::flips(), (unsigned long long)rsx::last_flip_time());
          rsx::dump();
          LOG_I("watchdog", "label0xff 0x%08x flips %llu lastflip_us %llu", ppu::r32(rsx::kLabelAddr + 0xff0),
                (unsigned long long)rsx::flips(), (unsigned long long)rsx::last_flip_time());
          LOG_I("watchdog", "SPURS JQ PUSHES: BEFORE MARKER = %llu | AFTER MARKER = %llu (TOTAL = %llu)",
                (unsigned long long)g_jq_push_before_marker.load(),
                (unsigned long long)g_jq_push_after_marker.load(),
                (unsigned long long)g_jq_total_pushes.load());
          thread_dump();
          lwmutex_dump();
          lv2::sync_dump();
          lv2::spu_dump();
          if (std::getenv("ACVD_WATCH_LINES")) rt::res::watch_dump(c.run_dir + "/watch_atomics.txt");
          LOG_I("watchdog", "=== END WATCHDOG DUMP ===");
        }
      }
      if (now - last_fps_at >= 5) {  // displayed frame rate, for performance tracking
        u64 f = rsx::flips();
        std::string busy = "-";
        PROCESS_MEMORY_COUNTERS pmc{};
        GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
        static u64 last_faults = 0;
        // Machine-wide CPU use next to ours: load from other programs shows up in measurements.
        auto ft = [](const FILETIME& t) { return (u64(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
        FILETIME si, sk, su, pc, pe, pk, pu;
        GetSystemTimes(&si, &sk, &su);
        GetProcessTimes(GetCurrentProcess(), &pc, &pe, &pk, &pu);
        static u64 last_idle = 0, last_total = 0, last_ours = 0;
        u64 idle = ft(si), total = ft(sk) + ft(su), ours = ft(pk) + ft(pu);  // kernel time includes idle
        double sys_busy = total > last_total ? 100.0 * (1.0 - double(idle - last_idle) / double(total - last_total)) : 0;
        double our_share = total > last_total ? 100.0 * double(ours - last_ours) / double(total - last_total) : 0;
        if (last_fps_at > 0)
          LOG_I("perf", "%.1f frames/s; CPU: machine %.0f%%, this process %.0f%%; %.0f page faults/s, working set %llu MiB; "
                "busiest threads: %s",
                double(f - last_flips) / (now - last_fps_at), sys_busy, our_share,
                double(pmc.PageFaultCount - last_faults) / (now - last_fps_at), (unsigned long long)(pmc.WorkingSetSize >> 20),
                busy.c_str());
        if (last_fps_at > 0) LOG_I("perf", "%s", audio_report().c_str());
        if (last_fps_at > 0 && !c.headless) LOG_I("perf", "%s", gpu::display::report().c_str());
        last_faults = pmc.PageFaultCount;
        last_idle = idle;
        last_total = total;
        last_ours = ours;
        last_flips = f;
        last_fps_at = now;
      }
      log_flush();
      double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      if (c.seconds > 0 && el >= c.seconds + 2) stop("--seconds limit reached (watchdog)");
      if (input_quit_requested()) stop("quit requested in the control file");
    }
  }).detach();
  for (;;) {
    if (!c.headless) gpu::window_pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (c.diag_shots) {
      static int s_next_diag_sec = 10;
      if (s_next_diag_sec <= 90 && el >= s_next_diag_sec) {
        std::string diag_path = ac4::strprintf("local/diag_step1_%ds.png", s_next_diag_sec);
        s_next_diag_sec += 5;
        std::vector<u8> rgba;
        u32 w = 0, h = 0;
        if (gpu::read_back_last_frame(rgba, w, h)) {
          if (gpu::write_png(diag_path, w, h, rgba)) {
            LOG_I("main", "saved diagnostic screenshot (%ux%u) to %s at %.1f s", w, h, diag_path.c_str(), el);
          }
        }
      }
    }
    if (std::string req; input_take_shot_request(&req)) gpu::request_shot(req);  // DIAG: ACVD_CTRL "shot <path>"
    {
      static double s_next_control = 0;
      if (el >= s_next_control) {
        s_next_control = el + 0.1;
        if (control_poll(el)) stop("quit requested in the control file");
      }
    }
    if (!s_shot_taken && !c.shot_path.empty() && el >= 10.0) {
      s_shot_taken = true;
      std::vector<u8> rgba;
      u32 w = 0, h = 0;
      if (gpu::read_back_last_frame(rgba, w, h)) {
        if (gpu::write_png(c.shot_path, w, h, rgba)) {
          LOG_I("main", "saved screenshot (%ux%u) to %s at %.1f s", w, h, c.shot_path.c_str(), el);
        }
      }
    }
    if (gpu::window_close_requested() && close_at < 0) {
      LOG_I("main", "window closed: sending CELL_SYSUTIL_REQUEST_EXITGAME to the game");
      sysutil::post_event(0x0101, 0);
      close_at = el;
    }
    if (close_at >= 0 && el - close_at > 5.0) stop("game did not exit within 5 s of the exit request");
    (void)next_shot;
    (void)next_title;
  }
}
