// W1 round 26 diagnostic (ACVD_WAITPROF=1): a host thread samples, every millisecond, what each PPU
// thread (HLE call it is inside + guest return address, or guest code), each SPU thread (channel it
// is blocked on, parked, or running with the pc of its last channel op) and the RSX FIFO thread
// (stage, waiting on a jump-to-self slot) are doing. waitprof_line() returns the share of samples
// per state since the last call, so the perf log shows who waits for whom in a slow frame.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "runtime/log.h"
#include "runtime/lv2/lv2.h"
#include "runtime/ppu_thread.h"
#include "runtime/spu/spu.h"

namespace rt::rsx {
extern std::atomic<u32> g_stage;
extern u32 g_self_spins;
}  // namespace rt::rsx

namespace rt::lv2 {
void spu_for_each_thread(void (*fn)(spu::Thread&, void*), void* user);

namespace {
std::mutex g_mu;
std::map<std::string, std::map<std::string, u64>> g_counts;  // thread -> state -> samples
u64 g_rounds = 0;

void sampler() {
  SetThreadDescription(GetCurrentThread(), L"waitprof");
  std::vector<std::pair<std::string, std::string>> cur;
  for (;;) {
    Sleep(1);
    cur.clear();
    thread_for_each(
        [](PpuThread& t, void* u) {
          if (t.state.load() != 1) return;
          auto& v = *static_cast<std::vector<std::pair<std::string, std::string>>*>(u);
          const char* c = t.in_call.load(std::memory_order_acquire);
          v.push_back({"ppu:" + t.name, c ? ac4::strprintf("%s@%08x", c, t.call_lr) : std::string("guest")});
        },
        &cur);
    spu_for_each_thread(
        [](spu::Thread& t, void* u) {
          if (t.spu_state.load(std::memory_order_relaxed) == 0) return;
          auto& v = *static_cast<std::vector<std::pair<std::string, std::string>>*>(u);
          const int st = t.spu_state.load(std::memory_order_relaxed);
          const u32 ch = t.wait_ch.load(std::memory_order_relaxed);
          std::string s = st == 2 ? "parked" : ch != ~0u ? ac4::strprintf("rdch%u@%05x", ch, t.pc) : ac4::strprintf("run@%05x", t.pc & ~0xffu);
          v.push_back({"spu:" + t.name, s});
        },
        &cur);
    {
      const u32 st = rsx::g_stage.load(std::memory_order_relaxed);
      cur.push_back({"rsx-fifo", st == 13 ? "idle-sleep" : rsx::g_self_spins ? "self-jump" : ac4::strprintf("stage%u", st)});
    }
    {  // joint state: FIFO, how many DL kernels 1-3 wait for an event, DrawThread / main_thread waiting or not
      std::string fifo, draw = "?", mainst = "?";
      int idle = 0;
      for (auto& [th, s] : cur) {
        if (th == "rsx-fifo") fifo = s.rfind("stage", 0) == 0 ? "work" : s;
        else if (th.rfind("spu:DLSpursManagerCellSpursKernel", 0) == 0 && th.back() != '0' && (s.rfind("rdch0", 0) == 0 || s == "parked")) ++idle;
        else if (th == "ppu:DrawThread") draw = s == "guest" ? "run" : "wait";
        else if (th == "ppu:main_thread") mainst = s == "guest" ? "run" : "wait";
      }
      cur.push_back({"joint", ac4::strprintf("fifo=%s,k123idle=%d,draw=%s,main=%s", fifo.c_str(), idle, draw.c_str(), mainst.c_str())});
      if (idle == 3) {  // round 27: what the others do while all DL job kernels wait (the per-frame gap)
        const size_t n = cur.size();
        for (size_t i = 0; i + 1 < n; ++i)
          if (cur[i].first.rfind("spu:DLSpursManagerCellSpursKernel0", 0) == 0 || (cur[i].first.rfind("ppu:", 0) == 0 && cur[i].second == "guest") ||
              cur[i].first == "ppu:DrawThread" || cur[i].first == "ppu:main_thread" || cur[i].first == "ppu:FileMan")
            cur.push_back({"gap|" + cur[i].first, cur[i].second});
      }
    }
    std::lock_guard lk(g_mu);
    ++g_rounds;
    for (auto& [th, s] : cur) ++g_counts[th][s];
  }
}
}  // namespace

std::string waitprof_line() {
  static const bool on = std::getenv("ACVD_WAITPROF") != nullptr;
  if (!on) return {};
  static std::once_flag once;
  std::call_once(once, [] { std::thread(sampler).detach(); });
  std::map<std::string, std::map<std::string, u64>> c;
  u64 n;
  {
    std::lock_guard lk(g_mu);
    c.swap(g_counts);
    n = g_rounds;
    g_rounds = 0;
  }
  if (!n) return {};
  std::string r;
  for (auto& [th, m] : c) {
    std::vector<std::pair<u64, std::string>> v;
    for (auto& [s, k] : m) v.push_back({k, s});
    std::sort(v.rbegin(), v.rend());
    r += "\n    " + th + ":";
    for (size_t i = 0; i < v.size() && i < (th == "joint" ? 16u : 8u); ++i) r += ac4::strprintf(" %s %.0f%%", v[i].second.c_str(), 100.0 * double(v[i].first) / double(n));
  }
  return ac4::strprintf(" %llu samples%s", (unsigned long long)n, r.c_str());
}

}  // namespace rt::lv2
