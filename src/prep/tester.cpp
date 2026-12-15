// Tester package helpers: settings.ini defaults and the feedback report (make-report).
// The report holds only what helps to find a problem: the newest run's log (trimmed: start, every
// warning and error, the end), the settings file, a frame-time summary, system information (CPU,
// GPU and driver, OS, RAM, display) and the setup log's end. It never reads the saves (user\savedata)
// or anything outside the install folder; paths are written relative to the install folder and the
// profile folder / account name are redacted (common/privacy.h).
#include <windows.h>
#include <dxgi.h>
#include <cpuid.h>

#include <algorithm>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>

#include "common/privacy.h"
#include "common/settings_file.h"
#include "prep/formats.h"
#include "zlib.h"

namespace ac4::prep {

namespace {

// ---- a minimal zip writer (deflate, no zip64; the report is small) ----
class Zip {
 public:
  void add(const std::string& name, const std::string& data) {
    uLong crc = crc32(0, reinterpret_cast<const Bytef*>(data.data()), uInt(data.size()));
    std::string comp(compressBound(uLong(data.size())) + 64, '\0');
    z_stream s{};
    deflateInit2(&s, 9, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
    s.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    s.avail_in = uInt(data.size());
    s.next_out = reinterpret_cast<Bytef*>(comp.data());
    s.avail_out = uInt(comp.size());
    deflate(&s, Z_FINISH);
    comp.resize(s.total_out);
    deflateEnd(&s);
    Entry e{name, crc, u32(comp.size()), u32(data.size()), u32(out_.size())};
    put32(0x04034b50), put16(20), put16(0x0800), put16(8), put16(0), put16(0x21);  // UTF-8 names; fixed date 1980-01-01
    put32(crc), put32(e.csize), put32(e.usize), put16(u16(name.size())), put16(0);
    out_ += name;
    out_ += comp;
    entries_.push_back(e);
  }
  std::string finish() {
    u32 cd = u32(out_.size());
    for (const Entry& e : entries_) {
      put32(0x02014b50), put16(20), put16(20), put16(0x0800), put16(8), put16(0), put16(0x21);
      put32(e.crc), put32(e.csize), put32(e.usize), put16(u16(e.name.size())), put16(0), put16(0), put16(0), put16(0);
      put32(0), put32(e.offset);
      out_ += e.name;
    }
    u32 cds = u32(out_.size()) - cd;
    put32(0x06054b50), put16(0), put16(0), put16(u16(entries_.size())), put16(u16(entries_.size())), put32(cds), put32(cd), put16(0);
    return out_;
  }

 private:
  struct Entry {
    std::string name;
    u32 crc, csize, usize, offset;
  };
  void put16(u16 v) { out_ += char(v & 0xFF), out_ += char(v >> 8); }
  void put32(u32 v) { put16(u16(v)), put16(u16(v >> 16)); }
  std::string out_;
  std::vector<Entry> entries_;
};

std::string read_text(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
  if (from.empty()) return s;
  for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
  return s;
}

// Paths of this install written as <install>, both slash styles and the Wine Z: form, then the
// profile folder and account name (privacy.cpp).
struct Redactor {
  std::vector<std::string> forms;
  explicit Redactor(const fs::path& install) {
    std::string a = fs::absolute(install).lexically_normal().string();
    while (!a.empty() && (a.back() == '\\' || a.back() == '/')) a.pop_back();
    std::string b = replace_all(a, "\\", "/"), c = replace_all(a, "/", "\\");
    for (const std::string& s : {a, b, c}) forms.push_back(s);
    if (c.size() > 2 && c[1] == ':') forms.push_back(c.substr(2));  // Z:\home\... -> \home\...
    if (b.size() > 2 && b[1] == ':') forms.push_back(b.substr(2));
    std::sort(forms.begin(), forms.end(), [](const std::string& x, const std::string& y) { return x.size() > y.size(); });
  }
  std::string operator()(std::string s) const {
    for (const std::string& f : forms) s = replace_all(s, f, "<install>");
    return redact_personal(s);
  }
};

std::string cpu_brand() {
  unsigned a, b, c, d;
  char brand[49] = {};
  if (__get_cpuid(0x80000000, &a, &b, &c, &d) && a >= 0x80000004) {
    for (unsigned i = 0; i < 3; ++i) {
      __get_cpuid(0x80000002 + i, &a, &b, &c, &d);
      std::memcpy(brand + 16 * i, &a, 4), std::memcpy(brand + 16 * i + 4, &b, 4);
      std::memcpy(brand + 16 * i + 8, &c, 4), std::memcpy(brand + 16 * i + 12, &d, 4);
    }
  }
  std::string s = brand;
  s.erase(0, s.find_first_not_of(' '));
  while (!s.empty() && s.back() == ' ') s.pop_back();
  return s.empty() ? "unknown" : s;
}

std::string system_info() {
  std::string s;
  __builtin_cpu_init();
  bool v3 = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("bmi2");
  SYSTEM_INFO si{};
  GetNativeSystemInfo(&si);
  s += strprintf("cpu: %s, %u logical processors, x86-64-v3 %s\n", cpu_brand().c_str(), si.dwNumberOfProcessors, v3 ? "yes" : "NO");
  MEMORYSTATUSEX ms{};
  ms.dwLength = sizeof ms;
  GlobalMemoryStatusEx(&ms);
  s += strprintf("ram: %.1f GB total, %.1f GB free\n", ms.ullTotalPhys / 1073741824.0, ms.ullAvailPhys / 1073741824.0);
  using RtlGetVersion_t = LONG(WINAPI*)(OSVERSIONINFOW*);
  OSVERSIONINFOW ov{};
  ov.dwOSVersionInfoSize = sizeof ov;
  if (auto f = reinterpret_cast<RtlGetVersion_t>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"))) f(&ov);
  s += strprintf("os: Windows %lu.%lu build %lu", ov.dwMajorVersion, ov.dwMinorVersion, ov.dwBuildNumber);
  using wine_get_version_t = const char*(CDECL*)();
  if (auto w = reinterpret_cast<wine_get_version_t>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")))
    s += std::string(" (Wine ") + w() + ")";
  s += "\n";
  IDXGIFactory1* fac = nullptr;
  if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac)))) {
    IDXGIAdapter1* ad = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i) {
      DXGI_ADAPTER_DESC1 d{};
      ad->GetDesc1(&d);
      char name[256] = {};
      WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name - 1, nullptr, nullptr);
      LARGE_INTEGER umd{};
      std::string drv = "unknown";
      if (SUCCEEDED(ad->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
        drv = strprintf("%u.%u.%u.%u", unsigned(HIWORD(umd.HighPart)), unsigned(LOWORD(umd.HighPart)), unsigned(HIWORD(umd.LowPart)),
                        unsigned(LOWORD(umd.LowPart)));
      s += strprintf("gpu %u: %s, vendor 0x%04x device 0x%04x, %llu MB video memory, driver %s%s\n", i, name, d.VendorId, d.DeviceId,
                     (unsigned long long)(d.DedicatedVideoMemory >> 20), drv.c_str(), (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? " (software)" : "");
      ad->Release();
    }
    fac->Release();
  }
  DEVMODEW dm{};
  dm.dmSize = sizeof dm;
  if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm))
    s += strprintf("primary display: %lux%lu @ %lu Hz\n", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
  return s;
}

// Frame-time summary of a run log (as runsum25.py, without scene marks): per minute the median of
// the 5-second "frame times" lines, plus counts of what usually explains a problem.
std::string perf_summary(const std::string& log) {
  std::regex ft(R"(^\[ *([0-9.]+) .*frame times .*mean ([0-9.]+) ms)");
  std::map<int, std::vector<double>> per_min;
  std::vector<double> all;
  int interp = 0, errors = 0, fatal = 0;
  long audio_missed = 0;
  std::map<std::string, int> warnings;
  std::vector<std::string> crash;
  double last_t = 0;
  std::istringstream in(log);
  std::string line;
  std::smatch m;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.size() > 14 && line[0] == '[') last_t = std::atof(line.c_str() + 1);
    if (line.find("frame times") != std::string::npos && std::regex_search(line, m, ft)) {
      double t = std::stod(m[1]), ms = std::stod(m[2]);
      per_min[int(t / 60)].push_back(ms);
      all.push_back(ms);
      continue;
    }
    size_t am = line.find("missed ");
    if (line.find("perf] audio:") != std::string::npos && am != std::string::npos) audio_missed += std::atol(line.c_str() + am + 7);
    if (line.find("compiled chunks vs interpreted") != std::string::npos && std::regex_search(line, std::regex("interp [1-9]"))) ++interp;
    std::string head = line.substr(0, std::min<size_t>(line.size(), 20));
    if (head.find(" W ") != std::string::npos && line.find(" hle]") == std::string::npos && line.size() > 24)
      ++warnings[line.substr(24, std::min<size_t>(90, line.size() - 24))];
    if (head.find(" E ") != std::string::npos) ++errors;
    if (head.find(" F ") != std::string::npos || line.find("Panic") != std::string::npos) ++fatal;
    if (head.find(" F ") != std::string::npos || line.find("Panic") != std::string::npos || line.find("unhandled exception") != std::string::npos ||
        line.find("access violation") != std::string::npos || line.find("crash") != std::string::npos)
      if (crash.size() < 40) crash.push_back(line);
  }
  auto median = [](std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0.0 : v[v.size() / 2];
  };
  std::string s = strprintf("run length %.0f s; frame-time lines %zu; overall median %.1f ms (%.1f fps)\n", last_t, all.size(), median(all),
                            all.empty() ? 0.0 : 1000.0 / median(all));
  s += "minute  median ms  max of 5-s means  (16.7 = 60 fps, 33.3 = 30 fps: the game runs missions at 30)\n";
  for (const auto& [min, v] : per_min)
    s += strprintf("%6d  %9.1f  %8.1f\n", min, median(v), *std::max_element(v.begin(), v.end()));
  s += strprintf("audio periods missed %ld | lines with interpreted SPU code %d | errors %d | fatal/panic %d\n", audio_missed, interp, errors, fatal);
  s += strprintf("warnings (%zu kinds):\n", warnings.size());
  for (const auto& [w, n] : warnings) s += strprintf("  %5d x %s\n", n, w.c_str());
  if (!crash.empty()) {
    s += "crash / exception lines:\n";
    for (const auto& c : crash) s += "  " + c + "\n";
  }
  return s;
}

