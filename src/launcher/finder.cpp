#include "launcher/finder.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <string>

#include "common/file.h"
#include "common/sfo.h"
#include "launcher/process.h"


namespace launcher {
namespace {

std::wstring lower(std::wstring s) {
  for (wchar_t& c : s) c = wchar_t(towlower(c));
  return s;
}

fs::path known(REFKNOWNFOLDERID id) {
  PWSTR p = nullptr;
  fs::path r;
  if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) r = p;
  CoTaskMemFree(p);
  return r;
}

struct Search {
  std::wstring want;  // lower-case file name
  std::vector<fs::path> found;
  size_t visited = 0;
  std::chrono::steady_clock::time_point end;
  bool first_only = false;
  bool dirs = false;  // match folders by name (and do not enter them) instead of files

  bool over() const { return visited > 40000 || std::chrono::steady_clock::now() > end || (first_only && !found.empty()); }

  void walk(const fs::path& dir, int depth) {
    if (over()) return;
    std::error_code ec;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), stop; !ec && it != stop; it.increment(ec)) {
      if (over()) return;
      ++visited;
      std::error_code e2;
      const std::wstring name = it->path().filename().wstring();
      if (!dirs && it->is_regular_file(e2)) {
        if (lower(name) == want) found.push_back(it->path());
      } else if (dirs && it->is_directory(e2) && lower(name) == want) {
        found.push_back(it->path());
      } else if (depth > 0 && it->is_directory(e2) && !it->is_symlink(e2)) {
        const std::wstring l = lower(name);
        // Never worth entering: the system, recycle bins, game libraries and tool caches.
        if (l == L"windows" || l == L"$recycle.bin" || l == L"system volume information" || l == L"programdata" || l == L"node_modules" ||
            l == L".git" || l == L"steamapps" || l == L"appdata")
          continue;
        walk(it->path(), depth - 1);
      }
    }
  }
};

// The places to look, with how deep: the player's own folders, the program folders, and the first
// levels of each local drive (D:\RPCS3, D:\Games\RPCS3, D:\Downloads).
std::vector<std::pair<fs::path, int>> places() {
  std::vector<std::pair<fs::path, int>> v;
  for (const fs::path& p : {known(FOLDERID_Downloads), known(FOLDERID_Desktop), known(FOLDERID_Documents)})
    if (!p.empty()) v.push_back({p, 3});
  for (const fs::path& p : {known(FOLDERID_ProgramFiles), known(FOLDERID_ProgramFilesX86)})
    if (!p.empty()) v.push_back({p, 2});
  if (fs::path p = known(FOLDERID_LocalAppData); !p.empty()) v.push_back({p / "Programs", 2});
  wchar_t drives[256] = {};
  GetLogicalDriveStringsW(255, drives);
  for (const wchar_t* d = drives; *d; d += wcslen(d) + 1)
    if (GetDriveTypeW(d) == DRIVE_FIXED) v.push_back({fs::path(d), 2});
  return v;
}

std::vector<fs::path> search(const wchar_t* file, bool first_only, bool dirs = false, int extra_depth = 0) {
  Search s;
  s.want = lower(file);
  s.first_only = first_only;
  s.dirs = dirs;
  s.end = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  for (const auto& [dir, depth] : places()) s.walk(dir, depth + extra_depth);
  std::sort(s.found.begin(), s.found.end());
  s.found.erase(std::unique(s.found.begin(), s.found.end()), s.found.end());
  return s.found;
}

}  // namespace

fs::path find_rpcs3() {
  auto v = search(L"rpcs3.exe", true);
  return v.empty() ? fs::path() : v.front();
}

std::vector<fs::path> find_pups() { return search(L"PS3UPDAT.PUP", false); }

namespace {

// The title id in <root>\PS3_GAME\PARAM.SFO, or empty.
std::string title_of(const fs::path& root) {
  std::error_code ec;
  const fs::path sfo = root / "PS3_GAME" / "PARAM.SFO";
  if (!fs::is_regular_file(sfo, ec)) return {};
  try {
    return ac4::sfo::get_string(ac4::sfo::parse(ac4::read_file(sfo)), "TITLE_ID");
  } catch (const std::exception&) {
    return {};
  }
}

}  // namespace

fs::path game_root(const fs::path& p) {
  std::error_code ec;
  for (fs::path q = p; !q.empty(); q = q.parent_path()) {
    if (fs::is_directory(q / "PS3_GAME", ec)) return q;
    if (q == q.root_path() || q.parent_path() == q) break;
  }
  return {};
}

std::vector<fs::path> find_games(const std::vector<std::string>& title_ids, const fs::path& rpcs3_exe) {
  std::vector<fs::path> roots, out;
  // RPCS3's list of the games it has booted: lines "BLUS31194: D:/Games/ACVD/".
  if (!rpcs3_exe.empty()) {
    for (const fs::path& yml : {rpcs3_exe.parent_path() / "config" / "games.yml", rpcs3_exe.parent_path() / "games.yml"}) {
      std::ifstream in(yml);
      std::string line;
      while (std::getline(in, line)) {
        const size_t colon = line.find(':');
        if (colon == std::string::npos || colon + 1 >= line.size()) continue;
        std::string path = line.substr(colon + 1);
        path.erase(0, path.find_first_not_of(" \t\"'"));
        while (!path.empty() && (path.back() == ' ' || path.back() == '\r' || path.back() == '"' || path.back() == '\'' || path.back() == '/'))
          path.pop_back();
        if (!path.empty()) roots.push_back(fs::path(widen(path)));
      }
    }
  }
  // Folders named PS3_GAME in the usual places, one level deeper than the RPCS3 search
  // (D:\Games\PS3\<game>\PS3_GAME).
  for (const fs::path& p : search(L"PS3_GAME", false, true, 1)) roots.push_back(p.parent_path());
  for (const fs::path& r : roots) {
    const std::string id = title_of(r);
    if (std::find(title_ids.begin(), title_ids.end(), id) == title_ids.end()) continue;
    bool seen = false;
    for (const fs::path& o : out) {
      std::error_code e;
      seen |= o == r || fs::equivalent(o, r, e);
    }
    if (!seen) out.push_back(r.lexically_normal());
  }
  return out;
}

}  // namespace launcher
