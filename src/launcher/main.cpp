// ACVD-Launcher: the player's way in. Takes the game's folder and the folder with the files the
// player decrypted (checked by SHA-256; the port decrypts nothing), or prepares those files with
// the player's own RPCS3 in one step (rpcs3.h: a private copy of RPCS3 does it), proposes a good
// place for the game data, runs the first-time setup (setup.h), the shortcut boxes, the display mode,
// resolution and frame rate (the shared settings file, also changed in game under SYSTEM > PC
// SETTINGS) and starts the game. A newer launcher extracted into another folder finds the earlier
// install (install.h) and only rebuilds what changed. The More menu holds the rest: render scale,
// monitor, presets, saves (open, back up, restore), safe mode, settings reset, rebuild, the log
// and removing the game data. Settings and saves are the player's own: they live in
// Saved Games\ARMORED CORE VERDICT DAY, the game data folder holds the rest.
// Contains no game data or game-derived code.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <atomic>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include "common/bytes.h"
#include "ac4_version.h"  // AC4_VERSION (generated from VERSION)
#include "launcher/theme.h"
#include "common/ini.h"
#include "common/known_inputs.h"
#include "common/settings_file.h"
#include "launcher/inputs.h"
#include "launcher/icon.h"
#include "launcher/install.h"
#include "launcher/process.h"
#include "launcher/resource.h"
#include "launcher/finder.h"
#include "launcher/rpcs3.h"
#include "common/cpu_check.h"
#include "launcher/setup.h"
#include "launcher/source.h"

namespace fs = std::filesystem;
using namespace launcher;

#define AC4_WIDEN2(x) L##x
#define AC4_WIDEN(x) AC4_WIDEN2(x)
#define AC4_VERSION_W AC4_WIDEN(AC4_VERSION)

namespace {

constexpr UINT WM_SETUP = WM_APP + 1, WM_CHECKED = WM_APP + 2, WM_GAME_EXIT = WM_APP + 3, WM_PREP = WM_APP + 4, WM_STARTUP = WM_APP + 5,
               WM_DATASIZE = WM_APP + 6, WM_REMOVED = WM_APP + 7, WM_FOUND = WM_APP + 8;
constexpr const wchar_t* kTitle = L"ARMORED CORE: VERDICT DAY";
constexpr const wchar_t* kSavePrefix = L"BLUS31194";  // the game's save folders
enum Id {
  kDiscEdit = 100, kFilesEdit, kDataEdit,
  kDiscBrowse = 110, kFilesBrowse, kPrepFiles, kDataBrowse, kUseFound, kAdvanced,
  kDiscState = 120, kFilesState, kDataState, kDiscHint, kPrepText,
  kPrepare = 140, kCancel, kSkip, kProgress = 143, kStatus,
  kFps = 150, kMode, kResolution,
  kMore = 160,
  kPlay = 170,
  kShortDesktop = 180, kShortStart,  // the shortcut boxes
  kLabel = 200,
  // the More menu
  kMenuScale = 300,    // + index into g_scale_items
  kMenuMonitor = 320,  // + index into g_monitor_items
  kMenuPreset = 340,   // + index into kPresets
  kMenuAniso = 350,    // + index into ac4::settings::kAnisoChoices
  kMenuSavesOpen = 360, kMenuSavesBackup, kMenuSavesRestore,
  kMenuSafePlay = 370, kMenuResetSettings,
  kMenuRebuild = 381, kMenuOpenLog, kMenuWhichFiles, kMenuRemove, kMenuKeys, kMenuSim60, kMenuFxaa,
};
// The buttons of the launcher's questions (task dialogs; tools/test/launcher_drive.py presses them by these ids).
enum Answer {
  kUseIt = 1001, kMoveIt, kNewInstall,               // an earlier install
  kPlaceAppData = 1101, kPlacePick, kPlaceKeep, kPlaceMove,  // the place of the game data
  kRemoveNow = 1201, kShowFolder, kCloseNow,          // removing the game data
};

HINSTANCE g_inst;
HWND g_wnd;
theme::Fonts g_fonts;  // the launcher's look (theme.cpp)
UINT g_dpi = 96;
int S(int v) { return MulDiv(v, int(g_dpi), 96); }

fs::path g_src, g_ini_path, g_self;
bool g_embedded = false;  // a release launcher: the port's sources come from inside it (source.h)
HWND g_tip = nullptr;     // "Available after Set up" over the shortcut boxes while they are off
fs::path g_user_override;  // launcher.ini [paths] user
fs::path g_place_ok;       // launcher.ini [paths] place_ok: the player keeps the game data in this folder despite its risk
bool g_offer_pending = false;  // a new copy of the launcher: an earlier install may be offered (launcher.ini waits for the answer)
SetupConfig g_cfg;
Setup g_setup;
Rpcs3Prep g_prep;
fs::path g_rpcs3, g_pup;  // the player's rpcs3.exe and PS3UPDAT.PUP (Prepare files)
HANDLE g_game = nullptr;
bool g_ready = false;
bool g_sim60 = false;  // launcher.ini [options] sim60: the game's steps at 60 per second (experimental; ACVD_VSYNC_FORCE=1 for the game)
bool g_removing = false;
bool g_collecting = false;  // Set up's short run (step 'Prepare game code') is on: Skip shows
bool g_setup_reported = false;  // the finished setup was handled (its last notifications arrive more than once)
std::wstring g_note;  // a message for the status line (a setup or game error) until the next action
std::wstring g_prep_note;  // step 2's line: what Prepare files said last, or what to do for it
std::wstring g_disc_hint;  // step 1's hint: the game's folder was taken from above the chosen folder
std::vector<fs::path> g_found;  // game folders found in the usual places and in RPCS3's game list
bool g_searching = false;
bool g_advanced = false;  // the decrypted files' row is shown (files decrypted by the player)

std::mutex g_check_mu;
Status g_disc_check, g_files_check;
bool g_disc_has_bin = false;  // the game's folder holds PS3_GAME\USRDIR\EBOOT.BIN (Prepare files decrypts it)
fs::path g_eboot_ok;  // the game's EBOOT.elf when the game folder's check found it right, else empty
bool g_checked = false;
std::atomic<int> g_check_gen{0};
std::atomic<int> g_size_gen{0};
unsigned long long g_data_bytes = 0;  // the game data folder's size (background count; WM_DATASIZE)
bool g_data_counted = false;

HWND item(int id) { return GetDlgItem(g_wnd, id); }

std::wstring get_text(int id) {
  int n = GetWindowTextLengthW(item(id));
  std::wstring s(size_t(n) + 1, L'\0');
  GetWindowTextW(item(id), s.data(), n + 1);
  s.resize(size_t(n));
  return s;
}
void set_text(int id, const std::wstring& s) { SetWindowTextW(item(id), s.c_str()); }
void show(int id, bool on) { ShowWindow(item(id), on ? SW_SHOWNA : SW_HIDE); }

bool same_path(const fs::path& a, const fs::path& b) { return !a.empty() && !b.empty() && inside(a, b) && inside(b, a); }

std::wstring size_text(unsigned long long b) {
  if (b >= (1ull << 30)) return widen(ac4::strprintf("%.1f GB", double(b) / double(1ull << 30)));
  if (b >= (1ull << 20)) return widen(ac4::strprintf("%.0f MB", double(b) / double(1ull << 20)));
  return widen(ac4::strprintf("%.0f KB", double(b) / 1024.0));
}

unsigned long long free_bytes(fs::path p) {
  std::error_code ec;
  while (!p.empty() && !fs::exists(p, ec) && p != p.parent_path()) p = p.parent_path();
  ULARGE_INTEGER avail{};
  if (p.empty() || !GetDiskFreeSpaceExW(p.c_str(), &avail, nullptr, nullptr)) return 0;
  return avail.QuadPart;
}

// ---- questions ----
void log_question(const std::wstring&) {}

int message(const std::wstring& text, UINT flags) {
  log_question(L"message: " + text);
  return MessageBoxW(g_wnd, text.c_str(), kTitle, flags);
}

struct Choice {
  int id;
  std::wstring text;  // a command link: the choice, then after a line break what it means
};
// A question over the launcher window: command links (or plain buttons), an optional check box
// (*checked), a list behind "See details" (expanded). Returns the chosen id, IDCANCEL when closed.
int ask(const std::wstring& main, const std::wstring& content, const std::vector<Choice>& choices, int def, bool links = true,
        PCWSTR icon = nullptr, const std::wstring& check = L"", bool* checked = nullptr, const std::wstring& expanded = L"",
        TASKDIALOG_COMMON_BUTTON_FLAGS common = 0) {
  std::vector<TASKDIALOG_BUTTON> b;
  std::wstring logged = L"question: " + main + L" | " + content + L" |";
  for (const Choice& c : choices) {
    b.push_back({c.id, c.text.c_str()});
    logged += L" [" + std::to_wstring(c.id) + L"] " + c.text.substr(0, c.text.find(L'\n'));
  }
  if (!check.empty()) logged += L" | check: " + check;
  log_question(logged);
  TASKDIALOGCONFIG tc{};
  tc.cbSize = sizeof tc;
  tc.hwndParent = g_wnd;
  tc.hInstance = g_inst;
  tc.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | (links ? TDF_USE_COMMAND_LINKS : 0);
  tc.dwCommonButtons = common;
  tc.pszWindowTitle = kTitle;
  tc.pszMainIcon = icon;
  tc.pszMainInstruction = main.c_str();
  tc.pszContent = content.c_str();
  tc.cButtons = UINT(b.size());
  tc.pButtons = b.data();
  tc.nDefaultButton = def;
  if (!check.empty()) tc.pszVerificationText = check.c_str();
  if (!expanded.empty()) tc.pszExpandedInformation = expanded.c_str();
  int pressed = IDCANCEL;
  BOOL verified = FALSE;
  if (FAILED(TaskDialogIndirect(&tc, &pressed, nullptr, &verified))) return IDCANCEL;
  if (checked) *checked = verified != FALSE;
  return pressed;
}

// ---- launcher.ini: where the player's files and the game data are ----
void load_paths() {
  ac4::Ini ini = ac4::Ini::load(g_ini_path);
  auto p = [&](const char* k) { return fs::path(widen(ini.get_or("paths", k, ""))); };
  g_cfg.disc = p("disc");
  g_cfg.files = p("files");
  g_cfg.data = p("install");
  g_rpcs3 = p("rpcs3");
  g_pup = p("pup");
  g_place_ok = p("place_ok");
  g_user_override = p("user");  // optional: settings and saves somewhere else than Saved Games
  g_sim60 = ini.get_or("options", "sim60", "0") == "1";
}

void save_paths() {
  if (g_offer_pending) return;  // a new copy writes its record once the earlier install is answered
  try {
    ac4::Ini ini = ac4::Ini::load(g_ini_path);
    if (ini.empty()) ini = ac4::Ini::parse("# ARMORED CORE: VERDICT DAY launcher: the locations chosen in the launcher\n");
    ini.set("paths", "disc", narrow(g_cfg.disc.wstring()));
    ini.set("paths", "files", narrow(g_cfg.files.wstring()));
    ini.set("paths", "install", narrow(g_cfg.data.wstring()));
    ini.set("paths", "rpcs3", narrow(g_rpcs3.wstring()));
    ini.set("paths", "pup", narrow(g_pup.wstring()));
    ini.set("paths", "place_ok", narrow(g_place_ok.wstring()));
    ini.set("options", "sim60", g_sim60 ? "1" : "0");
    std::error_code ec;
    fs::create_directories(g_ini_path.parent_path(), ec);
    ini.save(g_ini_path);
  } catch (const std::exception&) {
  }
}

// This launcher's install in the per-user record (install.h), so a newer launcher finds it. Only a
// release launcher (one carrying the port's sources) records one.
void note_install() {
  if (!g_embedded || !has_install(g_cfg.data)) return;
  Install i;
  i.launcher = g_self;
  i.data = g_cfg.data;
  i.disc = g_cfg.disc;
  i.files = g_cfg.files;
  i.rpcs3 = g_rpcs3;
  i.pup = g_pup;
  i.version = AC4_VERSION;
  record_install(i);
}

bool writable(const fs::path& dir) {
  std::error_code ec;
  fs::create_directories(dir, ec);
  fs::path probe = dir / L".write-test";
  HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  CloseHandle(h);
  return true;
}

// The player's own folder: settings.ini, savedata\ and backups\ (Saved Games\ARMORED CORE VERDICT DAY;
// under Local AppData when Windows has no Saved Games folder; launcher.ini [paths] user names
// another folder).
fs::path user_dir() {
  if (!g_user_override.empty()) return g_user_override;
  fs::path r = known_folder(UserFolder::SavedGames);
  return r.empty() ? port_appdata() / L"user" : r / L"ARMORED CORE VERDICT DAY";
}

// The port's sources for a launcher built from them: it sits in their folder (a copy of the
// repository) or in a build folder below. A release launcher carries its own (source.h).
fs::path find_sources() {
  fs::path dir = g_self.parent_path();
  for (int i = 0; i < 5 && !dir.empty(); ++i, dir = dir.parent_path()) {
    std::error_code ec;
    if (fs::exists(dir / "CMakeLists.txt", ec) && fs::exists(dir / "data" / "toolchain.txt", ec) && fs::exists(dir / "src" / "runtime", ec))
      return dir;
    if (dir == dir.parent_path()) break;
  }
  return {};
}

// ---- settings (the shared file in the player's folder) ----
fs::path settings_path() { return user_dir() / "settings.ini"; }

ac4::settings::Display read_display() {
  try {
    return ac4::settings::read_display(ac4::settings::load_or_create(settings_path(), nullptr));
  } catch (const std::exception&) {
    return {};
  }
}

// Changes settings.ini (a message box when it cannot be written).
template <class F>
bool edit_settings(F&& change) {
  try {
    ac4::Ini ini = ac4::settings::load_or_create(settings_path(), nullptr);
    change(ini);
    ini.save(settings_path());
    return true;
  } catch (const std::exception& e) {
    MessageBoxW(g_wnd, widen(std::string("Settings not saved: ") + e.what()).c_str(), kTitle, MB_ICONWARNING);
    return false;
  }
}

// The monitors (Windows' order) and the one the settings choose ("" or unknown: the primary).
struct MonitorItem {
  std::wstring device;
  RECT rect{}, work{};
  bool primary = false;
};
std::vector<MonitorItem> monitors() {
  std::vector<MonitorItem> out;
  EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoW(hm, &mi))
      reinterpret_cast<std::vector<MonitorItem>*>(lp)->push_back({mi.szDevice, mi.rcMonitor, mi.rcWork, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0});
    return TRUE;
  }, reinterpret_cast<LPARAM>(&out));
  return out;
}
std::vector<MonitorItem> g_monitor_items;  // the monitor menu's entries
MonitorItem chosen_monitor(const ac4::settings::Display& d) {
  std::vector<MonitorItem> ms = monitors();
  MonitorItem pick;
  for (const MonitorItem& m : ms)
    if (m.primary) pick = m;
  for (const MonitorItem& m : ms)
    if (!d.monitor.empty() && narrow(m.device) == d.monitor) pick = m;
  return pick;
}