// The log trimmed to what matters: the first 300 lines, every warning/error/fatal line (up to 3000,
// repeated texts counted once per 100), the last 600 lines.
std::string trim_log(const std::string& log) {
  std::vector<std::string> lines;
  std::istringstream in(log);
  for (std::string l; std::getline(in, l);) lines.push_back(l);
  const size_t head = 300, tail = 600;
  if (lines.size() <= head + tail + 3000) return log;
  std::string s;
  for (size_t i = 0; i < head; ++i) s += lines[i] + "\n";
  s += strprintf("... [make-report: %zu lines omitted; warnings and errors from them follow]\n", lines.size() - head - tail);
  std::map<std::string, int> seen;
  size_t kept = 0;
  for (size_t i = head; i + tail < lines.size() && kept < 3000; ++i) {
    const std::string& l = lines[i];
    std::string h = l.substr(0, std::min<size_t>(l.size(), 20));
    if (h.find(" W ") == std::string::npos && h.find(" E ") == std::string::npos && h.find(" F ") == std::string::npos) continue;
    std::string key = l.size() > 24 ? l.substr(24, 60) : l;
    if (seen[key]++ % 100) continue;
    s += l + "\n";
    ++kept;
  }
  s += "... [make-report: end of the log follows]\n";
  for (size_t i = lines.size() - tail; i < lines.size(); ++i) s += lines[i] + "\n";
  return s;
}

}  // namespace

