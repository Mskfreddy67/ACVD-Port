// HLE: cellGame - Game Content, Boot, Patch & GameData management
// A check (BootCheck / PatchCheck / DataCheck) opens a content permission that ContentPermit closes;
// CreateGameData makes a temporary /dev_hdd0/game/_GDATA_<n> folder that ContentPermit renames to
// the checked directory. Semantics and result codes follow the SDK (as documented by RPCS3).
#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>

#include "common/file.h"
#include "common/sfo.h"
#include "runtime/config.h"
#include "runtime/hle.h"
#include "runtime/vfs.h"

namespace rt {
namespace {

namespace fs = std::filesystem;

constexpr s32 CELL_GAME_RET_OK = 0;
constexpr s32 CELL_GAME_RET_NONE = 2;  // (1 is CELL_GAME_RET_CANCEL)
constexpr s32 CELL_GAME_ERROR_BROKEN = s32(0x8002cb05);
constexpr s32 CELL_GAME_ERROR_PARAM = s32(0x8002cb07);
constexpr s32 CELL_GAME_ERROR_ACCESS_ERROR = s32(0x8002cb09);
constexpr s32 CELL_GAME_ERROR_NOTSUPPORTED = s32(0x8002cb21);
constexpr s32 CELL_GAME_ERROR_FAILURE = s32(0x8002cb22);
constexpr s32 CELL_GAME_ERROR_INVALID_ID = s32(0x8002cb25);
constexpr s32 CELL_GAME_ERROR_EXIST = s32(0x8002cb26);
constexpr s32 CELL_GAME_ERROR_NOTPATCH = s32(0x8002cb27);

constexpr u32 CELL_GAME_GAMETYPE_DISC = 1;
constexpr u32 CELL_GAME_GAMETYPE_HDD = 2;
constexpr u32 CELL_GAME_GAMETYPE_GAMEDATA = 3;

constexpr s32 CELL_GAME_SIZEKB_NOTCALC = -1;
// 40 GiB - 256 KiB: games multiply this by 1024 in 32 bits; 40 GiB exactly (or the 50 GiB this
// file used to report) wraps to 0 or to a negative byte count.
constexpr s32 kHddFreeSizeKB = 40 * 1024 * 1024 - 256;

constexpr u32 CELL_GAME_PARAMID_TITLE = 0;
constexpr u32 CELL_GAME_PARAMID_TITLE_DEFAULT = 1;
constexpr u32 CELL_GAME_PARAMID_TITLE_JAPANESE = 2;
constexpr u32 CELL_GAME_PARAMID_TITLE_TURKISH = 21;
constexpr u32 CELL_GAME_PARAMID_TITLE_ID = 100;
constexpr u32 CELL_GAME_PARAMID_VERSION = 101;
constexpr u32 CELL_GAME_PARAMID_PARENTAL_LEVEL = 102;
constexpr u32 CELL_GAME_PARAMID_RESOLUTION = 103;
constexpr u32 CELL_GAME_PARAMID_SOUND_FORMAT = 104;
constexpr u32 CELL_GAME_PARAMID_APP_VER = 106;

struct CellGameContentSize {
  bes32 hddFreeSizeKB;
  bes32 sizeKB;
  bes32 sysSizeKB;
};

struct CellGameSetInitParams {
  char title[128];
  char titleId[10];
  char reserved0[2];
  char version[6];
  char reserved1[66];
};

// The open content permission (RPCS3: content_permission).
struct Permission {
  bool active = false;     // a check ran and ContentPermit has not closed it yet
  std::string dir;         // "" = the disc's PS3_GAME, else the folder under /dev_hdd0/game
  bool can_create = false; // GAMEDATA check: CreateGameData / SetParamString allowed
  bool exists = false;
  fs::path temp;           // host path of the CreateGameData folder
  std::string temp_guest;
  ac4::sfo::Map sfo;
};
std::mutex g_mutex;
Permission g_perm;

const std::string& title_id() {
  static const std::string def = "BLUS31194";
  return cfg().title_id.empty() ? def : cfg().title_id;
}

bool host_path(const std::string& guest, fs::path& out) {
  vfs::Resolved r;
  if (!vfs::resolve(guest, r, false)) return false;
  out = r.host;
  return true;
}

// PARAM.SFO of a guest content folder; false when absent or unreadable.
bool load_sfo(const std::string& guest_dir, ac4::sfo::Map& out, bool* broken = nullptr) {
  fs::path host;
  std::error_code ec;
  if (!host_path(guest_dir + "/PARAM.SFO", host) || !fs::is_regular_file(host, ec)) return false;
  try {
    out = ac4::sfo::parse(ac4::read_file(host));
    return true;
  } catch (...) {
    if (broken) *broken = true;
    return false;
  }
}

std::string guest_dir_of(const Permission& p) { return p.dir.empty() ? "/dev_bdvd/PS3_GAME" : "/dev_hdd0/game/" + p.dir; }

// Bytes of a folder tree with each file rounded up to 1 KiB; -1 when it does not exist.
s64 tree_bytes(const fs::path& p) {
  std::error_code ec;
  if (!fs::is_directory(p, ec)) return -1;
  u64 total = 0;
  for (const auto& e : fs::recursive_directory_iterator(p, ec))
    if (e.is_regular_file(ec)) total += (e.file_size(ec) + 1023) / 1024 * 1024;
  return s64(total);
}

void fill_size(Ptr<CellGameContentSize> size, s32 size_kb, s32 sys_kb) {
  if (!size) return;
  size->hddFreeSizeKB = kHddFreeSizeKB;
  size->sizeKB = size_kb;
  size->sysSizeKB = sys_kb;
}

// Folders left by a CreateGameData whose ContentPermit never came (the run ended mid-install).
void remove_stale_temp_folders() {
  static bool done = false;
  if (done) return;
  done = true;
  fs::path games;
  if (!host_path("/dev_hdd0/game", games)) return;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(games, ec)) {
    if (!e.is_directory(ec) || e.path().filename().string().rfind("_GDATA_", 0) != 0) continue;
    ac4::guard_write(e.path());
    fs::remove_all(e.path(), ec);
    LOG_I("game", "removed unfinished game data folder '%s'", e.path().filename().string().c_str());
  }
}

s32 cellGameBootCheck(Ptr<be32> type, Ptr<be32> attributes, Ptr<CellGameContentSize> size, Ptr<char> dirName) {
  if (!type || !attributes) return CELL_GAME_ERROR_PARAM;
  std::lock_guard lock(g_mutex);
  remove_stale_temp_folders();
  *type = CELL_GAME_GAMETYPE_DISC;
  *attributes = 0;
  fill_size(size, CELL_GAME_SIZEKB_NOTCALC, 4);
  if (dirName) write_cstr(dirName.addr, title_id(), 32);
  g_perm = Permission{};
  g_perm.active = true;
  g_perm.exists = true;
  load_sfo("/dev_bdvd/PS3_GAME", g_perm.sfo);
  LOG_I("game", "cellGameBootCheck: disc game %s", title_id().c_str());
  return CELL_OK;
}

s32 cellGamePatchCheck(Ptr<CellGameContentSize> size, u32 /*reserved*/) {
  LOG_I("game", "cellGamePatchCheck: booted from disc -> CELL_GAME_ERROR_NOTPATCH");
  return CELL_GAME_ERROR_NOTPATCH;
}

s32 cellGameDataCheck(u32 type, Ptr<char> dirName, Ptr<CellGameContentSize> size) {
  if (type < CELL_GAME_GAMETYPE_DISC || type > CELL_GAME_GAMETYPE_GAMEDATA || (type != CELL_GAME_GAMETYPE_DISC && !dirName))
    return CELL_GAME_ERROR_PARAM;
  std::lock_guard lock(g_mutex);
  Permission p;
  if (type != CELL_GAME_GAMETYPE_DISC) {
    p.dir = read_cstr(dirName.addr, 32);
    if (p.dir.empty() || p.dir.find('/') != std::string::npos || p.dir.find("..") != std::string::npos) return CELL_GAME_ERROR_PARAM;
  }
  const std::string dir = guest_dir_of(p);
  bool broken = false;
  bool found = load_sfo(dir, p.sfo, &broken);
  std::string cat = ac4::sfo::get_string(p.sfo, "CATEGORY");
  bool cat_ok = type == CELL_GAME_GAMETYPE_DISC ? cat == "DG"
                : type == CELL_GAME_GAMETYPE_HDD ? (cat == "HG" || cat == "AP" || cat == "AM" || cat == "AV" || cat == "AT" || cat == "CB" || cat == "HM")
                                                 : cat == "GD";
  if (broken || (found && !cat_ok)) {
    LOG_W("game", "cellGameDataCheck(type %u, '%s'): PARAM.SFO broken or CATEGORY '%s' -> CELL_GAME_ERROR_BROKEN", type, dir.c_str(), cat.c_str());
    g_perm = Permission{};
    return CELL_GAME_ERROR_BROKEN;
  }
  fill_size(size, found ? CELL_GAME_SIZEKB_NOTCALC : 0, 0);
  p.active = true;
  p.can_create = type == CELL_GAME_GAMETYPE_GAMEDATA;
  p.exists = found;
  if (!found) p.sfo.clear();
  g_perm = std::move(p);
  LOG_I("game", "cellGameDataCheck(type %u, '%s'): %s", type, dir.c_str(), found ? "present -> CELL_GAME_RET_OK" : "absent -> CELL_GAME_RET_NONE");
  return found ? CELL_GAME_RET_OK : CELL_GAME_RET_NONE;
}

s32 cellGameContentPermit(Ptr<char> contentInfoPath, Ptr<char> usrdirPath) {
  if (!contentInfoPath || !usrdirPath) return CELL_GAME_ERROR_PARAM;
  std::lock_guard lock(g_mutex);
  if (!g_perm.active) {
    LOG_W("game", "cellGameContentPermit without a check -> CELL_GAME_ERROR_FAILURE");
    return CELL_GAME_ERROR_FAILURE;
  }
  Permission p = std::move(g_perm);
  g_perm = Permission{};
  const std::string dir = guest_dir_of(p);
  if (p.temp.empty() && !p.exists) {
    write_cstr(contentInfoPath.addr, "", 128);
    write_cstr(usrdirPath.addr, "", 128);
    LOG_I("game", "cellGameContentPermit: '%s' does not exist -> empty paths", dir.c_str());
    return CELL_OK;
  }
  std::error_code ec;
  if (!p.temp.empty()) {
    fs::path final_dir;
    if (!host_path(dir, final_dir)) return CELL_GAME_ERROR_ACCESS_ERROR;
    ac4::guard_write(final_dir);
    ac4::write_file(p.temp / "PARAM.SFO", ac4::sfo::build(p.sfo));
    fs::rename(p.temp, final_dir, ec);
    if (ec) {
      LOG_E("game", "cellGameContentPermit: could not move '%s' to '%s': %s", p.temp_guest.c_str(), dir.c_str(), ec.message().c_str());
    } else {
      LOG_I("game", "cellGameContentPermit: created '%s' from '%s'", dir.c_str(), p.temp_guest.c_str());
    }
  } else if (p.can_create) {
    fs::path host;
    if (host_path(dir + "/PARAM.SFO", host)) {
      ac4::guard_write(host);
      ac4::write_file(host, ac4::sfo::build(p.sfo));
    }
  }
  write_cstr(contentInfoPath.addr, dir, 128);
  write_cstr(usrdirPath.addr, dir + "/USRDIR", 128);
  LOG_I("game", "cellGameContentPermit -> info=%s, usr=%s/USRDIR", dir.c_str(), dir.c_str());
  return CELL_OK;
}

s32 cellGameCreateGameData(Ptr<CellGameSetInitParams> init, Ptr<char> tmp_contentInfoPath, Ptr<char> tmp_usrdirPath) {
  if (!init) return CELL_GAME_ERROR_PARAM;
  std::lock_guard lock(g_mutex);
  if (!g_perm.active || g_perm.dir.empty()) return CELL_GAME_ERROR_FAILURE;
  if (!g_perm.can_create) return CELL_GAME_ERROR_NOTSUPPORTED;
  if (g_perm.exists) return CELL_GAME_ERROR_EXIST;
  const std::string name =
      "_GDATA_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
  const std::string info = "/dev_hdd0/game/" + name, usr = info + "/USRDIR";
  fs::path host_info, host_usr;
  if (!host_path(info, host_info) || !host_path(usr, host_usr)) return CELL_GAME_ERROR_ACCESS_ERROR;
  ac4::guard_write(host_usr);
  std::error_code ec;
  fs::create_directories(host_usr, ec);
  if (ec) {
    LOG_E("game", "cellGameCreateGameData: could not create '%s': %s", usr.c_str(), ec.message().c_str());
    return CELL_GAME_ERROR_ACCESS_ERROR;
  }
  if (tmp_contentInfoPath) write_cstr(tmp_contentInfoPath.addr, info, 128);
  if (tmp_usrdirPath) write_cstr(tmp_usrdirPath.addr, usr, 128);
  g_perm.temp = host_info;
  g_perm.temp_guest = info;
  g_perm.sfo.clear();
  ac4::sfo::set_string(g_perm.sfo, "CATEGORY", "GD", 4);
  ac4::sfo::set_string(g_perm.sfo, "TITLE_ID", std::string(init->titleId, strnlen(init->titleId, sizeof(init->titleId))), 16);
  ac4::sfo::set_string(g_perm.sfo, "TITLE", std::string(init->title, strnlen(init->title, sizeof(init->title))), 128);
  ac4::sfo::set_string(g_perm.sfo, "VERSION", std::string(init->version, strnlen(init->version, sizeof(init->version))), 8);
  LOG_I("game", "cellGameCreateGameData: temporary '%s' for '%s' (title id %s)", info.c_str(), g_perm.dir.c_str(),
        ac4::sfo::get_string(g_perm.sfo, "TITLE_ID").c_str());
  return CELL_OK;
}

s32 cellGameGetSizeKB(Ptr<bes32> size) {
  if (!size) return CELL_GAME_ERROR_PARAM;
  *size = 0;
  std::lock_guard lock(g_mutex);
  if (!g_perm.active) return CELL_GAME_ERROR_FAILURE;
  fs::path host = g_perm.temp;
  if (host.empty() && !host_path(guest_dir_of(g_perm), host)) return CELL_GAME_ERROR_ACCESS_ERROR;
  s64 bytes = tree_bytes(host);
  if (bytes > 0) *size = s32(std::min<s64>(bytes / 1024, 0x7fffffff));
  LOG_I("game", "cellGameGetSizeKB -> %d KB", s32(*size));
  return CELL_OK;
}

// SFO key of a string parameter id ("" = invalid id).
std::string string_key(s32 id) {
  if (id == CELL_GAME_PARAMID_TITLE || id == CELL_GAME_PARAMID_TITLE_DEFAULT) return "TITLE";
  if (id >= s32(CELL_GAME_PARAMID_TITLE_JAPANESE) && id <= s32(CELL_GAME_PARAMID_TITLE_TURKISH))
    return ac4::strprintf("TITLE_%02d", id - s32(CELL_GAME_PARAMID_TITLE_JAPANESE));
  if (id == CELL_GAME_PARAMID_TITLE_ID) return "TITLE_ID";
  if (id == CELL_GAME_PARAMID_VERSION) return "VERSION";
  if (id == CELL_GAME_PARAMID_APP_VER) return "APP_VER";
  return "";
}

s32 cellGameGetParamString(s32 id, Ptr<char> buf, u32 bufsize) {
  if (!buf || bufsize == 0) return CELL_GAME_ERROR_PARAM;
  std::lock_guard lock(g_mutex);
  const std::string key = string_key(id);
  if (key.empty()) return CELL_GAME_ERROR_INVALID_ID;
  std::string val = ac4::sfo::get_string(g_perm.sfo, key);
  if (val.empty() && g_perm.dir.empty()) {  // disc game without a readable PARAM.SFO
    if (key == "TITLE_ID") val = title_id();
    else if (key == "TITLE") val = cfg().title.empty() ? "ARMORED CORE: VERDICT DAY" : cfg().title;
    else if (key == "VERSION" || key == "APP_VER") val = "01.00";
  }
  write_cstr(buf.addr, val, bufsize);
  LOG_I("game", "cellGameGetParamString(%d %s) -> '%s'", id, key.c_str(), val.c_str());
  return CELL_OK;
}

s32 cellGameGetParamInt(s32 id, Ptr<bes32> value) {
  if (!value) return CELL_GAME_ERROR_PARAM;
  std::lock_guard lock(g_mutex);
  const char* key = id == s32(CELL_GAME_PARAMID_PARENTAL_LEVEL) ? "PARENTAL_LEVEL"
                    : id == s32(CELL_GAME_PARAMID_RESOLUTION)   ? "RESOLUTION"
                    : id == s32(CELL_GAME_PARAMID_SOUND_FORMAT) ? "SOUND_FORMAT"
                                                                : nullptr;
  if (!key) return CELL_GAME_ERROR_INVALID_ID;
  u32 def = id == s32(CELL_GAME_PARAMID_PARENTAL_LEVEL) ? 1 : 0;
  *value = s32(ac4::sfo::get_int(g_perm.sfo, key, def));
  LOG_I("game", "cellGameGetParamInt(%d %s) -> %d", id, key, s32(*value));
  return CELL_OK;
}

s32 cellGameSetParamString(s32 id, Ptr<char> buf) {
  if (!buf) return CELL_GAME_ERROR_PARAM;
  std::lock_guard lock(g_mutex);
  if (!g_perm.active) return CELL_GAME_ERROR_FAILURE;
  const std::string key = string_key(id);
  if (key.empty()) return CELL_GAME_ERROR_INVALID_ID;
  if (!g_perm.can_create || key.rfind("TITLE", 0) != 0 || key == "TITLE_ID") return CELL_GAME_ERROR_NOTSUPPORTED;
  ac4::sfo::set_string(g_perm.sfo, key, read_cstr(buf.addr, 128), 128);
  LOG_I("game", "cellGameSetParamString(%d %s, '%s')", id, key.c_str(), read_cstr(buf.addr, 128).c_str());
  return CELL_OK;
}

s32 cellGameContentErrorDialog(s32 type, s32 errNeedSizeKB, Ptr<char> dirName) {
  LOG_W("game", "cellGameContentErrorDialog(type=%d, size=%d)", type, errNeedSizeKB);
  return CELL_OK;
}

}  // namespace

static hle::Module s_module("cellGame", {
    HLE_FN(cellGameBootCheck),
    HLE_FN(cellGamePatchCheck),
    HLE_FN(cellGameDataCheck),
    HLE_FN(cellGameContentPermit),
    HLE_FN(cellGameGetSizeKB),
    HLE_FN(cellGameGetParamString),
    HLE_FN(cellGameGetParamInt),
    HLE_FN(cellGameSetParamString),
    HLE_FN(cellGameCreateGameData),
    HLE_FN(cellGameContentErrorDialog),
});

}  // namespace rt