struct ModeItem {
  int w, h, hz;
};
std::vector<ModeItem> g_res_items;  // the resolution combo's entries for the current mode
std::vector<int> g_scale_items;     // the render scale menu's percentages

void monitor_size(const MonitorItem& mon, int* w, int* h, int* hz) {
  DEVMODEW dm{};
  dm.dmSize = sizeof dm;
  EnumDisplaySettingsW(mon.device.empty() ? nullptr : mon.device.c_str(), ENUM_CURRENT_SETTINGS, &dm);
  *w = int(dm.dmPelsWidth);
  *h = int(dm.dmPelsHeight);
  *hz = int(dm.dmDisplayFrequency);
}

void fill_resolutions(const ac4::settings::Display& d) {
  HWND cb = item(kResolution);
  SendMessageW(cb, CB_RESETCONTENT, 0, 0);
  g_res_items.clear();
  MonitorItem mon = chosen_monitor(d);
  int mw, mh, mhz;
  monitor_size(mon, &mw, &mh, &mhz);
  int sel = 0;
  auto add = [&](const std::wstring& text, ModeItem m) {
    SendMessageW(cb, CB_ADDSTRING, 0, LPARAM(text.c_str()));
    g_res_items.push_back(m);
  };
  if (d.mode == ac4::settings::Mode::Windowed) {
    RECT wa = mon.work;
    for (const auto& s : ac4::settings::window_sizes()) {
      if ((s.w > wa.right - wa.left || s.h > wa.bottom - wa.top) && !(s.w == d.width && s.h == d.height)) continue;
      if (s.w == d.width && s.h == d.height) sel = int(g_res_items.size());
      add(std::to_wstring(s.w) + L" x " + std::to_wstring(s.h), {s.w, s.h, 0});
    }
    if (std::none_of(g_res_items.begin(), g_res_items.end(), [&](const ModeItem& m) { return m.w == d.width && m.h == d.height; })) {
      sel = int(g_res_items.size());
      add(std::to_wstring(d.width) + L" x " + std::to_wstring(d.height), {d.width, d.height, 0});
    }
  } else if (d.mode == ac4::settings::Mode::Fullscreen) {
    add(L"Desktop (" + std::to_wstring(mw) + L" x " + std::to_wstring(mh) + L", " + std::to_wstring(mhz) + L" Hz)", {0, 0, 0});
    std::set<std::tuple<int, int, int>> seen;
    std::vector<ModeItem> modes;
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    for (DWORD i = 0; EnumDisplaySettingsW(mon.device.empty() ? nullptr : mon.device.c_str(), i, &dm); ++i)
      if (dm.dmBitsPerPel == 32 && dm.dmPelsWidth >= 640 && seen.insert({int(dm.dmPelsWidth), int(dm.dmPelsHeight), int(dm.dmDisplayFrequency)}).second)
        modes.push_back({int(dm.dmPelsWidth), int(dm.dmPelsHeight), int(dm.dmDisplayFrequency)});
    std::sort(modes.begin(), modes.end(), [](const ModeItem& a, const ModeItem& b) {
      return a.w != b.w ? a.w > b.w : a.h != b.h ? a.h > b.h : a.hz > b.hz;
    });
    for (const ModeItem& m : modes) {
      if (m.w == d.fs_width && m.h == d.fs_height && (m.hz == d.fs_hz || !d.fs_hz)) sel = int(g_res_items.size());
      add(std::to_wstring(m.w) + L" x " + std::to_wstring(m.h) + L", " + std::to_wstring(m.hz) + L" Hz", m);
    }
  } else {
    add(std::to_wstring(mw) + L" x " + std::to_wstring(mh), {mw, mh, 0});
  }
  SendMessageW(cb, CB_SETCURSEL, WPARAM(sel), 0);
}

void load_settings_controls() {
  if (g_cfg.data.empty()) return;
  ac4::settings::Display d = read_display();
  HWND fps = item(kFps);
  SendMessageW(fps, CB_RESETCONTENT, 0, 0);
  int sel = -1;
  const auto& choices = ac4::settings::fps_choices();
  for (size_t i = 0; i < choices.size(); ++i) {
    std::wstring t = widen(choices[i].label);
    SendMessageW(fps, CB_ADDSTRING, 0, LPARAM(t.c_str()));
    if (std::abs(choices[i].fps - d.fps) < 0.01) sel = int(i);
  }
  if (sel < 0) {
    std::wstring t = widen(ac4::settings::fps_text(d.fps)) + L" (untested)";
    SendMessageW(fps, CB_ADDSTRING, 0, LPARAM(t.c_str()));
    sel = int(choices.size());
  }
  SendMessageW(fps, CB_SETCURSEL, WPARAM(sel), 0);
  HWND mode = item(kMode);
  SendMessageW(mode, CB_RESETCONTENT, 0, 0);
  // The order of PC SETTINGS (windowed and borderless side by side, exclusive fullscreen last).
  for (const wchar_t* m : {L"Windowed", L"Borderless fullscreen", L"Fullscreen"}) SendMessageW(mode, CB_ADDSTRING, 0, LPARAM(m));
  SendMessageW(mode, CB_SETCURSEL, d.mode == ac4::settings::Mode::Borderless ? 1 : d.mode == ac4::settings::Mode::Fullscreen ? 2 : 0, 0);
  fill_resolutions(d);
}

void save_setting(int id) {
  if (g_cfg.data.empty()) return;
  int sel = int(SendMessageW(item(id), CB_GETCURSEL, 0, 0));
  ac4::settings::Display d = read_display();
  edit_settings([&](ac4::Ini& ini) {
    if (id == kFps) {
      const auto& choices = ac4::settings::fps_choices();
      if (sel >= 0 && sel < int(choices.size())) ini.set("display", "fps", ac4::settings::fps_text(choices[size_t(sel)].fps));
    } else if (id == kMode) {
      d.mode = sel == 1 ? ac4::settings::Mode::Borderless : sel == 2 ? ac4::settings::Mode::Fullscreen : ac4::settings::Mode::Windowed;
      ini.set("display", "mode", ac4::settings::mode_name(d.mode));
    } else if (id == kResolution && sel >= 0 && sel < int(g_res_items.size())) {
      const ModeItem& m = g_res_items[size_t(sel)];
      if (d.mode == ac4::settings::Mode::Windowed) {
        ini.set("display", "window", ac4::strprintf("%dx%d", m.w, m.h));
      } else if (d.mode == ac4::settings::Mode::Fullscreen) {
        d.fs_width = m.w;
        d.fs_height = m.h;
        d.fs_hz = m.hz;
        ini.set("display", "fullscreen_mode", ac4::settings::fullscreen_text(d));
      }
    }
  });
  if (id == kMode) fill_resolutions(d);
}

// Presets for the display settings (the frame rate in missions and the render scale): what a
// modest PC or a handheld runs well (estimates; docs/STATUS.md lists what was measured).
struct Preset {
  const wchar_t* name;
  const char* fps;
  int render_scale;
};
const Preset kPresets[] = {
    {L"Standard: 60 fps, 100 %", "60", 100},
    {L"Modest PC: 60 fps, 75 %", "60", 75},
    {L"Handheld / low power: 30 fps, 75 %", "30", 75},
    {L"High refresh: 120 fps, 100 %", "120", 100},
};

// ---- saves ----
fs::path saves_dir() { return user_dir() / "savedata"; }
fs::path backups_dir() { return user_dir() / "backups"; }

std::wstring stamp_now() {
  std::time_t t = std::time(nullptr);
  wchar_t b[32];
  std::wcsftime(b, std::size(b), L"%Y%m%d-%H%M%S", std::localtime(&t));
  return b;
}