std::string write_default_settings(const fs::path& file) {
  std::error_code ec;
  bool existed = fs::exists(file, ec);
  std::vector<std::string> notes;
  Ini ini = settings::load_or_create(file, &notes);
  if (existed) return "settings kept: " + file.string();
  DEVMODEW dm{};
  dm.dmSize = sizeof dm;
  unsigned h = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) ? dm.dmPelsHeight : 1080;
  // The game is CPU-bound; above 1440 lines a 75 % scale keeps the GPU cost at about 1620p.
  int scale = h > 1440 ? 75 : 100;
  ini.set("display", "mode", "borderless");
  ini.set("display", "fps", "60");  // the cap: menus run 60, missions at the game's own 30
  ini.set("display", "render_scale", std::to_string(scale));
  ini.save(file);
  return strprintf("settings written: %s (borderless, fps cap 60, render_scale %d for a %u-line display)", file.string().c_str(), scale, h);
}

std::string make_report(const fs::path& install, const fs::path& out_zip) {
  Redactor red(install);
  Zip zip;
  std::string listing;
  auto add = [&](const std::string& name, const std::string& text) {
    std::string t = red(text);
    zip.add(name, t);
    listing += strprintf("  %-14s %8zu bytes\n", name.c_str(), t.size());
  };
  // The newest run.
  fs::path runs = install / "local" / "runs", newest;
  std::error_code ec;
  if (fs::is_directory(runs, ec))
    for (const auto& e : fs::directory_iterator(runs, ec))
      if (e.is_directory() && fs::exists(e.path() / "acvd.log") && (newest.empty() || e.path().filename() > newest.filename())) newest = e.path();
  std::string info = "ACVD native port feedback report\n";
  {
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_s(&tm, &now);
    char b[32];
    std::strftime(b, sizeof b, "%Y-%m-%d %H:%M UTC", &tm);
    info += std::string("made: ") + b + "\n";
  }
  info += "port version: " + read_text(install / "port" / "VERSION");
  info += system_info();
  info += "newest run: " + (newest.empty() ? std::string("none") : newest.filename().string()) + "\n";
  if (!newest.empty()) {
    std::string log = read_text(newest / "acvd.log");
    info += strprintf("log size: %zu bytes\n", log.size());
    add("perf.txt", perf_summary(log));
    add("acvd.log", trim_log(log));
  }
  fs::path settings = install / "user" / "settings.ini";
  if (fs::exists(settings, ec)) add("settings.ini", read_text(settings));
  fs::path setup = install / "setup.log";
  if (fs::exists(setup, ec)) {
    std::string s = read_text(setup);
    if (s.size() > 60000) s = "...\n" + s.substr(s.size() - 60000);
    add("setup-log.txt", s);
  }
  for (const char* st : {"state.txt"})
    if (fs::exists(install / st, ec)) add(st, read_text(install / st));
  info += "files in this report:\n" + listing;
  add("report.txt", info);
  write_text(out_zip, zip.finish());
  return red(info) + "  report.txt\n";
}

}  // namespace ac4::prep
