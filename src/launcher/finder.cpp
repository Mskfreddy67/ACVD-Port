#include "launcher/finder.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <string>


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

  bool over() const { return visited > 40000 || std::chrono::steady_clock::now() > end || (first_only && !found.empty()); }

  void walk(const fs::path& dir, int depth) {
    if (over()) return;
    std::error_code ec;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), stop; !ec && it != stop; it.increment(ec)) {
      if (over()) return;
      ++visited;
      std::error_code e2;
      const std::wstring name = it->path().filename().wstring();
      if (it->is_regular_file(e2)) {
        if (lower(name) == want) found.push_back(it->path());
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

std::vector<fs::path> search(const wchar_t* file, bool first_only) {
  Search s;
  s.want = lower(file);
  s.first_only = first_only;
  s.end = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  for (const auto& [dir, depth] : places()) s.walk(dir, depth);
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

}  // namespace launcher