// Copies the game's save folders (BLUS31194...) from one savedata folder to another.
size_t copy_saves(const fs::path& from, const fs::path& to) {
  size_t n = 0;
  std::error_code ec;
  fs::create_directories(to, ec);
  for (const auto& e : fs::directory_iterator(from, ec)) {
    if (!e.is_directory() || e.path().filename().wstring().rfind(kSavePrefix, 0) != 0) continue;
    fs::copy(e.path(), to / e.path().filename(), fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (!ec) ++n;
  }
  return n;
}

// Earlier versions kept settings and saves in the install folder: copied to the player's folder
// once (the originals stay where they are).
void move_to_user_dir() {
  if (g_cfg.data.empty()) return;
  std::error_code ec;
  fs::create_directories(user_dir(), ec);
  fs::path old_settings = ac4::settings::file_in(g_cfg.data);
  if (!fs::exists(settings_path(), ec) && fs::exists(old_settings, ec)) fs::copy_file(old_settings, settings_path(), ec);
  fs::path old_saves = g_cfg.data / "hdd0" / "home" / "00000001" / "savedata";
  bool have = false;
  for (const auto& e : fs::directory_iterator(saves_dir(), ec))
    have |= e.is_directory() && e.path().filename().wstring().rfind(kSavePrefix, 0) == 0;
  if (!have && fs::exists(old_saves, ec)) copy_saves(old_saves, saves_dir());
  fs::path old_backups = g_cfg.data / "backups";
  if (!fs::exists(backups_dir(), ec) && fs::exists(old_backups, ec)) fs::copy(old_backups, backups_dir(), fs::copy_options::recursive, ec);
}

// ---- checks of the chosen files (background: hashing takes a moment) ----
void start_checks() {
  int gen = ++g_check_gen;
  SetupConfig c = g_cfg;
  std::thread([c, gen] {
    Found f = find_files(c.disc, c.files);
    Status d = check_disc(c.disc, f), m = check_modules(c.files, f);
    std::error_code ec;
    const bool bin = !c.disc.empty() && fs::is_regular_file(c.disc / "PS3_GAME" / "USRDIR" / "EBOOT.BIN", ec);
    {
      std::lock_guard lk(g_check_mu);
      if (gen != g_check_gen) return;
      g_disc_check = d;
      g_disc_has_bin = bin;
      g_eboot_ok = d.verdict == Verdict::Ok || d.verdict == Verdict::Warn ? f.eboot_elf : fs::path();
      g_files_check = m;
      g_checked = true;
    }
    PostMessageW(g_wnd, WM_CHECKED, WPARAM(gen), 0);
  }).detach();
}

// The game data folder must not lie inside a folder holding the game files (nothing is written there).
bool data_ok() {
  if (g_cfg.data.empty()) return false;
  for (const fs::path& in : {g_cfg.disc, g_cfg.files})
    if (inside(g_cfg.data, in)) return false;
  return true;
}

// A release launcher's sources, unpacked into the game data folder (source.h) once that folder is
// known to be outside the game's folders; report: a message box when that fails.
bool ensure_source(bool report) {
  if (!g_embedded) return true;
  g_cfg.src = g_cfg.data / "source";
  if (source_current(g_cfg.src)) return true;
  if (!data_ok()) return false;
  std::string err = unpack_source(g_cfg.src);
  if (err.empty()) return true;
  g_note = widen(err);
  if (report) message(g_note, MB_ICONERROR);
  return false;
}

bool inputs_ok() {
  std::lock_guard lk(g_check_mu);
  return (g_disc_check.verdict == Verdict::Ok || g_disc_check.verdict == Verdict::Warn) && g_files_check.verdict == Verdict::Ok;
}

bool place_kept() { return same_path(g_place_ok, g_cfg.data); }

void place_like(int id, int like);
// ---- the steps: 1 the game's folder, 2 Prepare files, 3 Set up, then PLAY ----
// Step 1 is done when the game's folder is right; a missing decrypted EBOOT.elf is step 2's work
// when the folder holds EBOOT.BIN to decrypt.
bool eboot_only_missing() {  // g_check_mu held
  return g_disc_check.verdict == Verdict::Bad && g_disc_check.text.find("EBOOT.elf not found") != std::string::npos && g_disc_has_bin;
}
bool step1_done() {
  std::lock_guard lk(g_check_mu);
  return g_checked && (g_disc_check.verdict == Verdict::Ok || g_disc_check.verdict == Verdict::Warn || eboot_only_missing());
}
// The step whose button is active: 1-3, or 4 when PLAY is next (g_ready is current).
int current_step() {
  if (!step1_done()) return 1;
  if (!inputs_ok()) return 2;
  if (!g_ready) return 3;
  return 4;
}

// ---- the game data row ----
// The folder, and below it its size, the space it needs, or why it is a poor place.
void refresh_data_row() {
  set_text(kDataEdit, g_cfg.data.wstring());
  Risk r = place_risk(g_cfg.data);
  bool installed = has_install(g_cfg.data);
  std::wstring s;
  if (!data_ok()) {
    s = L"Inside a game folder: Change... chooses another place.";
  } else if (r != Risk::None && !place_kept()) {
    s = r == Risk::Downloads ? L"In Downloads: Windows' cleanup can delete files there (Change...)."
        : r == Risk::Cloud   ? L"In a cloud-synced folder (OneDrive): gigabytes to upload (Change...)."
                             : L"In a temporary folder, which Windows empties (Change...).";
  } else if (installed) {
    s = (g_data_counted ? L"Holds " + size_text(g_data_bytes) + L"; " : L"") + size_text(free_bytes(g_cfg.data)) + L" free on that drive.";
  } else {
    s = L"Set up puts about " + size_text(Setup::space_needed(g_cfg)) + L" here; " + size_text(free_bytes(g_cfg.data)) + L" free on that drive.";
  }
  set_text(kDataState, s);
  InvalidateRect(item(kDataState), nullptr, TRUE);
  if (installed && !g_data_counted) {
    int gen = ++g_size_gen;
    std::thread([d = g_cfg.data, gen] {
      unsigned long long n = path_bytes(d);
      PostMessageW(g_wnd, WM_DATASIZE, WPARAM(gen), LPARAM(new unsigned long long(n)));
    }).detach();
  }
}
bool data_row_bad() { return !data_ok() || (place_risk(g_cfg.data) != Risk::None && !place_kept()); }

// What the status line says when setup is not running: the next step, a problem, or nothing (ready:
// PLAY is enabled; a folder that is not right says why in its own row).
std::wstring idle_status() {
  if (!ac4::cpu_x86_64_v3()) return widen(ac4::cpu_requirement_text());
  if (!g_note.empty()) return g_note;
  if (g_removing) return L"Removing the game data...";
  if (g_ready) return L"Ready: PLAY starts the game.";
  if (!data_ok()) return L"The game data cannot go into a game folder: Change... beside Game data chooses another place.";
  unsigned long long need = Setup::space_needed(g_cfg), free = free_bytes(g_cfg.data);
  if (free < need)
    return L"Not enough space: Set up needs " + size_text(need) + L", the drive has " + size_text(free) +
           L". Change... beside Game data chooses another place.";
  if (!inputs_ok()) return L"After steps 1 and 2, Set up builds the game once (a few minutes).";
  if (has_build(g_cfg.data)) return L"Set up updates the game to version " AC4_VERSION_W L" (it rebuilds only what changed).";
  return L"Set up builds the game once (a few minutes).";
}

void update_buttons() {
  bool busy = g_setup.running() || g_prep.running() || g_removing, playing = g_game != nullptr;
  g_ready = !g_cfg.data.empty() && Setup::ready(g_cfg);
  const int step = current_step();
  // Only the current step's button is active; Cancel takes the place of the running step's button.
  show(kPrepFiles, !g_prep.running());
  EnableWindow(item(kPrepFiles), !busy && !playing && step == 2);
  show(kPrepare, !g_setup.running());
  static const bool cpu_ok = ac4::cpu_x86_64_v3();
  EnableWindow(item(kPrepare), !busy && !playing && step == 3 && data_ok() && cpu_ok);
  show(kCancel, g_setup.running() || g_prep.running());
  if (g_setup.running() || g_prep.running()) place_like(kCancel, g_prep.running() ? kPrepFiles : kPrepare);
  show(kProgress, g_setup.running());
  show(kSkip, g_setup.running() && g_collecting);
  EnableWindow(item(kPlay), !busy && !playing && g_ready && inputs_ok() && cpu_ok);
  for (int id : {kDiscBrowse, kFilesBrowse, kDiscEdit, kFilesEdit, kDataBrowse}) EnableWindow(item(id), !busy && !playing);
  // Step 1's hint: the folder taken from above the chosen one, or a game found by the search.
  const bool offer = step == 1 && !g_found.empty() && !same_path(g_found.front(), g_cfg.disc);
  show(kUseFound, offer && !busy && !playing);
  if (offer) set_text(kDiscHint, L"Found the game: " + g_found.front().wstring());
  else if (!g_disc_hint.empty()) set_text(kDiscHint, g_disc_hint);
  else if (step == 1 && g_searching) set_text(kDiscHint, L"Looking for the game (BLUS31194) in the usual places...");
  else set_text(kDiscHint, L"");
  // Step 2's line.
  if (!g_prep.running()) {
    std::wstring t = g_prep_note;
    if (t.empty())
      t = step > 2 ? L"The decrypted files are in place."
                   : L"Makes the decrypted files with your RPCS3 (rpcs3.net) and PS3UPDAT.PUP 4.93.";
    set_text(kPrepText, t);
  }
  InvalidateRect(g_wnd, nullptr, FALSE);  // the step marks
  for (int id : {kFps, kMode, kResolution}) EnableWindow(item(id), !playing && !g_cfg.data.empty());
  {  // the shortcut boxes: once Set up has built the game (the shortcuts open this launcher)
    const bool built = !g_cfg.data.empty() && has_build(g_cfg.data);
    for (int id : {kShortDesktop, kShortStart}) EnableWindow(item(id), built && !busy);
    if (g_tip) SendMessageW(g_tip, TTM_ACTIVATE, !built, 0);
  }
  if (ac4::settings::Mode m = read_display().mode; m == ac4::settings::Mode::Borderless) EnableWindow(item(kResolution), FALSE);
  if (!g_setup.running()) set_text(kStatus, idle_status());
}

void refresh_paths_from_ui() {
  // A folder inside the game (PS3_GAME, USRDIR or deeper): the folder holding PS3_GAME instead.
  fs::path disc = get_text(kDiscEdit);
  std::error_code ec;
  if (!disc.empty() && !fs::is_directory(disc / "PS3_GAME", ec)) {
    if (fs::path root = game_root(disc); !root.empty()) {
      g_disc_hint = L"Used " + root.wstring() + L": the folder with PS3_GAME in it.";
      disc = root;
      set_text(kDiscEdit, disc.wstring());
    }
  } else if (!same_path(disc, g_cfg.disc)) {
    g_disc_hint.clear();
  }
  g_cfg.disc = disc;
  g_cfg.files = get_text(kFilesEdit);
  save_paths();
  move_to_user_dir();
  set_text(kDiscState, L"Checking...");
  set_text(kFilesState, L"");
  start_checks();
  update_buttons();
}

// ---- file and folder pickers ----
fs::path pick(bool folder, const wchar_t* title, const fs::path& start, const wchar_t* filter_name = nullptr,
              const wchar_t* filter = nullptr) {
  IFileOpenDialog* dlg = nullptr;
  fs::path result;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return result;
  DWORD opts = 0;
  dlg->GetOptions(&opts);
  dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
  dlg->SetTitle(title);
  if (!folder && filter) {
    COMDLG_FILTERSPEC spec[2] = {{filter_name, filter}, {L"All files", L"*.*"}};
    dlg->SetFileTypes(2, spec);
  }
  std::error_code ec;
  fs::path dir = start;
  while (!dir.empty() && !fs::is_directory(dir, ec)) dir = dir.parent_path();
  IShellItem* si = nullptr;
  if (!dir.empty() && SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&si)))) {
    dlg->SetFolder(si);
    si->Release();
  }
  if (SUCCEEDED(dlg->Show(g_wnd))) {
    IShellItem* r = nullptr;
    if (SUCCEEDED(dlg->GetResult(&r))) {
      PWSTR p = nullptr;
      if (SUCCEEDED(r->GetDisplayName(SIGDN_FILESYSPATH, &p))) result = p;
      CoTaskMemFree(p);
      r->Release();
    }
  }
  dlg->Release();
  return result;
}
fs::path pick_folder(const wchar_t* title, const fs::path& start) { return pick(true, title, start); }

// A folder for the game data, chosen by the player: writable, not in a game folder or Temp (a
// Downloads or cloud-synced folder only when the player insists). A folder that already holds
// other things gets a folder of its own in it ("ACVD Port"). Empty: cancelled.
fs::path pick_data_folder(const wchar_t* title) {
  for (;;) {
    fs::path p = pick_folder(title, g_cfg.data);
    if (p.empty()) return p;
    std::error_code ec;
    if (fs::is_directory(p, ec) && !fs::is_empty(p, ec) && !has_install(p) && p.filename() != L"ACVD Port") p /= L"ACVD Port";
    Risk r = place_risk(p);
    if (r == Risk::Temp || inside(p, g_cfg.disc) || inside(p, g_cfg.files)) {
      message(r == Risk::Temp ? L"That is a temporary folder, which Windows empties. Choose another one."
                              : L"The game data cannot go into the game's folders. Choose another one.",
              MB_ICONWARNING);
      continue;
    }
    if (r != Risk::None && message(p.wstring() + L"\n\n" + risk_text(r) + L"\n\nUse this folder anyway?", MB_YESNO | MB_ICONWARNING) != IDYES)
      continue;
    if (!writable(p)) {
      message(L"This folder cannot be written. Choose another one.", MB_ICONWARNING);
      continue;
    }
    return p;
  }
}

fs::path rebase(const fs::path& p, const fs::path& from, const fs::path& to) {
  if (!inside(p, from)) return p;
  std::error_code ec;
  fs::path rel = fs::relative(p, from, ec);
  return ec ? p : to / rel;
}

void apply_window_icon();

// The game data goes to p from now on (moved already, or a new install there).
void set_data(const fs::path& p) {
  std::error_code ec;
  fs::path unused = g_self.parent_path() / L"local";  // the default beside the launcher, made at the start: not left behind empty
  if (same_path(g_cfg.data, unused) && !same_path(p, unused) && fs::is_directory(unused, ec) && fs::is_empty(unused, ec)) fs::remove(unused, ec);
  g_cfg.data = p;
  g_place_ok.clear();
  g_data_counted = false;
  save_paths();
  apply_window_icon();
  if (g_embedded && !g_cfg.disc.empty()) ensure_source(true);
  move_to_user_dir();
  load_settings_controls();
  refresh_data_row();
  note_install();
  set_text(kFilesEdit, g_cfg.files.wstring());
  refresh_paths_from_ui();
}

// Moves the game data to a folder on the same drive; the decrypted files Prepare files made move
// with it. Returns false (after telling the player) when it could not.
bool move_data_to(const fs::path& to) {
  fs::path from = g_cfg.data;
  std::string err = move_data(from, to);
  if (!err.empty()) {
    message(widen(err) + L"\n\nThe game data stays in " + from.wstring() + L".", MB_ICONWARNING);
    return false;
  }
  g_cfg.files = rebase(g_cfg.files, from, to);
  set_data(to);
  return true;
}

// Before anything goes into the game data folder (Prepare files, Set up): a better place than
// Downloads, a cloud-synced folder or Temp. Returns false when the player closed the question.
bool confirm_place() {
  Risk r = place_risk(g_cfg.data);
  if (r == Risk::None || place_kept()) return true;
  fs::path la = port_appdata() / L"Game data";
  std::error_code ec;
  bool la_free = !fs::exists(la, ec) || fs::is_empty(la, ec);
  std::wstring where = g_cfg.data.wstring();
  if (!has_install(g_cfg.data)) {
    SetupConfig at = g_cfg;
    at.data = la;
    std::vector<Choice> ch;
    if (la_free || has_install(la))
      ch.push_back({kPlaceAppData, L"Put it in your Local AppData folder\n" + la.wstring() + L" (" + size_text(free_bytes(la)) + L" free on that drive)"});
    ch.push_back({kPlacePick, L"Choose another folder..."});
    ch.push_back({kPlaceKeep, L"Keep it here\n" + where});
    int a = ask(L"Where should the game data go?",
                L"Set up puts about " + size_text(Setup::space_needed(at)) + L" of game data (build tools, the prepared files and the game) into\n" +
                    where + L"\n\n" + risk_text(r),
                ch, ch.front().id);
    if (a == kPlaceAppData) {
      set_data(la);
      return true;
    }
    if (a == kPlacePick) {
      fs::path p = pick_data_folder(L"Where the game data goes");
      if (p.empty()) return false;
      set_data(p);
      return true;
    }
    if (a != kPlaceKeep) return false;
  } else {
    if (!la_free || !same_volume(g_cfg.data, la)) return true;  // nothing better at once: the row says why
    int a = ask(L"Move the game data to a safer place?",
                L"The game data (" + size_text(path_bytes(g_cfg.data)) + L") is in\n" + where + L"\n\n" + risk_text(r),
                {{kPlaceMove, L"Move it to your Local AppData folder\n" + la.wstring() + L": on the same drive, at once. Set up then builds the game again."},
                 {kPlaceKeep, L"Keep it here\nNot asked again for this folder."}},
                kPlaceMove);
    if (a == kPlaceMove) return move_data_to(la);
    if (a != kPlaceKeep) return false;
  }
  g_place_ok = g_cfg.data;
  save_paths();
  refresh_data_row();
  return true;
}

// Change... beside Game data: another folder; an install there moves along (same drive) or stays
// where it is while a new one starts.
void change_data_folder() {
  bool installed = has_install(g_cfg.data);
  fs::path p = pick_data_folder(installed ? L"Where the game data goes (it moves there)" : L"Where the game data goes");
  if (p.empty() || same_path(p, g_cfg.data)) return;
  if (installed && !has_install(p)) {
    bool can_move = same_volume(g_cfg.data, p);
    std::vector<Choice> ch;
    if (can_move) ch.push_back({kMoveIt, L"Move the game data there\nOn the same drive, at once. Set up then builds the game again."});
    ch.push_back({kNewInstall, L"Start a new install there\nPrepare files and Set up again there; the current game data stays in " + g_cfg.data.wstring() +
                                   L" until you delete it."});
    int a = ask(L"Move the game data?", L"The game data is in " + g_cfg.data.wstring() + (can_move ? L"." : L"; the new folder is on another drive."), ch,
                ch.front().id, true, nullptr, L"", nullptr, L"", TDCBF_CANCEL_BUTTON);
    if (a == kMoveIt) {
      move_data_to(p);
      return;
    }
    if (a != kNewInstall) return;
  }
  set_data(p);
}

// ---- an earlier install (a new copy of the launcher, extracted into another folder) ----
void offer_earlier_install() {
  std::vector<Install> found = earlier_installs(g_self);
  if (found.empty() || has_install(g_cfg.data)) {  // nothing to offer, or this copy has its own
    g_offer_pending = false;
    save_paths();
    return;
  }
  const Install& i = found.front();
  // The game data in an earlier release's folder (its "local" beside a launcher): that folder must
  // stay, unless the data moves beside this launcher.
  fs::path old_dir = i.data.parent_path(), here = g_self.parent_path() / L"local";
  std::error_code ec;
  bool in_old = i.data.filename() == L"local" &&
                (fs::is_regular_file(old_dir / L"ACVD-Launcher.exe", ec) || fs::is_regular_file(old_dir / L"launcher.ini", ec));
  bool can_move = in_old && (!fs::exists(here, ec) || fs::is_empty(here, ec)) && same_volume(i.data, here) && place_risk(here) == Risk::None;
  std::vector<Choice> ch;
  ch.push_back({kUseIt, L"Use it\n" + (in_old ? L"The game data stays in " + i.data.wstring() + L": keep the folder " + old_dir.wstring() + L"."
                                              : L"The game data stays in " + i.data.wstring() + L".")});
  if (can_move)
    ch.push_back({kMoveIt, L"Move it beside this launcher\nTo " + here.wstring() + L", at once (same drive). Set up then builds the game again in full; " +
                               old_dir.wstring() + L" can be deleted afterwards."});
  ch.push_back({kNewInstall, L"Set up a new install here\nPrepare files and Set up as for a first install."});
  HCURSOR cur = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
  unsigned long long bytes = path_bytes(i.data);
  SetCursor(cur);
  std::wstring content = L"Found the install of " + (i.version.empty() ? std::wstring(L"an earlier launcher") : L"version " + widen(i.version)) +
                         L":\nGame data: " + i.data.wstring() + L" (" + size_text(bytes) + L")" +
                         (i.disc.empty() ? L"" : L"\nGame folder: " + i.disc.wstring()) +
                         L"\n\nUsing it, this launcher only rebuilds what changed (Set up, a few minutes): no Prepare files again, no "
                         L"download of the build tools. Your settings and saves are not affected.";
  int a = ask(L"Use your earlier install?", content, ch, kUseIt);
  g_offer_pending = false;  // closed: launcher.ini comes with the player's next choice, else asked again at the next start
  if (a != kUseIt && a != kMoveIt && a != kNewInstall) return;
  if (a == kNewInstall) {
    save_paths();
    return;
  }
  g_cfg.disc = i.disc;
  g_cfg.files = i.files;
  if (!i.rpcs3.empty()) g_rpcs3 = i.rpcs3;
  if (!i.pup.empty()) g_pup = i.pup;
  set_text(kDiscEdit, g_cfg.disc.wstring());
  g_cfg.data = i.data;
  if (a == kMoveIt) {
    if (move_data_to(here)) return;
  }
  set_data(i.data);
}

// The game's icon made by Set up (icon.h), or empty: the shortcuts then show the launcher's.
fs::path shortcut_icon() {
  std::error_code ec;
  fs::path ico = g_cfg.data.empty() ? fs::path() : game_icon_file(g_cfg.data);
  return !ico.empty() && fs::is_regular_file(ico, ec) ? ico : fs::path();
}

// The window shows the game's icon once Set up has made it; the launcher file itself keeps its own
// (a release launcher has no game picture in it).
void apply_window_icon() {
  static HICON big = nullptr, small = nullptr;
  HICON b = nullptr, sm = nullptr;
  if (fs::path ico = shortcut_icon(); !ico.empty()) {
    b = static_cast<HICON>(LoadImageW(nullptr, ico.c_str(), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_LOADFROMFILE));
    sm = static_cast<HICON>(LoadImageW(nullptr, ico.c_str(), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_LOADFROMFILE));
  }
  SendMessageW(g_wnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(b));  // null: the class icon again
  SendMessageW(g_wnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(sm));
  if (big) DestroyIcon(big);
  if (small) DestroyIcon(small);
  big = b;
  small = sm;
}

// The shortcut boxes show the shortcuts that are there (the player may have deleted or made them
// outside the launcher): read at the start, when the window becomes active and after a change.
bool g_short_on[2] = {};
void refresh_shortcut_boxes() {
  g_short_on[0] = shortcut_present(ShortcutPlace::Desktop);
  g_short_on[1] = shortcut_present(ShortcutPlace::StartMenu);
  for (int id : {kShortDesktop, kShortStart}) InvalidateRect(item(id), nullptr, FALSE);
}
void toggle_shortcut(int id) {
  if (!IsWindowEnabled(item(id))) return;  // BM_CLICK reaches a disabled box too
  const int i = id == kShortStart;
  std::string err = set_shortcut(i ? ShortcutPlace::StartMenu : ShortcutPlace::Desktop, !g_short_on[i], g_self, AC4_VERSION, shortcut_icon());
  refresh_shortcut_boxes();
  if (!err.empty()) message(widen(err), MB_ICONWARNING);
}

// ---- removing the game data ----
struct RemoveResult {
  std::vector<fs::path> failed;
  fs::path backup;
  std::wstring error;
};

void remove_game_data() {
  HCURSOR cur = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
  std::vector<RemoveItem> items = removal_items(g_cfg.data);
  SetCursor(cur);
  unsigned long long total = 0;
  std::wstring list, paths;
  for (const RemoveItem& it : items) {
    total += it.bytes;
    list += L"\x2022 " + it.what + (it.bytes >= 1024 ? L": " + size_text(it.bytes) : L"") + L"\n";
    for (const fs::path& p : it.paths) paths += p.wstring() + L"\n";
  }
  fs::path user = user_dir();
  std::wstring content = items.empty() ? L"The folder " + g_cfg.data.wstring() + L" holds no game data.\n"
                                       : L"From " + g_cfg.data.wstring() + L":\n" + list + L"In all " + size_text(total) +
                                             L". The game's folder, and decrypted files you keep elsewhere, are not touched.\n";
  content += L"\nYour saves and settings stay unless you tick the box below.";
  std::wstring check = L"Also remove my saves and settings in " + user.wstring() + L" (they are moved to a backup folder beside it, \"" +
                       user.filename().wstring() + L" backup\" with the date)";
  bool saves = false;
  int a = ask(L"Remove the game data?", content, {{kRemoveNow, L"Remove"}}, IDCANCEL, false, TD_WARNING_ICON, check, &saves, paths,
              TDCBF_CANCEL_BUTTON);
  if (a != kRemoveNow || (items.empty() && !saves)) return;
  g_removing = true;
  g_note.clear();
  update_buttons();
  std::thread([items, data = g_cfg.data, saves, user] {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // the shortcuts are read and deleted through the shell
    auto* r = new RemoveResult;
    if (saves) r->backup = back_up_user_dir(user, data, &r->error);
    if (r->error.empty()) r->failed = remove_items(items, data);
    CoUninitialize();
    PostMessageW(g_wnd, WM_REMOVED, 0, LPARAM(r));
  }).detach();
}

void on_removed(RemoveResult* r) {
  g_removing = false;
  if (!r->error.empty()) {
    message(r->error, MB_ICONWARNING);
    update_buttons();
    return;
  }
  forget_install(g_cfg.data);
  std::error_code ec;
  fs::remove(g_ini_path, ec);  // the launcher's record of the chosen locations
  fs::path folder = g_self.parent_path();
  std::wstring text = L"The game data is removed.";
  if (!r->failed.empty()) {
    text = L"These could not be deleted (a file in them may be in use):\n";
    for (const fs::path& p : r->failed) text += p.wstring() + L"\n";
  }
  if (!r->backup.empty()) text += L"\n\nYour saves and settings were moved to\n" + r->backup.wstring();
  text += L"\n\nTo finish, delete the launcher's folder:\n" + folder.wstring();
  int a = ask(r->failed.empty() ? L"Removed" : L"Removed, with exceptions", text,
              {{kShowFolder, L"Show the launcher's folder and close the launcher"}, {kCloseNow, L"Close the launcher"}}, kShowFolder, false);
  if (a == kShowFolder) {
    if (PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(folder.c_str())) {
      SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
      ILFree(pidl);
    }
  }
  delete r;
  DestroyWindow(g_wnd);
}

// ---- keys.txt: the keys of the game's script files (the port has none; the player supplies them) ----
fs::path keys_file() { return g_cfg.data / "config" / "keys.txt"; }

// The scripts are decrypted once and kept: with the decrypted copies in place the keys are not needed.
bool scripts_cached() {
  std::error_code ec;
  for (fs::directory_iterator it(g_cfg.data / "game" / "BLUS31194" / "sdata", ec), stop; !ec && it != stop; it.increment(ec))
    if (it->path().extension() == ".dec") return true;
  return false;
}

// The player chooses a keys.txt; its format is checked (never its values) and it is copied to
// <data>\config. True when the file is in place.
bool choose_keys() {
  fs::path f = pick(false, L"Your keys.txt (the keys of the game's script files, from your own copy of the game)", known_folder(UserFolder::Downloads),
                    L"keys.txt", L"*.txt");
  if (f.empty()) return false;
  const Status st = check_keys(f);
  if (st.verdict != Verdict::Ok) {
    message((st.verdict == Verdict::Empty ? L"That file cannot be read." : widen(st.text)) +
                L"\n\nEach of the three lines is NAME = 32 hex digits (SDAT_KEY, EDAT_KEY_0, EDAT_KEY_1); the README describes the file "
                L"(Keys for the game's script files).",
            MB_ICONWARNING);
    return false;
  }
  std::error_code ec;
  fs::create_directories(keys_file().parent_path(), ec);
  fs::copy_file(f, keys_file(), fs::copy_options::overwrite_existing, ec);
  if (ec) {
    message(L"keys.txt could not be copied to " + keys_file().wstring() + L".", MB_ICONERROR);
    return false;
  }
  message(L"keys.txt is in place:\n" + keys_file().wstring(), MB_ICONINFORMATION);
  return true;
}

// ---- Prepare files: the player's RPCS3 makes the decrypted files (rpcs3.h) ----
void prepare_files() {
  std::error_code ec;
  fs::path eboot_elf;
  {
    std::lock_guard lk(g_check_mu);
    eboot_elf = g_eboot_ok;
  }
  // The game's executable: its EBOOT.elf when the game folder's check found it right (some game
  // folders hold only that, without EBOOT.BIN: the ACFA port's player report of 2026-11-04, also
  // seen with AC4), else EBOOT.BIN to decrypt.
  // (Step 1 lets this run only with a right game folder; its line says what is missing otherwise.)
  if (eboot_elf.empty() && !fs::is_regular_file(g_cfg.disc / "PS3_GAME" / "USRDIR" / "EBOOT.BIN", ec)) {
    update_buttons();
    return;
  }
  g_prep_note.clear();
  if (!confirm_place()) return;  // the files go into the game data folder
  fs::path exe = g_rpcs3;
  if (!fs::is_regular_file(exe, ec)) {
    // The usual places first (Downloads, Desktop, Documents, Program Files, the local drives' first levels).
    HCURSOR cur = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    exe = find_rpcs3();
    SetCursor(cur);
    if (!exe.empty()) {
      if (message(L"Found RPCS3:\n" + exe.wstring() + L"\n\nUse it to prepare the files?", MB_YESNO | MB_ICONQUESTION) != IDYES) exe.clear();
    }
  }
  if (!fs::is_regular_file(exe, ec)) {
    exe = pick(false, L"RPCS3 was not found: choose your rpcs3.exe (free from rpcs3.net; it prepares the files once)",
               known_folder(UserFolder::Downloads), L"RPCS3", L"rpcs3.exe");
    if (exe.empty()) {
      g_prep_note = L"Prepare files needs your RPCS3 (rpcs3.exe, free from rpcs3.net): press it again and choose rpcs3.exe.";
      update_buttons();
      return;
    }
  }
  fs::path pup;
  if (rpcs3_system_software(exe) != "4.93") {  // else RPCS3 has the system modules already
    pup = g_pup;
    if (pup_version(pup) != "4.93") {
      pup.clear();
      HCURSOR cur = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
      std::vector<fs::path> found = find_pups();
      SetCursor(cur);
      std::string other;  // the version of a PS3UPDAT.PUP that was found but is not 4.93
      for (const fs::path& f : found) {
        const std::string v = pup_version(f);
        if (v == "4.93") {
          pup = f;
          break;
        }
        if (!v.empty()) other = v;
      }
      if (!pup.empty()) {
        if (message(L"Found the PS3 system software 4.93 update file:\n" + pup.wstring() + L"\n\nUse it?", MB_YESNO | MB_ICONQUESTION) != IDYES)
          pup.clear();
      }
      if (pup.empty() && !other.empty()) g_prep_note = L"The PS3UPDAT.PUP found is system software " + widen(other) + L"; the port needs 4.93.";
    }
    if (pup.empty()) {
      pup = pick(false, L"PS3UPDAT.PUP was not found: choose the PS3 system software 4.93 update file (free from playstation.com)",
                 known_folder(UserFolder::Downloads), L"PS3 system software update", L"*.PUP");
      std::string v = pup.empty() ? std::string() : pup_version(pup);
      if (v != "4.93") {
        g_prep_note = pup.empty() ? L"Prepare files needs PS3UPDAT.PUP 4.93 (free from playstation.com): press it again and choose the file."
                      : v.empty() ? L"That is not a PS3 system software update file: press Prepare files again and choose PS3UPDAT.PUP 4.93."
                                  : L"That update file is system software " + widen(v) + L"; the port needs 4.93 (playstation.com): press Prepare files again.";
        update_buttons();
        return;
      }
    }
  }
  g_rpcs3 = exe;
  if (!pup.empty()) g_pup = pup;
  save_paths();
  Rpcs3Job job;
  job.rpcs3_exe = exe;
  job.pup = pup;
  job.disc = g_cfg.disc;
  job.eboot_elf = eboot_elf;
  job.work = g_cfg.data / "rpcs3-work";
  job.out = g_cfg.data / "decrypted";
  g_prep_note.clear();
  g_prep.start(job, [] { PostMessageW(g_wnd, WM_PREP, 0, 0); });
  update_buttons();
}

// An RPCS3 window waiting for the player during Prepare files: brought to the front once, or
// flashing in the taskbar when Windows keeps the focus with another program.
HWND g_prep_asked = nullptr;
void bring_forward(HWND w) {
  if (!IsWindow(w)) return;
  if (IsIconic(w)) ShowWindow(w, SW_RESTORE);
  if (SetForegroundWindow(w)) return;
  FLASHWINFO fi{sizeof fi, w, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0};
  FlashWindowEx(&fi);
}

void on_prep_update() {
  Rpcs3Prep::View v = g_prep.view();
  if (HWND(v.ask) != g_prep_asked) {
    g_prep_asked = HWND(v.ask);
    if (g_prep_asked) bring_forward(g_prep_asked);
  }
  if (!v.finished) {
    set_text(kPrepText, widen(v.status));
    return;
  }
  if (v.ok) {
    set_text(kFilesEdit, (g_cfg.data / "decrypted").wstring());
    g_prep_note = widen(v.note);
    refresh_paths_from_ui();
    note_install();
    g_data_counted = false;
    refresh_data_row();
  } else {
    g_prep_note = widen(v.error);
    update_buttons();
  }
}

// ---- the game ----
size_t g_spu_declined = 0;  // the record count the player declined to translate in this session

void play(bool safe_mode) {
  if (check_keys(keys_file()).verdict != Verdict::Ok && !scripts_cached()) {
    const int a = message(L"The game's script files need your keys.txt, and it is not in place (the port has no keys; the README says what the "
                          L"file holds).\n\nYes: choose keys.txt now\nNo: start anyway (the game stops when it reads its scripts; the run log "
                          L"says why)\nCancel: do not start",
                          MB_YESNOCANCEL | MB_ICONWARNING);
    if (a == IDCANCEL) return;
    if (a == IDYES && !choose_keys()) return;
  }
  fs::path exe = Setup::game_exe(g_cfg);
  std::wstring cmd = quote_arg(exe.wstring()) + L" --data " + quote_arg(g_cfg.data.wstring()) + L" --user " + quote_arg(user_dir().wstring()) +
                     L" --disc " + quote_arg(g_cfg.disc.wstring()) + L" --flash " + quote_arg(Setup::flash_dir(g_cfg).wstring()) + L" --keep-runs 10" +
                     L" --spu-collect --spu-cache " + quote_arg((g_cfg.data / "spu_collected").wstring());  // records of SPU code no translation covers
  if (safe_mode) cmd += L" --safe-mode";
  if (g_sim60) SetEnvironmentVariableW(L"ACVD_VSYNC_FORCE", L"1");  // the game's own switch (frame_hooks.cpp)
  STARTUPINFOW si{};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi{};
  // Only the game's window: no console (the run log holds every message).
  if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, g_cfg.data.c_str(), &si, &pi)) {
    message(L"The game could not be started.", MB_ICONERROR);
    return;
  }
  CloseHandle(pi.hThread);
  AllowSetForegroundWindow(pi.dwProcessId);  // the game window takes the focus from the launcher
  g_game = pi.hProcess;
  g_note.clear();
  update_buttons();
  ShowWindow(g_wnd, SW_MINIMIZE);
  std::thread([h = pi.hProcess] {
    WaitForSingleObject(h, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(h, &code);
    PostMessageW(g_wnd, WM_GAME_EXIT, WPARAM(code), 0);
  }).detach();
}

fs::path newest_run_log() {
  fs::path best;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(g_cfg.data / "runs", ec))
    if (e.is_directory() && (best.empty() || e.path().filename() > best.filename())) best = e.path();
  return best.empty() ? best : best / "acvd.log";
}

// ---- layout (96-DPI units) ----
// The three steps, each with a mark painted left of its title, then the display options and PLAY.
// Rows of the Advanced block (the decrypted files' folder) show only while it is open; the rows
// below it move down by kAdvH then.
enum Group { kFixed, kInAdv, kBelowAdv };
struct Place {
  int id;
  int x, y, w, h;
  Group g = kFixed;
};
constexpr int kAdvH = 34;
constexpr int kStepY[3] = {14, 88, 156};  // the steps' first rows (step 3: before the shift)
const Place kPlaces[] = {
    // 1 the game's folder
    {kDiscEdit, 124, 14, 324, 24},   {kDiscBrowse, 454, 13, 90, 26},   {kDiscState, 124, 41, 420, 18},
    {kDiscHint, 124, 61, 324, 18},   {kUseFound, 454, 58, 90, 24},
    // 2 Prepare files (Advanced: the folder of files the player decrypted)
    {kPrepText, 124, 88, 324, 34},   {kPrepFiles, 454, 88, 90, 28},
    {kFilesState, 124, 126, 324, 18}, {kAdvanced, 454, 123, 90, 24},
    {kFilesEdit, 124, 152, 324, 24, kInAdv}, {kFilesBrowse, 454, 151, 90, 26, kInAdv},
    // 3 Set up
    {kDataEdit, 124, 156, 324, 24, kBelowAdv}, {kDataBrowse, 454, 155, 90, 26, kBelowAdv}, {kDataState, 124, 183, 420, 18, kBelowAdv},
    {kStatus, 124, 206, 324, 34, kBelowAdv},   {kPrepare, 454, 206, 90, 28, kBelowAdv},     {kProgress, 124, 244, 324, 8, kBelowAdv},
    {kCancel, 454, 206, 90, 28, kBelowAdv},    {kSkip, 454, 238, 90, 24, kBelowAdv},
    // the display, More, PLAY
    {kMode, 124, 272, 190, 300, kBelowAdv}, {kResolution, 320, 272, 224, 300, kBelowAdv}, {kFps, 124, 306, 190, 300, kBelowAdv},
    {kMore, 16, 352, 98, 30, kBelowAdv},    {kPlay, 334, 340, 210, 50, kBelowAdv},
    {kShortDesktop, 124, 341, 196, 22, kBelowAdv}, {kShortStart, 124, 366, 196, 22, kBelowAdv},
};
struct Label {
  int x, y, w, h;
  const wchar_t* text;
  Group g = kFixed;
};
const Label kLabels[] = {
    {38, 17, 84, 20, L"Game"},
    {38, 91, 84, 20, L"Prepare files"},
    {38, 155, 84, 20, L"Decrypted", kInAdv},
    {38, 159, 84, 20, L"Set up", kBelowAdv},
    {16, 275, 104, 20, L"Display", kBelowAdv},
    {16, 309, 104, 20, L"Frame rate", kBelowAdv},
};
constexpr int kStepLabel[3] = {0, 1, 3};  // the labels of the steps (index into kLabels)
constexpr int kBand = 44;  // the header band above the rows (theme::paint_background)
constexpr int kClientW = 560;
int client_h() { return 404 + kBand + (g_advanced ? kAdvH : 0); }
int shift(Group g) { return g == kBelowAdv && g_advanced ? kAdvH : 0; }
bool is_edit(int id) { return id == kDiscEdit || id == kFilesEdit || id == kDataEdit; }
// An edit box sits borderless inside the frame the window paints (the place's rectangle).
RECT place_rect(const Place& p) {
  const int y = p.y + kBand + shift(p.g);
  return RECT{S(p.x), S(y), S(p.x + p.w), S(y + p.h)};
}
const Place* place_of(int id) {
  for (const Place& p : kPlaces)
    if (p.id == id) return &p;
  return nullptr;
}
// Puts a control where another one's place is (Cancel over the running step's button).
void place_like(int id, int like) {
  if (const Place* p = place_of(like)) {
    RECT r = place_rect(*p);
    SetWindowPos(item(id), nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
  }
}
bool visible_place(const Place& p) { return p.g != kInAdv || g_advanced; }

void layout() {
  for (const Place& p : kPlaces) {
    RECT r = place_rect(p);
    if (is_edit(p.id)) {
      const int ih = std::min<int>(r.bottom - r.top - S(4), S(17));
      r = RECT{r.left + S(7), (r.top + r.bottom - ih) / 2, r.right - S(7), (r.top + r.bottom + ih) / 2};
    }
    SetWindowPos(item(p.id), nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
    if (p.g == kInAdv) show(p.id, g_advanced);
    if (g_tip && (p.id == kShortDesktop || p.id == kShortStart)) {
      TOOLINFOW ti{sizeof ti};
      ti.hwnd = g_wnd;
      ti.uId = UINT_PTR(p.id);
      ti.rect = r;
      SendMessageW(g_tip, TTM_NEWTOOLRECTW, 0, LPARAM(&ti));
    }
  }
  for (size_t i = 0; i < std::size(kLabels); ++i) {
    const Label& l = kLabels[i];
    SetWindowPos(item(kLabel + int(i)), nullptr, S(l.x), S(l.y + kBand + shift(l.g)), S(l.w), S(l.h), SWP_NOZORDER | SWP_NOACTIVATE);
    if (l.g == kInAdv) show(kLabel + int(i), g_advanced);
  }
  InvalidateRect(g_wnd, nullptr, TRUE);
}

void show_checks();
// Opens or closes the Advanced block: the window grows or shrinks by its rows.
void set_advanced(bool on) {
  g_advanced = on;
  set_text(kAdvanced, on ? L"Hide" : L"Advanced");
  const DWORD style = DWORD(GetWindowLongPtrW(g_wnd, GWL_STYLE));
  RECT r{0, 0, S(kClientW), S(client_h())};
  AdjustWindowRectExForDpi(&r, style, FALSE, 0, g_dpi);
  SetWindowPos(g_wnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
  layout();
  show_checks();
}

// The mark left of a step's title: its number in a frame, cyan for the current step, a green box
// with a tick when it is done.
void paint_step_mark(HDC dc, int step, int y) {
  const int cur = current_step();
  const bool done = step < cur, now = step == cur;
  RECT r{S(12), S(y + kBand + 1), S(32), S(y + kBand + 21)};
  const COLORREF edge = done ? theme::kGood : now ? theme::kCyan : theme::kEdgeOff;
  HBRUSH fill = CreateSolidBrush(done ? theme::kGood : theme::kField);
  FillRect(dc, &r, fill);
  DeleteObject(fill);
  HPEN pen = CreatePen(PS_SOLID, std::max(1, S(1)), edge);
  HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
  Rectangle(dc, r.left, r.top, r.right, r.bottom);
  SelectObject(dc, ob);
  SelectObject(dc, op);
  DeleteObject(pen);
  if (done) {
    HPEN tick = CreatePen(PS_SOLID, std::max(2, S(2)), theme::kBg);
    op = SelectObject(dc, tick);
    POINT pts[3] = {{r.left + S(5), r.top + S(10)}, {r.left + S(8), r.top + S(14)}, {r.left + S(15), r.top + S(6)}};
    Polyline(dc, pts, 3);
    SelectObject(dc, op);
    DeleteObject(tick);
  } else {
    HGDIOBJ of = SelectObject(dc, g_fonts.body);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, now ? theme::kCyan : theme::kMuted);
    wchar_t n[2] = {wchar_t(L'0' + step), 0};
    DrawTextW(dc, n, 1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, of);
  }
}

void make_fonts() {
  theme::make_fonts(g_fonts, g_dpi);
  EnumChildWindows(g_wnd, [](HWND h, LPARAM) -> BOOL {
    SendMessageW(h, WM_SETFONT, WPARAM(GetDlgCtrlID(h) == kPlay ? g_fonts.play : g_fonts.body), TRUE);
    return TRUE;
  }, 0);
}

void create_controls() {
  auto make = [](const wchar_t* cls, const wchar_t* text, DWORD style, int id, DWORD ex = 0) {
    CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, g_wnd, HMENU(INT_PTR(id)), g_inst, nullptr);
  };
  for (size_t i = 0; i < std::size(kLabels); ++i) make(L"STATIC", kLabels[i].text, SS_LEFT, kLabel + int(i));
  // The rows in tab order: a path, its button, the line below it.
  auto row = [&](int edit, DWORD edit_style, int button, const wchar_t* button_text, int state) {
    make(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | edit_style, edit);
    make(L"BUTTON", button_text, WS_TABSTOP | BS_OWNERDRAW, button);
    make(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, state);
  };
  row(kDiscEdit, 0, kDiscBrowse, L"Browse...", kDiscState);
  make(L"STATIC", L"", SS_LEFT | SS_PATHELLIPSIS, kDiscHint);
  make(L"BUTTON", L"Use it", WS_TABSTOP | BS_OWNERDRAW, kUseFound);
  make(L"STATIC", L"", SS_LEFT, kPrepText);
  make(L"BUTTON", L"Prepare files", WS_TABSTOP | BS_OWNERDRAW, kPrepFiles);
  make(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, kFilesState);
  make(L"BUTTON", L"Advanced", WS_TABSTOP | BS_OWNERDRAW, kAdvanced);
  make(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, kFilesEdit);
  make(L"BUTTON", L"Browse...", WS_TABSTOP | BS_OWNERDRAW, kFilesBrowse);
  row(kDataEdit, ES_READONLY, kDataBrowse, L"Change...", kDataState);
  make(L"BUTTON", L"Set up", WS_TABSTOP | BS_OWNERDRAW, kPrepare);
  make(L"BUTTON", L"Cancel", WS_TABSTOP | BS_OWNERDRAW, kCancel);
  make(L"BUTTON", L"Skip", WS_TABSTOP | BS_OWNERDRAW, kSkip);
  make(L"STATIC", L"", SS_LEFT, kStatus);
  make(PROGRESS_CLASSW, L"", PBS_SMOOTH, kProgress);
  SendMessageW(item(kProgress), PBM_SETRANGE32, 0, 1000);
  for (int id : {kMode, kResolution, kFps}) make(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, id);
  make(L"BUTTON", L"More...", WS_TABSTOP | BS_OWNERDRAW, kMore);
  make(L"BUTTON", L"PLAY", WS_TABSTOP | BS_OWNERDRAW, kPlay);
  make(L"BUTTON", L"Desktop shortcut", WS_TABSTOP | BS_OWNERDRAW, kShortDesktop);
  make(L"BUTTON", L"Start menu shortcut", WS_TABSTOP | BS_OWNERDRAW, kShortStart);
  // A disabled box gets no mouse messages (they go to the window): the tips are the window's, over
  // the boxes' rectangles (layout() moves them).
  g_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
                          CW_USEDEFAULT, CW_USEDEFAULT, g_wnd, nullptr, g_inst, nullptr);
  for (int id : {kShortDesktop, kShortStart}) {
    TOOLINFOW ti{sizeof ti};
    ti.uFlags = TTF_SUBCLASS;
    ti.hwnd = g_wnd;
    ti.uId = UINT_PTR(id);
    ti.lpszText = const_cast<wchar_t*>(L"Available after Set up");
    SendMessageW(g_tip, TTM_ADDTOOLW, 0, LPARAM(&ti));
  }
  for (int id : {kDiscBrowse, kFilesBrowse, kDataBrowse, kPrepFiles, kPrepare, kCancel, kSkip, kMore, kPlay, kUseFound, kAdvanced, kShortDesktop, kShortStart})
    theme::track_hover(item(id));
  for (int id : {kMode, kResolution, kFps}) theme::dark_control(item(id));
  theme::flat_progress(item(kProgress));
  show(kUseFound, false);
  show(kCancel, false);
  show(kSkip, false);
  show(kProgress, false);
}

// The More menu: everything beyond the bare necessities.
void more_menu() {
  bool playing = g_game != nullptr, busy = g_setup.running() || g_prep.running() || g_removing, data = !g_cfg.data.empty();
  ac4::settings::Display d = read_display();
  HMENU scale = CreatePopupMenu();
  g_scale_items.clear();
  for (int pct = ac4::settings::kRenderScaleMin; pct <= ac4::settings::kRenderScaleMax; pct += 25) g_scale_items.push_back(pct);
  if (std::find(g_scale_items.begin(), g_scale_items.end(), d.render_scale) == g_scale_items.end()) {
    g_scale_items.push_back(d.render_scale);
    std::sort(g_scale_items.begin(), g_scale_items.end());
  }
  for (size_t i = 0; i < g_scale_items.size(); ++i) {
    int pct = g_scale_items[i];
    std::wstring t = std::to_wstring(pct) + L" %" + (pct == 100 ? L" (the output resolution)" : L"");
    AppendMenuW(scale, MF_STRING | (pct == d.render_scale ? MF_CHECKED : 0), kMenuScale + i, t.c_str());
  }
  HMENU aniso = CreatePopupMenu();
  for (size_t i = 0; i < std::size(ac4::settings::kAnisoChoices); ++i) {
    const int a = ac4::settings::kAnisoChoices[i];
    std::wstring t = a ? std::to_wstring(a) + L"x" : std::wstring(L"Off (as on the console)");
    AppendMenuW(aniso, MF_STRING | (a == d.anisotropy ? MF_CHECKED : 0), kMenuAniso + i, t.c_str());
  }
  HMENU presets = CreatePopupMenu();
  for (size_t i = 0; i < std::size(kPresets); ++i) AppendMenuW(presets, MF_STRING, kMenuPreset + i, kPresets[i].name);
  HMENU m = CreatePopupMenu();
  UINT set_flags = MF_POPUP | (data && !playing ? 0 : MF_GRAYED);
  AppendMenuW(m, set_flags, UINT_PTR(scale), L"Render scale");
  AppendMenuW(m, set_flags, UINT_PTR(aniso), L"Anisotropic filtering");
  AppendMenuW(m, MF_STRING | (d.antialiasing == "fxaa" ? MF_CHECKED : 0) | (data && !playing ? 0 : MF_GRAYED), kMenuFxaa,
              L"Anti-aliasing (FXAA)");
  g_monitor_items = monitors();
  if (g_monitor_items.size() > 1) {
    HMENU mon = CreatePopupMenu();
    MonitorItem cur = chosen_monitor(d);
    for (size_t i = 0; i < g_monitor_items.size(); ++i) {
      const MonitorItem& mi = g_monitor_items[i];
      std::wstring t = std::to_wstring(i + 1) + L": " + std::to_wstring(mi.rect.right - mi.rect.left) + L" x " +
                       std::to_wstring(mi.rect.bottom - mi.rect.top) + (mi.primary ? L" (primary)" : L"");
      AppendMenuW(mon, MF_STRING | (mi.device == cur.device ? MF_CHECKED : 0), kMenuMonitor + i, t.c_str());
    }
    AppendMenuW(m, set_flags, UINT_PTR(mon), L"Monitor");
  }
  AppendMenuW(m, set_flags, UINT_PTR(presets), L"Presets");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  UINT idle = data && !playing ? 0 : MF_GRAYED;
  AppendMenuW(m, MF_STRING | (data ? 0 : MF_GRAYED), kMenuSavesOpen, L"Open the saves folder");
  AppendMenuW(m, MF_STRING | idle, kMenuSavesBackup, L"Back up the saves");
  AppendMenuW(m, MF_STRING | idle, kMenuSavesRestore, L"Restore saves...");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (!busy && !playing && g_ready && inputs_ok() ? 0 : MF_GRAYED), kMenuSafePlay,
              L"Play in safe mode (default display settings, this start only)");
  AppendMenuW(m, MF_STRING | (g_sim60 ? MF_CHECKED : 0) | idle, kMenuSim60, L"Game steps at 60 per second (experimental)...");
  AppendMenuW(m, MF_STRING | idle, kMenuResetSettings, L"Reset all settings...");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (!busy && !playing && g_ready && inputs_ok() ? 0 : MF_GRAYED), kMenuRebuild, L"Rebuild the game");
  AppendMenuW(m, MF_STRING | (data ? 0 : MF_GRAYED), kMenuOpenLog, L"Open the setup log");
  AppendMenuW(m, MF_STRING, kMenuWhichFiles, L"Which files does the port need?");
  AppendMenuW(m, MF_STRING | (data ? 0 : MF_GRAYED), kMenuKeys, L"Choose keys.txt...");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  // A launcher built from a source tree (development) uses that tree's own folders: nothing to remove.
  AppendMenuW(m, MF_STRING | (g_embedded && !busy && !playing && data ? 0 : MF_GRAYED), kMenuRemove, L"Remove game data...");
  RECT r{};
  GetWindowRect(item(kMore), &r);
  TrackPopupMenu(m, TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON, r.left, r.top, 0, g_wnd, nullptr);
  DestroyMenu(m);  // its submenus too
}

void start_setup() {
  g_note.clear();
  if (!confirm_place()) {
    update_buttons();
    return;
  }
  if (!ensure_source(false)) {  // the status line says why
    update_buttons();
    return;
  }
  {  // a game version the port has not been tested with: say so once more, and let the player go on
    std::string warn;
    {
      std::lock_guard lk(g_check_mu);
      if (g_disc_check.verdict == Verdict::Warn) warn = g_disc_check.text;
    }
    if (!warn.empty() &&
        message(widen(warn) + L"\n\nContinue anyway?", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
      update_buttons();
      return;
    }
  }
  g_setup_reported = false;
  // The short run at the end of Set up reads the game's scripts: keys.txt or scripts decrypted before.
  g_cfg.scripts_ready = check_keys(keys_file()).verdict == Verdict::Ok || scripts_cached();
  g_collecting = false;
  g_setup.start(g_cfg, [] { PostMessageW(g_wnd, WM_SETUP, 0, 0); });
  update_buttons();
}

void on_setup_update() {
  SetupView v = g_setup.view();
  SendMessageW(item(kProgress), PBM_SETPOS, WPARAM(int(v.fraction * 1000)), 0);
  size_t done = 0;
  for (const auto& s : v.steps) done += s.state == StepState::Done || s.state == StepState::Skipped;
  if (v.running) set_text(kStatus, widen(ac4::strprintf("Step %zu of %zu: ", std::min(done + 1, v.steps.size()), v.steps.size()) + v.status));
  if (v.collecting != g_collecting) {  // Skip shows while the short run is on
    g_collecting = v.collecting;
    EnableWindow(item(kSkip), TRUE);
    show(kSkip, g_collecting && !v.finished);
  }
  if (v.finished && !g_setup_reported) {
    g_setup_reported = true;  // a question below runs a message loop: later notifications must not repeat this
    if (!v.ok) g_note = v.cancelled ? L"Cancelled. Set up continues where it stopped." : widen(v.error) + L" (More > Open the setup log)";
    if (v.ok && !v.note.empty()) g_note = widen(v.note);
    g_collecting = false;
    update_buttons();
    if (v.ok) {
      note_install();
      g_data_counted = false;
      refresh_data_row();
      FlashWindow(g_wnd, TRUE);
      apply_window_icon();
      update_shortcut_icons(shortcut_icon());
      refresh_shortcut_boxes();  // the boxes become active (update_buttons)
      update_buttons();
    }
  }
}

// At the start, with the window up: shortcuts of an older launcher open this one; a new copy of
// the launcher offers the earlier install.
void on_startup() {
  apply_window_icon();  // the game's, when a Set up of this data folder made it
  if (g_embedded) retarget_shortcuts(g_self, AC4_VERSION, shortcut_icon());  // the shortcuts it made open this launcher from now on
  if (g_offer_pending) offer_earlier_install();
  note_install();
  refresh_data_row();
  // Files the player decrypted into a folder of their own: the Advanced block stays open.
  if (!g_cfg.files.empty() && !same_path(g_cfg.files, g_cfg.data / "decrypted")) set_advanced(true);
  // The game's folder in the usual places and RPCS3's game list, while the window waits (a few seconds).
  if (game_root(g_cfg.disc).empty()) {
    g_searching = true;
    std::thread([rpcs3 = g_rpcs3] {
      std::error_code ec;
      fs::path exe = fs::is_regular_file(rpcs3, ec) ? rpcs3 : find_rpcs3();
      auto* v = new std::vector<fs::path>(find_games({ac4::inputs::kTitleId, ac4::inputs::kAcvdTitleIdEu}, exe));
      if (!PostMessageW(g_wnd, WM_FOUND, 0, LPARAM(v))) delete v;
    }).detach();
  }
  update_buttons();
}

// The check results: one line per folder (update_buttons adds how to get missing files).
void show_checks() {
  Status d, m;
  bool eboot_later;
  {
    std::lock_guard lk(g_check_mu);
    d = g_disc_check;
    m = g_files_check;
    eboot_later = eboot_only_missing();
  }
  // Each line says what to do; the button beside it does it.
  std::wstring dt = widen(d.text);
  if (eboot_later) dt = L"The game's folder is right. Step 2 makes its decrypted EBOOT.elf.";
  else if (d.verdict == Verdict::Bad && d.text.find("EBOOT.elf not found") != std::string::npos)
    dt = L"PS3_GAME\\USRDIR\\EBOOT.BIN is missing here: Browse... chooses the complete game's folder.";
  else if (d.verdict == Verdict::Bad && d.text.find("PARAM.SFO is missing") != std::string::npos)
    dt = L"No PS3_GAME here or above: Browse... chooses the folder that holds PS3_GAME.";
  set_text(kDiscState, dt);
  // The decrypted files' folder is the Advanced block's: its line stays empty while that is closed and unused.
  set_text(kFilesState, g_cfg.files.empty() && !g_advanced ? L"" : widen(m.text));
  for (int id : {kDiscState, kFilesState}) InvalidateRect(item(id), nullptr, TRUE);
}

Verdict verdict_of(int id) {
  if (id == kDataState) return data_row_bad() ? Verdict::Bad : Verdict::Empty;
  std::lock_guard lk(g_check_mu);
  if (!g_checked) return Verdict::Empty;
  if (id == kDiscState && eboot_only_missing()) return Verdict::Ok;
  return id == kDiscState ? g_disc_check.verdict : g_files_check.verdict;
}
COLORREF verdict_color(Verdict v) {
  return v == Verdict::Ok ? theme::kGood : v == Verdict::Warn ? theme::kOrange : v == Verdict::Bad ? theme::kBad : theme::kMuted;
}

LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_COMMAND: {
      int id = LOWORD(wp), code = HIWORD(wp);
      if ((code == EN_SETFOCUS || code == EN_KILLFOCUS) && is_edit(id)) InvalidateRect(h, nullptr, FALSE);  // the frame's colour
      if (code == EN_KILLFOCUS && (id == kDiscEdit || id == kFilesEdit)) {
        if (get_text(id) != (id == kDiscEdit ? g_cfg.disc : g_cfg.files).wstring()) refresh_paths_from_ui();
        return 0;
      }
      if (code == CBN_SELCHANGE && (id == kFps || id == kMode || id == kResolution)) {
        save_setting(id);
        update_buttons();
        return 0;
      }
      if (code != BN_CLICKED && lp != 0) break;  // menu items arrive with lp 0
      if ((id == kShortDesktop || id == kShortStart) && lp != 0) {
        toggle_shortcut(id);
        return 0;
      }
      if (id >= kMenuScale && id < kMenuScale + int(g_scale_items.size())) {
        int pct = g_scale_items[size_t(id - kMenuScale)];
        edit_settings([&](ac4::Ini& ini) { ini.set("display", "render_scale", std::to_string(pct)); });
        return 0;
      }
      if (id >= kMenuAniso && id < kMenuAniso + int(std::size(ac4::settings::kAnisoChoices))) {
        const int a = ac4::settings::kAnisoChoices[id - kMenuAniso];
        edit_settings([&](ac4::Ini& ini) { ini.set("display", "anisotropy", a ? std::to_string(a) : std::string("off")); });
        return 0;
      }
      if (id >= kMenuMonitor && id < kMenuMonitor + int(g_monitor_items.size())) {
        const MonitorItem& mi = g_monitor_items[size_t(id - kMenuMonitor)];
        ac4::settings::Display d = read_display();
        d.monitor = mi.primary ? "" : narrow(mi.device);
        d.fs_width = d.fs_height = d.fs_hz = 0;  // that monitor's desktop mode
        edit_settings([&](ac4::Ini& ini) {
          ini.set("display", "monitor", d.monitor);
          ini.set("display", "fullscreen_mode", ac4::settings::fullscreen_text(d));
        });
        fill_resolutions(d);
        return 0;
      }
      if (id >= kMenuPreset && id < kMenuPreset + int(std::size(kPresets))) {
        const Preset& p = kPresets[id - kMenuPreset];
        if (edit_settings([&](ac4::Ini& ini) {
              ini.set("display", "fps", p.fps);
              ini.set("display", "render_scale", std::to_string(p.render_scale));
            }))
          load_settings_controls();
        return 0;
      }
      switch (id) {
        case kDiscBrowse: {
          fs::path p = pick_folder(L"The game's folder (it contains PS3_GAME)", g_cfg.disc.empty() && !g_found.empty() ? g_found.front() : g_cfg.disc);
          if (!p.empty()) set_text(kDiscEdit, p.wstring()), refresh_paths_from_ui();
          break;
        }
        case kUseFound:
          if (!g_found.empty()) set_text(kDiscEdit, g_found.front().wstring()), refresh_paths_from_ui();
          break;
        case kAdvanced:
          set_advanced(!g_advanced);
          break;
        case kFilesBrowse: {
          fs::path p = pick_folder(L"The folder with the decrypted files", g_cfg.files.empty() ? g_cfg.disc : g_cfg.files);
          if (!p.empty()) set_text(kFilesEdit, p.wstring()), refresh_paths_from_ui();
          break;
        }
        case kDataBrowse:
          if (IsWindowEnabled(item(kDataBrowse))) change_data_folder();
          break;
        case kMenuWhichFiles:
          MessageBoxW(g_wnd, files_help().c_str(), L"The files the port needs", MB_ICONINFORMATION);
          break;
        case kPrepFiles:
          if (IsWindowEnabled(item(kPrepFiles)) && !g_prep.running() && !g_setup.running() && !g_removing) prepare_files();
          break;
        case kPrepare:
          if (IsWindowEnabled(item(kPrepare))) start_setup();
          break;
        case kSkip:
          g_setup.skip_collect();
          EnableWindow(item(kSkip), FALSE);
          break;
        case kCancel:
          if (g_prep.running()) g_prep.cancel();
          else g_setup.cancel();
          break;
        case kMore:
          more_menu();
          break;
        case kPlay:
          if (IsWindowEnabled(item(kPlay))) play(false);
          break;
        case kMenuSafePlay:
          play(true);
          break;
        case kMenuKeys:
          choose_keys();
          break;
        case kMenuFxaa: {
          const bool on = read_display().antialiasing != "fxaa";
          edit_settings([&](ac4::Ini& ini) { ini.set("display", "antialiasing", on ? "fxaa" : "off"); });
          break;
        }
        case kMenuSim60:
          if (!g_sim60 && message(L"Experimental.\n\nThe game's simulation then steps 60 times a second instead of 30: the menus, the Workshop and "
                                  L"calm scenes run at up to 60 fps; set Frame rate to 60 too. Missions go above 30 where the scene allows "
                                  L"(a scripted fight on the development PC: 23-58 fps), heavy fights stay heavy, and the game's speed "
                                  L"does not change. The first start after turning it on "
                                  L"may need Rebuild the game (the setting uses a hook added in this version).\n\nTurn it on?",
                                  MB_YESNO | MB_ICONINFORMATION) != IDYES)
            break;
          g_sim60 = !g_sim60;
          save_paths();
          break;
        case kMenuRebuild:
          start_setup();
          break;
        case kMenuOpenLog: {
          fs::path log = g_cfg.data / "launcher.log";
          if (fs::exists(log)) ShellExecuteW(g_wnd, L"open", log.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
          break;
        }
        case kMenuRemove:
          if (g_embedded && !g_setup.running() && !g_prep.running() && !g_removing && !g_game) remove_game_data();
          break;
        case kMenuResetSettings: {
          if (MessageBoxW(g_wnd,
                          L"Reset every setting (display, frame rate, mouse, key bindings) to its default?\n"
                          L"The current file is kept as settings.ini.bak.",
                          kTitle, MB_YESNO | MB_ICONQUESTION) != IDYES)
            break;
          std::error_code ec;
          fs::path bak = settings_path();
          bak += ".bak";
          fs::rename(settings_path(), bak, ec);
          load_settings_controls();  // creates the file with the defaults
          update_buttons();
          break;
        }
        case kMenuSavesOpen: {
          std::error_code ec;
          fs::create_directories(saves_dir(), ec);
          ShellExecuteW(g_wnd, L"explore", saves_dir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
          break;
        }
        case kMenuSavesBackup: {
          fs::path to = backups_dir() / (L"saves-" + stamp_now());
          size_t n = copy_saves(saves_dir(), to);
          std::wstring msg = n ? L"Saves backed up to\n" + to.wstring() : L"There are no saves yet.";
          MessageBoxW(g_wnd, msg.c_str(), kTitle, MB_ICONINFORMATION);
          break;
        }
        case kMenuSavesRestore: {
          fs::path from = pick_folder(L"Backup to restore (a saves-... folder)", backups_dir());
          if (from.empty()) break;
          std::error_code ec;
          bool any = false;
          for (const auto& e : fs::directory_iterator(from, ec))
            any |= e.is_directory() && e.path().filename().wstring().rfind(kSavePrefix, 0) == 0;
          if (!any) {
            MessageBoxW(g_wnd, L"No saves of this game in that folder.", kTitle, MB_ICONWARNING);
            break;
          }
          if (MessageBoxW(g_wnd, L"Replace the current saves with this backup?\nThe current saves are backed up first.", kTitle,
                          MB_YESNO | MB_ICONQUESTION) != IDYES)
            break;
          copy_saves(saves_dir(), backups_dir() / (L"saves-before-restore-" + stamp_now()));
          for (const auto& e : fs::directory_iterator(saves_dir(), ec))
            if (e.is_directory() && e.path().filename().wstring().rfind(kSavePrefix, 0) == 0) fs::remove_all(e.path(), ec);
          size_t n = copy_saves(from, saves_dir());
          MessageBoxW(g_wnd, (std::to_wstring(n) + L" save(s) restored.").c_str(), kTitle, MB_ICONINFORMATION);
          break;
        }
      }
      return 0;
    }
    case WM_SETUP:
      on_setup_update();
      return 0;
    case WM_PREP:
      on_prep_update();
      return 0;
    case WM_STARTUP:
      on_startup();
      return 0;
    case WM_FOUND: {
      std::unique_ptr<std::vector<fs::path>> v(reinterpret_cast<std::vector<fs::path>*>(lp));
      g_found = std::move(*v);
      g_searching = false;
      update_buttons();
      return 0;
    }
    case WM_DATASIZE: {
      std::unique_ptr<unsigned long long> n(reinterpret_cast<unsigned long long*>(lp));
      if (int(wp) != g_size_gen) return 0;
      g_data_bytes = *n;
      g_data_counted = true;
      refresh_data_row();
      return 0;
    }
    case WM_REMOVED:
      on_removed(reinterpret_cast<RemoveResult*>(lp));
      return 0;
    case WM_CHECKED:
      if (int(wp) != g_check_gen) return 0;
      show_checks();
      update_buttons();
      return 0;
    case WM_GAME_EXIT: {
      if (g_game) CloseHandle(g_game);
      g_game = nullptr;
      ShowWindow(g_wnd, SW_RESTORE);
      load_settings_controls();  // PC SETTINGS may have changed them
      if (wp != 0) {
        // The error as the game logged it (logs carry no personal data: they can be shared).
        fs::path log = newest_run_log();
        std::ifstream in(log);
        std::string line, error;
        while (std::getline(in, line))
          if (line.find(" F ") != std::string::npos && line.find("] ") != std::string::npos) {
            error = line.substr(line.find("] ") + 2);
            break;
          }
        g_note = L"The game stopped with an error" + (error.empty() ? std::wstring(L".") : L": " + widen(error)) + L" Log: " + log.wstring();
      }
      update_buttons();
      if (size_t n = Setup::new_spu_records(g_cfg); n && n != g_spu_declined && !g_setup.running()) {
        if (message(widen(ac4::strprintf("The game met %zu pieces of SPU code that were not translated ahead of time, so they ran slowly.\n\n"
                                         "Translate them now? The game is built again (a few minutes). Everything else stays as it is, and you can "
                                         "also do it later with More > Rebuild the game.",
                                         n)),
                    MB_YESNO | MB_ICONQUESTION) == IDYES)
          start_setup();
        else
          g_spu_declined = n;
      }
      return 0;
    }
    case WM_CTLCOLORSTATIC: {
      int id = GetDlgCtrlID(HWND(lp));
      HDC dc = HDC(wp);
      if (is_edit(id)) {  // a read-only edit box
        SetTextColor(dc, theme::kText);
        SetBkColor(dc, theme::kField);
        return LRESULT(theme::field_brush());
      }
      SetBkColor(dc, theme::kBg);
      const int step = current_step();
      if (id == kDiscState || id == kFilesState || id == kDataState) SetTextColor(dc, verdict_color(verdict_of(id)));
      else if (id == kStatus) SetTextColor(dc, step >= 3 || !g_note.empty() ? theme::kOrange : theme::kMuted);
      else if (id == kPrepText) SetTextColor(dc, step == 2 ? theme::kOrange : theme::kMuted);
      else if (id == kDiscHint) SetTextColor(dc, IsWindowVisible(item(kUseFound)) ? theme::kCyan : theme::kMuted);
      else if (int n = int(std::find(std::begin(kStepLabel), std::end(kStepLabel), id - kLabel) - std::begin(kStepLabel)); n < 3)
        SetTextColor(dc, n + 1 == step ? theme::kCyan : n + 1 < step ? theme::kText : theme::kMuted);
      else SetTextColor(dc, theme::kLabel);
      return LRESULT(theme::bg_brush());
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
      HDC dc = HDC(wp);
      SetTextColor(dc, theme::kText);
      SetBkColor(dc, theme::kField);
      return LRESULT(theme::field_brush());
    }
    case WM_DRAWITEM: {
      const auto* di = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
      if (di->CtlType != ODT_BUTTON) break;
      if (di->CtlID == kShortDesktop || di->CtlID == kShortStart) {
        theme::draw_check(*di, g_short_on[di->CtlID == kShortStart], di->hwndItem == theme::hot_button(), g_fonts, int(g_dpi));
        return TRUE;
      }
      theme::draw_button(*di, di->hwndItem == theme::hot_button(), di->CtlID == kPlay, g_fonts, int(g_dpi));
      return TRUE;
    }
    case WM_ACTIVATEAPP:
      if (wp) refresh_shortcut_boxes();  // the player may have deleted or made one meanwhile
      break;
    case WM_ERASEBKGND:
      return 1;  // WM_PAINT draws everything
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      RECT rc;
      GetClientRect(h, &rc);
      HDC mem = CreateCompatibleDC(dc);  // drawn off screen, then copied: no flicker
      HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
      HGDIOBJ old = SelectObject(mem, bmp);
      const std::wstring note = L"PC port " AC4_VERSION_W;
      theme::paint_background(mem, rc, S(kBand), int(g_dpi), g_fonts, kTitle, note.c_str());
      for (const Place& p : kPlaces)
        if (is_edit(p.id) && visible_place(p)) theme::frame_box(mem, place_rect(p), GetFocus() == item(p.id));
      for (int i = 0; i < 3; ++i) paint_step_mark(mem, i + 1, kStepY[i] + (i == 2 ? shift(kBelowAdv) : 0));
      {  // a line between the steps and the display options
        const int y = S(260 + kBand + shift(kBelowAdv));
        RECT line{S(16), y, S(544), y + std::max(1, S(1))};
        HBRUSH b = CreateSolidBrush(theme::kEdgeOff);
        FillRect(mem, &line, b);
        DeleteObject(b);
      }
      BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
      SelectObject(mem, old);
      DeleteObject(bmp);
      DeleteDC(mem);
      EndPaint(h, &ps);
      return 0;
    }
    case WM_DPICHANGED: {
      g_dpi = HIWORD(wp);
      const RECT* r = reinterpret_cast<const RECT*>(lp);
      SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      make_fonts();
      layout();
      return 0;
    }
    case WM_CLOSE:
      if ((g_setup.running() || g_prep.running() || g_removing) &&
          MessageBoxW(h, L"The launcher is still working. Stop it and close?", kTitle, MB_YESNO | MB_ICONQUESTION) != IDYES)
        return 0;
      g_setup.cancel();
      g_prep.cancel();
      DestroyWindow(h);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show_cmd) {
  g_inst = inst;
  wchar_t self_path[MAX_PATH * 4];
  GetModuleFileNameW(nullptr, self_path, DWORD(std::size(self_path)));
  g_self = self_path;
  // One launcher per install (a copy of the port in another folder may run beside it).
  std::wstring self_key = self_path;
  for (auto& ch : self_key) ch = wchar_t(towlower(ch));
  unsigned long long fnv = 1469598103934665603ull;
  for (wchar_t ch : self_key) fnv = (fnv ^ unsigned(ch)) * 1099511628211ull;
  HANDLE single = CreateMutexW(nullptr, TRUE, (L"Local\\ACVD-Port-Launcher-" + std::to_wstring(fnv)).c_str());
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    struct Find {
      std::wstring self;
      HWND found = nullptr;
    } find{self_key};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
      auto* f = reinterpret_cast<Find*>(lp);
      wchar_t cls[64] = {};
      GetClassNameW(h, cls, 64);
      DWORD pid = 0;
      GetWindowThreadProcessId(h, &pid);
      HANDLE p = std::wcscmp(cls, L"AcvdLauncher") == 0 ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
      if (!p) return TRUE;
      wchar_t path[MAX_PATH * 4];
      DWORD n = DWORD(std::size(path));
      std::wstring other = QueryFullProcessImageNameW(p, 0, path, &n) ? path : L"";
      CloseHandle(p);
      for (auto& ch : other) ch = wchar_t(towlower(ch));
      if (other == f->self) f->found = h;
      return f->found ? FALSE : TRUE;
    }, reinterpret_cast<LPARAM>(&find));
    if (find.found) SetForegroundWindow(find.found);
    return 0;
  }
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  INITCOMMONCONTROLSEX icc{sizeof icc, ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&icc);
  // A release launcher always builds the sources it carries (an older release's tree may lie
  // beside it); one built from a source tree uses that tree.
  g_embedded = has_embedded_source();
  if (!g_embedded) g_src = find_sources();
  if (g_src.empty() && !g_embedded) {
    MessageBoxW(nullptr, L"Put ACVD-Launcher.exe in the port's folder (the one with CMakeLists.txt, data and src).", kTitle, MB_ICONERROR);
    return 1;
  }
  // The launcher's own record of the chosen locations: beside it when that folder is writable.
  fs::path exe_dir = g_self.parent_path();
  // Started from inside the release zip, Windows runs a copy in a temporary folder: the install
  // folder and the launcher's record would be made there and lost.
  wchar_t temp[MAX_PATH + 1];
  if (g_embedded && GetTempPathW(DWORD(std::size(temp)), temp) && inside(exe_dir, temp)) {
    MessageBoxW(nullptr,
                L"ACVD-Launcher.exe was started from inside the zip (Windows runs it from a temporary folder).\n\n"
                L"Unzip ACVD-Port first: right-click the zip, Extract All..., choose a folder of your own, then start "
                L"ACVD-Launcher.exe from there.",
                kTitle, MB_ICONINFORMATION);
    return 1;
  }
  g_ini_path = (writable(exe_dir) ? exe_dir : port_appdata()) / "launcher.ini";
  {
    std::error_code ec;
    g_offer_pending = g_embedded && !fs::exists(g_ini_path, ec);  // a new copy: an earlier install may be offered
  }
  load_paths();
  // The game data folder: the port's (or, for a release launcher, the launcher's) folder's "local"
  // when it can be written, else under Local AppData.
  fs::path home = g_embedded ? exe_dir : g_src;
  if (g_cfg.data.empty()) g_cfg.data = writable(home / "local") ? home / "local" : port_appdata();
  g_cfg.src = g_embedded ? g_cfg.data / "source" : g_src;
  // The sources go where the game is known (never inside it); a first install waits for the place
  // question when the game data would go into Downloads or a cloud-synced folder (nothing is
  // written there before the player chose), an install already there gets them (its update shows).
  if (g_embedded && !g_cfg.disc.empty() && (has_install(g_cfg.data) || place_risk(g_cfg.data) == Risk::None || place_kept()))
    ensure_source(false);
  {
    std::error_code ec;
    if (g_cfg.files.empty() && fs::is_regular_file(g_cfg.data / "decrypted" / "EBOOT.elf", ec)) g_cfg.files = g_cfg.data / "decrypted";
  }

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof wc;
  wc.lpfnWndProc = wndproc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = theme::bg_brush();
  wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
  wc.lpszClassName = L"AcvdLauncher";
  RegisterClassExW(&wc);
  g_dpi = GetDpiForSystem();
  DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
  RECT r{0, 0, S(kClientW), S(client_h())};
  AdjustWindowRectExForDpi(&r, style, FALSE, 0, g_dpi);
  g_wnd = CreateWindowExW(0, wc.lpszClassName, L"ARMORED CORE: VERDICT DAY - PC port " AC4_VERSION_W, style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                          r.bottom - r.top, nullptr, nullptr, inst, nullptr);
  UINT dpi = GetDpiForWindow(g_wnd);
  if (dpi != g_dpi) {  // the window opened on a monitor with another scale
    g_dpi = dpi;
    r = RECT{0, 0, S(kClientW), S(client_h())};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, g_dpi);
    SetWindowPos(g_wnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
  }
  theme::dark_caption(g_wnd);
  create_controls();
  make_fonts();
  layout();
  set_text(kDiscEdit, g_cfg.disc.wstring());
  set_text(kFilesEdit, g_cfg.files.wstring());
  refresh_paths_from_ui();
  refresh_data_row();
  load_settings_controls();
  update_buttons();
  ShowWindow(g_wnd, show_cmd);
  PostMessageW(g_wnd, WM_STARTUP, 0, 0);
  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    if (IsDialogMessageW(g_wnd, &m)) continue;
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  CoUninitialize();
  CloseHandle(single);
  return 0;
}
