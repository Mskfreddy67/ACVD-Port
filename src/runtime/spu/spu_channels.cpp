// SPU channels and the MFC (DMA engine), following local\research\spu_facts.md §4-§6.
// DMA executes synchronously when the command is issued, so tag groups complete immediately
// except for DMA lists stopped at a stall-and-notify element. Lock-line reservations are
// value-checked: loss is detected by comparing the reserved line with memory, lazily, whenever
// the event state is examined (as in the reference emulator).
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <tuple>
#include <vector>
#include <x86intrin.h>

#include "ppu/ppu_recomp.h"
#include "runtime/config.h"
#include "runtime/hle.h"
#include "runtime/log.h"
#include "runtime/reservation.h"
#include "runtime/rsx/rsx.h"
#include "runtime/spu/jq_native.h"
#include "runtime/spu/spu.h"
#include "runtime/w1diag.h"

namespace rt::lv2 {
void sleep_us(u64 us);
u64 system_time_us();
}

namespace rt::spu {

bool trace_on(Thread& t, u32 cat) {
  static std::atomic<u32> count{0};
  return t.traced && (cfg().trace_spu_cats & cat) && count.fetch_add(1, std::memory_order_relaxed) < cfg().trace_spu_limit;
}

namespace {

u64 now_tb() { return ppu::timebase(); }
void note_llop(const Thread& t, u32 line, char kind);  // diagnostics (ACVD_SPU_PROF), below
void note_poll_end(const Thread& t, u32 line, u64 dt);

std::string line_hex(const u8* p) {
  std::string s;
  for (int i = 0; i < 128; ++i) s += ac4::strprintf("%02x%s", p[i], (i & 15) == 15 && i != 127 ? " " : "");
  return s;
}
std::string line_diff(const u8* a, const u8* b) {
  std::string s;
  for (int i = 0; i < 128; ++i)
    if (a[i] != b[i]) s += ac4::strprintf(" %02x:%02x>%02x", i, a[i], b[i]);
  return s.empty() ? " (no change)" : s;
}

u32 rd_ls32(const Thread& t, u32 a) { return __builtin_bswap32(*reinterpret_cast<const u32*>(t.ls + (a & (kLsSize - 4)))); }

// Fixed 128-byte line equality without the ucrtbase memcmp call (which also forces a vzeroupper
// before and after every call while the line copies around it use ymm registers).
__attribute__((always_inline)) inline bool eq128(const void* a, const void* b) {
  const __m256i x0 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a)),
                                      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b)));
  const __m256i x1 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(static_cast<const u8*>(a) + 32)),
                                      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(static_cast<const u8*>(b) + 32)));
  const __m256i x2 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(static_cast<const u8*>(a) + 64)),
                                      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(static_cast<const u8*>(b) + 64)));
  const __m256i x3 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(static_cast<const u8*>(a) + 96)),
                                      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(static_cast<const u8*>(b) + 96)));
  const __m256i x = _mm256_or_si256(_mm256_or_si256(x0, x1), _mm256_or_si256(x2, x3));
  return _mm256_testz_si256(x, x) != 0;
}

// Small/medium copy without a ucrtbase memcpy call: DMA transfers and their per-line copies call
// this millions of times a second, mostly with <= 128 bytes. Overlapping head/tail vectors cover
// any size; source and destination never overlap in the DMA paths.
__attribute__((always_inline)) inline bool eq_bytes(const u8* a, const u8* b, u32 n) {
  if (n == 128) return eq128(a, b);
  if (n >= 32) {
    u32 i = 0;
    do {
      const __m256i x = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
                                         _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
      if (!_mm256_testz_si256(x, x)) return false;
      i += 32;
    } while (i + 32 <= n);
    if (i < n) {
      const __m256i x = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + n - 32)),
                                         _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + n - 32)));
      if (!_mm256_testz_si256(x, x)) return false;
    }
    return true;
  }
  if (n >= 16) {
    const __m128i x0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a)),
                                     _mm_loadu_si128(reinterpret_cast<const __m128i*>(b)));
    const __m128i x1 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + n - 16)),
                                     _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + n - 16)));
    return _mm_testz_si128(_mm_or_si128(x0, x1), _mm_or_si128(x0, x1)) != 0;
  }
  for (u32 i = 0; i < n; ++i)
    if (a[i] != b[i]) return false;
  return true;
}

__attribute__((always_inline)) inline void copy_bytes(u8* d, const u8* s, u32 n) {
  if (__builtin_expect(n == 128, 1)) {
    const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
    const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 32));
    const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 64));
    const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 96));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(d), v0);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 32), v1);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 64), v2);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 96), v3);
    return;
  }
  if (n == 124) {  // head-last line write: 124 bytes [1..128) of a 128-byte line
    const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
    const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 32));
    const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 64));
    const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 92));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(d), v0);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 32), v1);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 64), v2);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 92), v3);
    return;
  }
  if (n >= 32) {
    u32 i = 0;
    do {
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + i), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + i)));
      i += 32;
    } while (i + 32 <= n);
    if (i < n)
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + n - 32), _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + n - 32)));
  } else if (n >= 16) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(d), _mm_loadu_si128(reinterpret_cast<const __m128i*>(s)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(d + n - 16), _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + n - 16)));
  } else if (n >= 8) {
    u64 a, b;
    std::memcpy(&a, s, 8);
    std::memcpy(&b, s + n - 8, 8);
    std::memcpy(d, &a, 8);
    std::memcpy(d + n - 8, &b, 8);
  } else if (n >= 4) {
    u32 a, b;
    std::memcpy(&a, s, 4);
    std::memcpy(&b, s + n - 4, 4);
    std::memcpy(d, &a, 4);
    std::memcpy(d + n - 4, &b, 4);
  } else {
    for (u32 i = 0; i < n; ++i) d[i] = s[i];
  }
}

// ---- decrementer (§4.1) ----
u32 dec_read(const Thread& t) { return t.dec_frozen ? t.dec_value : t.dec_value - u32(now_tb() - t.dec_tb); }
void dec_load(Thread& t, u32 v) {
  t.dec_value = v;
  t.dec_tb = now_tb();
  t.dec_frozen = false;
  t.dec_next_tm = t.dec_tb + u64(v) + 1;  // TM when the value passes below zero
}

// ---- events (§5); callers hold t.m ----
void raise_locked(Thread& t, u32 ev) {
  if ((ev & EV_LR) && res::g_writer_diag_fast) ++t.res_lost_count;
  // Atomic event state: signal writes (write_snr under t.m) and the SPU thread's own fast
  // event-mask/ack writes no longer serialize on t.m.
  __atomic_fetch_or(&t.event_stat, ev, __ATOMIC_RELAXED);
  if (ev & __atomic_load_n(&t.event_mask, __ATOMIC_RELAXED)) __atomic_store_n(&t.event_count, 1, __ATOMIC_RELAXED);
}

// Collects events that are detected lazily: decrementer wrap (TM) and reservation loss (LR).
void poll_locked(Thread& t) {
  if (!t.dec_frozen) {
    u64 now = now_tb();
    if (now >= t.dec_next_tm) {
      raise_locked(t, EV_TM);
      t.dec_next_tm += (((now - t.dec_next_tm) >> 32) + 1) << 32;
    }
  }
  if (t.res_valid && !eq128(ppu::mem() + t.res_addr, t.res_data)) {
    t.res_valid = false;
    raise_locked(t, EV_LR);
  }
}

// A successful conditional store is progress: no line counts as polled (GETLLAR in mfc_atomic).
void llar_progress(Thread& t) {
  for (auto& s : t.llar_seen) s.polls = 0;
}

// ---- DMA ----
// Resolves an effective address for SPU DMA to a host pointer (nullptr if unsupported). The
// group-relative SPU thread window (0xF0000000+) targets sibling local stores.
u8* resolve_ea(Thread& t, u32 ea, u32 size, Thread** target_thread, u32* target_off) {
  if (ea >= kThreadBase) {
    u32 idx = (ea - kThreadBase) / kThreadOffset, off = (ea - kThreadBase) % kThreadOffset;
    if (!t.group || idx >= t.group->threads.size() || !t.group->threads[idx]) return nullptr;
    Thread* o = t.group->threads[idx].get();
    if (target_thread) *target_thread = o;
    if (target_off) *target_off = off;
    if (off + size <= kLsSize) return o->ls + off;
    return nullptr;  // problem-state registers are handled by the caller
  }
  return ppu::mem() + ea;
}

void dma(Thread& t, bool get, u32 lsa, u32 ea, u32 size) {
  if (!size) return;
  if (size > 0x4000) {
    LOG_E("spu", "SPU %s: DMA %s of 0x%x bytes exceeds 16 KiB (EA 0x%08x); not performed", t.name.c_str(), get ? "get" : "put",
          size, ea);
    return;
  }
  lsa &= kLsSize - 1;
  Thread* other = nullptr;
  u32 off = 0;
  u8* mem = resolve_ea(t, ea, size, &other, &off);
  if (!mem) {
    if (other && !get && size == 4 && (off == kSnr1Offset || off == kSnr2Offset)) {
      write_snr(*other, off == kSnr1Offset ? 0 : 1, rd_ls32(t, lsa));
      return;
    }
    LOG_E("spu", "SPU %s: DMA %s to unsupported EA 0x%08x size 0x%x", t.name.c_str(), get ? "get" : "put", ea, size);
    return;
  }
  u32 first = std::min(size, kLsSize - lsa);  // local store wraps at 256 KiB
  if (get) {
    note_own_ls_write(t, lsa, mem, size);
    copy_bytes(t.ls + lsa, mem, first);
    if (first < size) copy_bytes(t.ls, mem + first, size - first);
    if (!other && rsx::spu_notes_on()) rsx::note_spu_get(t.name.c_str(), t.pc, ea, size, mem);  // W1 diag (round 11)
  } else if (other) {
    note_ls_write(*other, off, size);  // PUT into a sibling SPU's local store
    copy_bytes(mem, t.ls + lsa, first);
    if (first < size) copy_bytes(mem + first, t.ls, size - first);
  } else {
    // Guest memory: the 128-byte lines in descending address order, each line's first word stored
    // last. The RSX FIFO polls the head of a reserved command-buffer slot (a jump to itself) that an
    // SPU job then fills; with a plain memcpy it can see the new head before the rest of the slot
    // and run old contents (seen: a "call" into index data). Descending lines + head last means a
    // reader that sees the transfer's first word also sees every later byte of it, wherever the
    // guard sits in its first line and however many lines the slot spans. Each line is written
    // under its reservation lock, so a GETLLAR snapshot or a PUTLLC never sees or interleaves with a
    // half-written line (a 128-byte line transfer is atomic to reservations on hardware).
    const bool wdiag = res::g_writer_diag_fast;
    u32 end = size;
    while (end) {
      const u32 lo = (ea + end - 1) & 127;  // offset of the last byte in its line
      const u32 at = end > lo ? end - 1 - lo : 0, n = end - at;
      {
        res::LineLock lk(ea + at);
        if (wdiag) res::note_writer(ea + at, 'D', t.id);
        const u32 l = (lsa + at) & (kLsSize - 1);
        if (n >= 4 && !((ea + at) & 3) && !((lsa + at) & 3)) {
          const u32 n4 = n - 4, l2 = (l + 4) & (kLsSize - 1), k = std::min(n4, kLsSize - l2);
          copy_bytes(mem + at + 4, t.ls + l2, k);
          if (k < n4) copy_bytes(mem + at + 4 + k, t.ls, n4 - k);
          u32 head;
          std::memcpy(&head, t.ls + l, 4);  // word aligned: no LS wrap inside it
          __atomic_store_n(reinterpret_cast<u32*>(mem + at), head, __ATOMIC_RELEASE);
        } else {
          const u32 k = std::min(n, kLsSize - l);
          copy_bytes(mem + at, t.ls + l, k);
          if (k < n) copy_bytes(mem + at + k, t.ls, n - k);
        }
      }
      end = at;
    }
    res::notify_range(ea, size);
    if (rsx::spu_notes_on()) rsx::note_spu_put(t.name.c_str(), t.pc, ea, size, mem);  // W1 diag (round 11)
  }
}

// Runs (or resumes) the list command of `tag` until it ends or stops at a stall-and-notify
// element (§6.3).
void run_list(Thread& t, u32 tag) {
  Thread::ListCmd& c = t.stalled[tag];
  while (c.remaining) {
    u32 w0 = rd_ls32(t, c.list), eal = rd_ls32(t, c.list + 4);
    c.list = (c.list + 8) & 0x3FFF8;
    --c.remaining;
    u32 size = w0 & 0x7FFF;
    dma(t, c.get, c.lsa | (eal & 0xF), eal, size);
    if (t.traced && trace_on(t, 1)) {
      std::string data;
      const u8* p = t.ls + ((c.lsa | (eal & 0xF)) & (kLsSize - 1));
      for (u32 i = 0; i < std::min<u32>(size, 32); ++i) data += ac4::strprintf("%02x", p[i]);
      LOG_I("spu-trace", "%s   list %s elem ea %08x size 0x%x lsa %05x%s: %s", t.name.c_str(), c.get ? "get" : "put", eal, size,
            c.lsa | (eal & 0xF), (w0 & 0x80000000u) ? " [stall]" : "", data.c_str());
    }
    c.lsa = (c.lsa + ((size + 15) & ~15u)) & 0x3FFF0;
    if ((w0 & 0x80000000u) && c.remaining) {
      c.active = true;
      t.stalled_mask |= 1u << tag;
      std::lock_guard lk(t.m);
      bool was_empty = t.stall_stat == 0;
      t.stall_stat |= 1u << tag;
      if (was_empty) raise_locked(t, EV_SN);
      return;
    }
  }
  c.active = false;
  t.stalled_mask &= ~(1u << tag);
}

void start_list(Thread& t, bool get) {
  u32 tag = t.mfc_tag;
  Thread::ListCmd& c = t.stalled[tag];
  if (c.active) LOG_E("spu", "SPU %s: list command on tag %u while a stalled list is pending", t.name.c_str(), tag);
  if (t.mfc_size > 0x4000 || (t.mfc_size & 7))
    LOG_E("spu", "SPU %s: DMA list size 0x%x is invalid", t.name.c_str(), t.mfc_size);
  c.get = get;
  c.lsa = t.mfc_lsa & 0x3FFF0;
  c.list = t.mfc_eal & 0x3FFF8;
  c.remaining = std::min<u32>(t.mfc_size, 0x4000) / 8;
  run_list(t, tag);
}

thread_local u64 g_k0_sleep_ticks = 0;  // T004 diag

void mfc_atomic(Thread& t, u32 cmd) {
  u32 line = t.mfc_eal & ~127u, lsb = t.mfc_lsa & 0x3FF80;
  u8* mem = resolve_ea(t, line, 128, nullptr, nullptr);
  if (!mem) {
    LOG_E("spu", "SPU %s: atomic command 0x%x on unsupported EA 0x%08x", t.name.c_str(), cmd, t.mfc_eal);
    return;
  }
  switch (cmd) {
    case MFC_GETLLAR: {
      if (__builtin_expect(res::g_writer_diag_fast, 0)) {
        if ((++t.getllar_count & 63) == 0) note_llop(t, line, 'G');
      }
      // Polling (round 20). The DL job idles in loops of GETLLARs: its put line 0x021be700 (rdch
      // EventStat with LR left pending, which never blocks, GETLLAR, compare) and a try-lock of a held
      // lock line between SPURS task polls (whose line changes all the time), ~4 M GETLLAR/s on a whole
      // host core. Per line (the last 4 reserved): after kLlarSpin GETLLARs that found it as this
      // thread last reserved it, with no successful conditional store by the thread in between, each
      // further one sleeps first while the line stays unchanged: 20 us, 100 us after ~50 ms. Plain PPU
      // stores raise no notification, so it is a bounded sleep, as RPCS3's GETLLAR polling detection.
      constexpr u32 kLlarSpin = 64;
      Thread::LlarSeen* seen = nullptr;
      for (auto& s : t.llar_seen)
        if (s.line == line) seen = &s;
      if (seen && seen->polls >= kLlarSpin && eq128(mem, seen->data)) {
        ++t.llar_sleeps;
        const u64 sl0 = __builtin_expect(res::g_writer_diag_fast, 0) ? __rdtsc() : 0;
        lv2::sleep_us(seen->polls < kLlarSpin + 2048 ? 20 : 100);
        if (__builtin_expect(res::g_writer_diag_fast, 0)) g_k0_sleep_ticks += __rdtsc() - sl0;
      }
      alignas(64) u8 snap[128];
      {
        res::LineLock lk(line);
        std::memcpy(snap, mem, 128);
      }
      thread_local u64 poll_t0[4];  // diagnostics (ACVD_SPU_PROF): when each slot's line started to poll
      const bool seen_hit = seen != nullptr;
      const bool same_seen = seen_hit && eq128(snap, seen->data);
      if (same_seen) {
        // (from the kLlarSpin-th unchanged read: a clock read per GETLLAR cost the DL manager ~6 %)
        if (++seen->polls == kLlarSpin && res::g_writer_diag_fast) poll_t0[seen - t.llar_seen] = lv2::system_time_us();
      } else {
        if (seen && seen->polls >= kLlarSpin && res::g_writer_diag_fast) note_poll_end(t, line, lv2::system_time_us() - poll_t0[seen - t.llar_seen]);
        if (!seen) seen = &t.llar_seen[t.llar_seen_pos++ & 3];
        seen->line = line;
        seen->polls = 0;
        std::memcpy(seen->data, snap, 128);
      }
      if (rsx::spu_notes_on()) rsx::note_spu_get(t.name.c_str(), t.pc, line, 128, snap);  // W1 diag (round 11)
      if (line == 0x021be700u && w1_diag()) {  // W1 diag (round 12): the DL job's poll line
        static u8 last[128];
        static std::mutex mu;
        std::lock_guard dl(mu);
        if (std::memcmp(last + 16, snap + 16, 112) != 0) {
          std::memcpy(last, snap, 128);
          LOG_I("dlpoll", "%s pc %05x GETLLAR 021be700 changed: %s", t.name.c_str(), t.pc, line_hex(snap).c_str());
        }
      }
      // A reservation that was lost before being replaced still raises LR (§5, rule 3). The reservation
      // fields are this thread's own; t.m is needed only for the event state. When the reservation is
      // on this same line, res_data equals the old llar_seen snapshot (both are written by every
      // GETLLAR and the reservation is cleared by every conditional/queued store), so the unchanged
      // test above already answers the reservation-loss check.
      const bool lost = t.res_valid &&
                        (t.res_addr == line && seen_hit
                             ? !same_seen
                             : !eq128(t.res_addr == line ? snap : ppu::mem() + t.res_addr, t.res_data));
      if (lost) {
        std::lock_guard lk(t.m);
        raise_locked(t, EV_LR);
      }
      std::memcpy(t.res_data, snap, 128);
      t.res_addr = line;
      t.res_valid = true;
      note_own_ls_write(t, lsb, snap, 128);
      std::memcpy(t.ls + lsb, snap, 128);
      if (res::watched(line)) res::watch_record('G', t.id, line, true, nullptr, nullptr);
      t.atomic_stat = ATOMIC_GETLLAR_SUCCESS;
      t.atomic_valid = true;
      if (trace_on(t, 1)) LOG_I("spu-trace", "%s pc %05x GETLLAR ea %08x: %s", t.name.c_str(), t.pc, line, line_hex(snap).c_str());
      return;
    }
    case MFC_PUTLLC: {
      if (__builtin_expect(res::g_writer_diag_fast, 0)) ++t.putllc_count;
      bool ok = false;
      if (res::g_writer_diag_fast && line == 0x36f1a080u && t.putllc_count > 2000000) {
        static std::atomic<u32> k0n{0};
        if (t.name.find("Kernel0") != std::string::npos && k0n.fetch_add(1) < 60)
          LOG_I("k0diag", "%s pc %05x PUTLLC %08x:%s", t.name.c_str(), t.pc, line, line_diff(t.res_valid && t.res_addr == line ? t.res_data : mem, t.ls + lsb).c_str());
      }
      if (trace_on(t, 1))
        LOG_I("spu-trace", "%s pc %05x PUTLLC ea %08x:%s", t.name.c_str(), t.pc, line,
              line_diff(t.res_valid && t.res_addr == line ? t.res_data : mem, t.ls + lsb).c_str());
      {
        if (t.res_valid && t.res_addr == line) {
          res::LineLock ll(line);
          alignas(8) u8 before[128];
          bool watch = res::watched(line);
          if (watch) std::memcpy(before, mem, 128);
          struct Rec {
            bool on;
            u32 id, line;
            const u8* before;
            u8* mem;
            bool* ok;
            ~Rec() {
              if (on) res::watch_record('P', id, line, *ok, before, mem);
            }
          } rec{watch, t.id, line, before, mem, &ok};
          if (eq128(mem, t.res_data)) {
            // Only the doublewords the SPU changed are written, each by compare-exchange against
            // the reserved value. PPU stores take no line lock: one to another doubleword of the
            // line must not be overwritten with the stale reserved data, and one to a changed
            // doubleword fails the conditional store (as the lost reservation would on hardware).
            const u64* want = reinterpret_cast<const u64*>(t.ls + lsb);
            const u64* old = reinterpret_cast<const u64*>(t.res_data);
            u64* m = reinterpret_cast<u64*>(mem);
            ok = true;
            int k = 0;
            for (; k < 16; ++k) {
              if (want[k] == old[k]) continue;
              u64 expect = old[k];
              if (!__atomic_compare_exchange_n(&m[k], &expect, want[k], false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                ok = false;
                break;
              }
            }
            if (!ok)  // undo the doublewords already written
              for (int j = 0; j < k; ++j)
                if (want[j] != old[j]) {
                  u64 expect = want[j];
                  __atomic_compare_exchange_n(&m[j], &expect, old[j], false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                }
          }
        }
        if (!ok && t.res_valid && t.res_addr == line) {
          std::lock_guard lk(t.m);
          if (!(__atomic_load_n(&t.event_stat, __ATOMIC_RELAXED) & EV_LR)) raise_locked(t, EV_LR);
        }
        t.res_valid = false;
      }
      if (!ok) {
        if (__builtin_expect(res::g_writer_diag_fast, 0)) {
          ++t.putllc_fail_count;
          note_llop(t, line, 'F');
        }
      }
      if (ok && res::g_writer_diag_fast) res::note_writer(line, 'S', t.id);
      if (ok) res::notify_after_rmw(line);
      if (ok) llar_progress(t);
      if (ok && rsx::spu_notes_on()) rsx::note_spu_put(t.name.c_str(), t.pc, line, 128, mem);  // W1 diag (round 11)

      if (!ok && trace_on(t, 1)) LOG_I("spu-trace", "%s   PUTLLC failed", t.name.c_str());
      t.atomic_stat = ok ? ATOMIC_PUTLLC_SUCCESS : ATOMIC_PUTLLC_FAILURE;
      t.atomic_valid = true;
      return;
    }
    case MFC_PUTLLUC:
    case MFC_PUTQLLUC: {
      if (trace_on(t, 1)) LOG_I("spu-trace", "%s pc %05x PUTLLUC ea %08x:%s", t.name.c_str(), t.pc, line, line_diff(mem, t.ls + lsb).c_str());
      {
        res::LineLock lk(line);
        if (res::watched(line)) {
          alignas(8) u8 before[128];
          std::memcpy(before, mem, 128);
          std::memcpy(mem, t.ls + lsb, 128);
          res::watch_record('U', t.id, line, true, before, mem);
        } else {
          std::memcpy(mem, t.ls + lsb, 128);
        }
        if (res::g_writer_diag_fast) res::note_writer(line, 'U', t.id);
      }
      res::notify(line);
      llar_progress(t);
      if (rsx::spu_notes_on()) rsx::note_spu_put(t.name.c_str(), t.pc, line, 128, mem);  // W1 diag (round 11)
      if (cmd == MFC_PUTLLUC) {  // the queued form writes no atomic status
        t.atomic_stat = ATOMIC_PUTLLUC_SUCCESS;
        t.atomic_valid = true;
      }
      return;
    }
  }
}

void mfc_command_impl(Thread& t, u32 cmd) {
  u32 lsa = t.mfc_lsa & (kLsSize - 1), ea = t.mfc_eal, size = t.mfc_size;
  if (__builtin_expect(res::g_writer_diag_fast, 0)) {
    t.mfc_ring[t.mfc_ring_pos++ & 15] = {cmd, lsa, ea, size};
    ++t.mfc_count;
  }
  u32 op = cmd & 0xff;
  if (op != MFC_GETLLAR && op != MFC_PUTLLC && op != MFC_PUTLLUC && op != MFC_PUTQLLUC && trace_on(t, 1))
    LOG_I("spu-trace", "%s pc %05x MFC 0x%02x lsa %05x ea %08x size 0x%x tag %u", t.name.c_str(), t.pc, cmd, lsa, ea, size, t.mfc_tag);
  switch (cmd & 0xff) {
    case MFC_GET:
    case MFC_GETB:
    case MFC_GETF:
      dma(t, true, lsa, ea, size);
      return;
    case MFC_PUT:
    case MFC_PUTB:
    case MFC_PUTF:
    case MFC_PUTR:
    case MFC_PUTRB:
    case MFC_PUTRF:
      dma(t, false, lsa, ea, size);
      return;
    case MFC_SDCRZ: {
      u8* mem = size ? resolve_ea(t, ea, size, nullptr, nullptr) : nullptr;
      if (mem) std::memset(mem, 0, size);
      return;
    }
    case MFC_SDCRT:
    case MFC_SDCRTST:
      return;  // cache hints
    case MFC_GETL:
    case MFC_GETLB:
    case MFC_GETLF:
      start_list(t, true);
      return;
    case MFC_PUTL:
    case MFC_PUTLB:
    case MFC_PUTLF:
    case MFC_PUTRL:
    case MFC_PUTRLB:
    case MFC_PUTRLF:
      start_list(t, false);
      return;
    case MFC_GETLLAR:
    case MFC_PUTLLC:
    case MFC_PUTLLUC:
    case MFC_PUTQLLUC:
      if (__builtin_expect(res::g_writer_diag_fast, 0) && t.name.find("DLSpursManagerCellSpursKernel0") != std::string::npos) {
        // T004 diag: per ~1 s window of K0: time in GETLLAR (without its poll sleeps), PUTLLC and sleeping.
        static thread_local u64 w0 = __rdtsc(), gt = 0, pt = 0, n[4] = {0, 0, 0, 0}, calls = 0;
        const u64 a = __rdtsc();
        const u64 s0 = g_k0_sleep_ticks;
        const u64 failed_before = t.putllc_fail_count;
        mfc_atomic(t, cmd & 0xff);
        const u64 d = __rdtsc() - a - (g_k0_sleep_ticks - s0);
        if ((cmd & 0xff) == MFC_GETLLAR) gt += d, ++n[0];
        else if ((cmd & 0xff) == MFC_PUTLLC) pt += d, ++n[1], n[2] += t.putllc_fail_count != failed_before;
        else ++n[3];
        if ((++calls & 255) == 0) {
          const u64 now = __rdtsc();
          if (now - w0 > 4000000000ull) {
            const double w = double(now - w0);
            LOG_I("k0diag", "window: GETLLAR %llu (%.0f ticks, %.1f%% of time) PUTLLC %llu (%llu failed, %.0f ticks, %.1f%%) other %llu, asleep %.1f%%",
                  (unsigned long long)n[0], n[0] ? double(gt) / n[0] : 0.0, 100.0 * gt / w, (unsigned long long)n[1], (unsigned long long)n[2],
                  n[1] ? double(pt) / n[1] : 0.0, 100.0 * pt / w, (unsigned long long)n[3], 100.0 * g_k0_sleep_ticks / w);
            w0 = now, gt = pt = 0, n[0] = n[1] = n[2] = n[3] = 0;
            g_k0_sleep_ticks = 0;
          }
        }
        return;
      }
      mfc_atomic(t, cmd & 0xff);
      return;
    case MFC_SNDSIG:
    case MFC_SNDSIGB:
    case MFC_SNDSIGF:
      if (size != 4) LOG_E("spu", "SPU %s: SNDSIG with size %u", t.name.c_str(), size);
      dma(t, false, lsa, ea, 4);
      return;
    case MFC_BARRIER:
    case MFC_EIEIO:
    case MFC_SYNC:
      std::atomic_thread_fence(std::memory_order_seq_cst);
      return;
    default:
      LOG_E("spu", "SPU %s: unsupported MFC command 0x%x at pc 0x%05x", t.name.c_str(), cmd, t.pc);
      return;
  }
}

// Waits for an event with the line-write sequence, bounded by the decrementer deadline and a
// polling interval for reservation loss caused by plain PPU stores.
void wait_event(Thread& t, u32 seq, u32 spins) {
  // With the native Edge JobQueue runner on, the game's SPURS job worker kernels (Kernel1..5) never
  // receive a job: PushJob2 is taken by jq::push_hook before the queue. Their idle event-wait loop
  // otherwise spins/yields forever (~0.25 core each, 1.2 cores total); sleep on the sequence until
  // a line write or the 1 ms timeout instead. If push_hook ever declines a job it falls back to
  // the lifted PushJob2, whose line notification still wakes these threads.
  if (jq::native_active()) {
    thread_local const Thread* idle_t = nullptr;
    thread_local bool idle_k = false;
    if (idle_t != &t) {
      idle_t = &t;
      const std::string& n = t.name;
      const size_t p = n.find("DLSpursManagerCellSpursKernel");
      idle_k = p != std::string::npos && p + 28 < n.size() && n.back() != '0';
    }
    if (idle_k) {
      // Sleep on the global reservation sequence (woken promptly by line writes / signals), with a
      // 1 ms fallback poll for plain PPU stores and the decrementer deadline honoured.
      u64 timeout_us = 1000;
      {
        std::lock_guard lk(t.m);
        if ((__atomic_load_n(&t.event_mask, __ATOMIC_RELAXED) & EV_TM) && !t.dec_frozen) {
          u64 now = now_tb();
          u64 left = t.dec_next_tm > now ? (t.dec_next_tm - now) * 1000000ull / 79800000ull : 0;
          timeout_us = std::min(timeout_us, left);
        }
      }
      res::wait(seq, timeout_us);
      return;
    }
  }
  // Spin, then yield, then sleep until a line write (or 1 ms). With few logical processors (a
  // two-core laptop) every spinning or yielding SPU takes processor time from the threads it waits
  // for (the opening movie ran at a quarter of its speed on two processors, run 20261024-165647):
  // short phases there; the long ones on larger CPUs, where they cost nothing that is needed.
  u32 cpus = res::host_processors();
  u32 pause_end = cpus <= 4 ? 8 : cpus <= 8 ? 16 : 64, yield_end = cpus <= 4 ? 16 : cpus <= 8 ? 64 : 512;
  if (spins < pause_end) {
    _mm_pause();
    return;
  }
  // On large CPUs keep spinning for ~20 us before yielding (round 26): the DL job kernels wait ~300
  // times a frame for ~25 us each, and under Wine every SwitchToThread is a wineserver call (~10 % of
  // a core in wineserver in the AC Test spawn view) that also delays noticing the event.
  thread_local u64 spin_from = 0;
  if (spins == pause_end) spin_from = __rdtsc();
  if (cpus > 8 && __rdtsc() - spin_from < 100000) {
    // Spin on the sequence, not on the line (round 27): re-polling the reserved line every few pauses
    // kept its cache line shared among the waiting kernels while the working ones PUTLLC it. Plain
    // PPU stores do not bump the sequence: re-poll at least every ~2 us.
    const u64 until = __rdtsc() + 8000;
    while (res::sequence() == seq && __rdtsc() < until) _mm_pause();
    return;
  }
  u64 timeout_us = spins < yield_end ? 20 : 1000;
  {
    std::lock_guard lk(t.m);
    if ((__atomic_load_n(&t.event_mask, __ATOMIC_RELAXED) & EV_TM) && !t.dec_frozen) {
      u64 now = now_tb();
      u64 left = t.dec_next_tm > now ? (t.dec_next_tm - now) * 1000000ull / 79800000ull : 0;
      timeout_us = std::min(timeout_us, left);
    }
  }
  res::wait(seq, timeout_us);
}

// Diagnostics (ACVD_SPU_PROF): an event wait that started at t0 (system_time_us) has ended.
void note_event_wait(Thread& t, u64 t0) {
  const u64 dt = lv2::system_time_us() - t0;
  ++t.ev_waits;
  t.ev_wait_us += dt;
  if (dt >= 1000) {
    ++t.ev_wait_long;
    t.ev_wait_long_us += dt;
  }
}

// Diagnostics (ACVD_SPU_PROF, round 27): SPU_RdEventStat waits by thread, reserved line and the writer
// that changed the line during the wait ("-" = no recorded writer: a plain PPU store, or not an LR wake).
struct EvKey {
  const Thread* t;
  u32 line, writer, ev;
  bool operator<(const EvKey& o) const {
    return std::tie(t, line, writer, ev) < std::tie(o.t, o.line, o.writer, o.ev);
  }
};
struct EvVal {
  u64 n = 0, us = 0, nlong = 0, uslong = 0;
};
std::mutex g_ev_mu;
std::map<EvKey, EvVal> g_ev;
// Every 64th GETLLAR and every failed PUTLLC by (thread, line, kind 'G'/'F').
std::map<std::tuple<const Thread*, u32, char>, u64> g_llops;
void note_llop(const Thread& t, u32 line, char kind) {
  if (!res::g_writer_diag_fast) return;
  std::lock_guard lk(g_ev_mu);
  ++g_llops[{&t, line, kind}];
}
// A GETLLAR polling loop (>= kLlarSpin unchanged reads) on `line` saw it change after dt us: kept with
// the event waits (ev 0xfff marks a poll), long ones also logged with the time.
void note_poll_end(const Thread& t, u32 line, u64 dt) {
  const u32 w = res::g_line_writer[(line >> 7) & (res::kStripes - 1)].load(std::memory_order_relaxed);
  if (dt >= 300) {
    static std::atomic<u32> logged{0};
    static const double at = std::getenv("ACVD_EVLOG_AT") ? std::atof(std::getenv("ACVD_EVLOG_AT")) : 1e30;
    if (log_time() >= at && logged.fetch_add(1, std::memory_order_relaxed) < 3000)
      LOG_I("evwait", "%s polled line %08x for %.2f ms, last writer %c:%x", t.name.c_str(), line, double(dt) / 1000.0, w ? char(w >> 24) : '-',
            w & 0xffffff);
  }
  std::lock_guard lk(g_ev_mu);
  EvVal& v = g_ev[{&t, line, w, 0xfff}];
  ++v.n;
  v.us += dt;
  if (dt >= 1000) {
    ++v.nlong;
    v.uslong += dt;
  }
}

struct EvWaitStart {
  u32 line = ~0u, writer = 0;
};
EvWaitStart ev_start(const Thread& t) {
  EvWaitStart s;
  if (!res::g_writer_diag_fast) return s;
  if (t.res_valid) {
    s.line = t.res_addr;
    s.writer = res::g_line_writer[(t.res_addr >> 7) & (res::kStripes - 1)].load(std::memory_order_relaxed);
  }
  return s;
}
void ev_end(const Thread& t, const EvWaitStart& s, u64 dt, u32 ev) {
  if (!res::g_writer_diag_fast) return;
  u32 w = 0;
  if (s.line != ~0u) {
    const u32 now = res::g_line_writer[(s.line >> 7) & (res::kStripes - 1)].load(std::memory_order_relaxed);
    if (now != s.writer) w = now;
  }
  if (dt >= 1000) {  // timeline of the long waits (first 3000)
    static std::atomic<u32> logged{0};
    static const double at = std::getenv("ACVD_EVLOG_AT") ? std::atof(std::getenv("ACVD_EVLOG_AT")) : 1e30;
    if (log_time() >= at && logged.fetch_add(1, std::memory_order_relaxed) < 3000)
      LOG_I("evwait", "%s waited %.2f ms on line %08x, ended by %c:%x", t.name.c_str(), double(dt) / 1000.0, s.line, w ? char(w >> 24) : '-',
            w & 0xffffff);
  }
  std::lock_guard lk(g_ev_mu);
  EvVal& v = g_ev[{&t, s.line, w, ev}];
  ++v.n;
  v.us += dt;
  if (dt >= 1000) {
    ++v.nlong;
    v.uslong += dt;
  }
}

}  // namespace

// Fast path for a 16-byte-aligned guest-memory GET (the K0 ring simple-command loop). The
// caller guarantees size <= 16384, lsa+size <= kLsSize (no wrap), eal < kThreadBase and
// 16-byte alignment of lsa/eal/size; the generic dma() keeps handling everything else.
void dma_get_fast(Thread& t, u32 lsa, u32 eal, u32 size) {
  const u8* mem = ppu::mem() + eal;
  note_own_ls_write(t, lsa, mem, size);
  copy_bytes(t.ls + lsa, mem, size);
  if (__builtin_expect(rsx::spu_notes_on(), 0)) rsx::note_spu_get(t.name.c_str(), t.pc, eal, size, mem);
}

void note_own_ls_write_slow(Thread& t, u32 lsa, const u8* src, u32 size) {
  lsa &= kLsSize - 1;
  const u32 end = lsa + size;
  for (u32 l = lsa >> 7; l <= (end - 1) >> 7; ++l) {
    const u32 li = l & ((kLsSize >> 7) - 1);
    if (!((t.code_lines[li >> 6] >> (li & 63)) & 1)) continue;
    const u32 a = std::max(lsa, l << 7), b = std::min(end, (l + 1) << 7);
    if (end > kLsSize || !eq_bytes(t.ls + (a & (kLsSize - 1)), src + (a - lsa), b - a))
      invalidate_code_line(t, li, end > kLsSize ? li << 7 : a, end > kLsSize ? (li + 1) << 7 : b);
  }
}

// External entry point for recompiled code's inline MFC_Cmd path. Common DMA/atomic commands are
// dispatched here without mfc_command_impl's diagnostic frame and switch table; everything else
// (and the traced/diagnostic paths) runs through the full implementation unchanged.
void mfc_command(Thread& t, u32 cmd) {
  const u32 op = cmd & 0xff;
  if (__builtin_expect(!t.traced && !res::g_writer_diag_fast, 1)) {
    if (op == MFC_GETLLAR || op == MFC_PUTLLC || op == MFC_PUTLLUC || op == MFC_PUTQLLUC) {
      mfc_atomic(t, op);
      return;
    }
    if ((op >= MFC_GET && op <= MFC_GETF) || (op >= MFC_PUT && op <= MFC_PUTF) || (op >= MFC_PUTR && op <= MFC_PUTRF)) {
      dma(t, op >= MFC_GET, t.mfc_lsa, t.mfc_eal, t.mfc_size);
      return;
    }
  }
  mfc_command_impl(t, cmd);
}

// The event-wait table since the last call (ACVD_SPU_PROF perf block), largest wait time first.
std::string evwait_report(double secs) {
  std::map<EvKey, EvVal> m;
  std::map<std::tuple<const Thread*, u32, char>, u64> ll;
  {
    std::lock_guard lk(g_ev_mu);
    m.swap(g_ev);
    ll.swap(g_llops);
  }
  std::vector<std::pair<u64, std::string>> llrows;
  for (auto& [k, n] : ll) {
    const u64 cnt = std::get<2>(k) == 'G' ? n * 64 : n;
    llrows.push_back({cnt, ac4::strprintf("%s %s line %08x: %.0f/s", std::get<0>(k)->name.c_str(),
                                          std::get<2>(k) == 'G' ? "GETLLAR" : "PUTLLC failed", std::get<1>(k), double(cnt) / secs)});
  }
  std::sort(llrows.rbegin(), llrows.rend());
  std::vector<std::pair<u64, std::string>> rows;
  for (auto& [k, v] : m) {
    std::string w = k.writer ? ac4::strprintf("%c:%x", char(k.writer >> 24), k.writer & 0xffffff) : std::string("-");
    rows.push_back({v.us, ac4::strprintf("%s line %08x by %s ev %03x: %.0f/s %.1f ms/s (>=1ms %.0f/s %.1f ms/s)", k.t->name.c_str(), k.line,
                                         w.c_str(), k.ev, double(v.n) / secs, double(v.us) / secs / 1000.0, double(v.nlong) / secs,
                                         double(v.uslong) / secs / 1000.0)});
  }
  std::sort(rows.rbegin(), rows.rend());
  std::string r;
  for (size_t i = 0; i < rows.size() && i < 24; ++i) r += "\n    " + rows[i].second;
  r += "\n  lock-line ops by line:";
  for (size_t i = 0; i < llrows.size() && i < 24; ++i) r += "\n    " + llrows[i].second;
  return r;
}

void prepare_start(Thread& t) {
  // Deploy the segments (§9.5 step 1): the LS is not cleared, so data outside them survives.
  for (const Segment& s : t.segs) {
    u32 ls = s.ls & (kLsSize - 1);
    if (s.type == 1) {  // COPY
      std::memcpy(t.ls + ls, ppu::mem() + s.addr, std::min(s.size, kLsSize - ls));
    } else if (s.type == 2) {  // FILL with a 32-bit value
      u32 v = __builtin_bswap32(s.addr);
      for (u32 o = 0; o + 4 <= s.size && ls + o + 4 <= kLsSize; o += 4) std::memcpy(t.ls + ls + o, &v, 4);
    }
  }
  ++t.code_gen;  // the LS contents changed: no cached chunk stays valid
  // Reset (step 2).
  for (auto& r : t.gpr) r = ppu::v128{};
  {
    std::lock_guard lk(t.m);
    t.out_mbox_full = t.out_intr_full = false;
    t.event_stat = t.event_mask = t.event_count = 0;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    t.res_valid = false;
  }
  for (auto& s : t.llar_seen) s.line = ~0u;
  llar_progress(t);
  t.tag_mask = t.tag_stat = t.tag_update = 0;
  t.tag_stat_valid = false;
  t.atomic_valid = false;
  t.atomic_stat = 0;
  t.stall_stat = 0;
  for (auto& c : t.stalled) c = {};
  t.stalled_mask = 0;
  t.mfc_lsa = t.mfc_eah = t.mfc_eal = t.mfc_size = t.mfc_tag = 0;
  t.srr0 = 0;
  t.int_enabled = false;
  if (t.option & 2) {  // SYS_SPU_THREAD_OPTION_DEC_SYNC_TB_ENABLE: the decrementer tracks ~timebase
    dec_load(t, ~u32(now_tb()));
  } else {
    dec_load(t, 0);
  }
  // r1 = {0x3FFF0, 0, 0, 0} (step 3); r3-r6 = arguments in doubleword 0 (step 4).
  t.gpr[1].u32x[3] = 0x3FFF0;
  for (int k = 0; k < 4; ++k) t.gpr[3 + k].u64x[1] = t.args[k];
  t.pc = t.entry & 0x3FFFC;  // interrupts disabled (step 5)
  t.thread_exited = false;
  t.exit_status = 0;
}

extern thread_local u32 g_ie_pc;
u32 check_interrupt(Thread& t, u32 next) {
  if (!t.int_enabled) return next;
  if (jq::worker_active()) return next;  // native job workers take no events; keep SPU_CHAIN off
  std::lock_guard lk(t.m);
  poll_locked(t);
  if (!__atomic_load_n(&t.event_count, __ATOMIC_RELAXED)) return next;
  t.int_enabled = false;
  t.srr0 = next & 0x3FFFC;
  {  // W1 diag (round 13)
    static std::atomic<int> vec_logged{0};
    if (vec_logged.fetch_add(1) < 30)
      LOG_I("spu-int", "%s interrupt vector 0 from pc %05x (enabled at pc %05x) events %u mask %05x stat %05x ls0 %08x", t.name.c_str(), next,
            g_ie_pc, __atomic_load_n(&t.event_count, __ATOMIC_RELAXED), __atomic_load_n(&t.event_mask, __ATOMIC_RELAXED),
            __atomic_load_n(&t.event_stat, __ATOMIC_RELAXED), *reinterpret_cast<u32*>(t.ls));
  }
  return 0;  // interrupt vector
}

bool event_pending(Thread& t) {
  std::lock_guard lk(t.m);
  poll_locked(t);
  return __atomic_load_n(&t.event_count, __ATOMIC_RELAXED) != 0;
}

void park_self_branch(Thread& t) {
  std::unique_lock lk(t.m);
  t.cv.wait_for(lk, std::chrono::milliseconds(1), [&] { return t.stop_request.load(std::memory_order_relaxed); });
}

// An event wait counts itself on its reserved line's stripe while it lasts: writes to that stripe wake it
// (res::notify); signals and stops wake every waiter (res::notify_slow).
struct LineWatch {
  u32 line = ~0u;
  explicit LineWatch(const Thread& t) {
    if (t.res_valid) {
      line = t.res_addr;
      res::watch_line(line);
    }
  }
  ~LineWatch() {
    if (line != ~0u) res::unwatch_line(line);
  }
};

void idle_until_event(Thread& t) {
  t.wait_ch.store(SPU_RdEventStat, std::memory_order_relaxed);  // diagnostics: blocked as on that channel
  u64 t0 = 0;
  LineWatch watch(t);
  for (u32 spins = 0;; ++spins) {
    u32 seq = res::sequence();
    {
      std::lock_guard lk(t.m);
      poll_locked(t);
      if (__atomic_load_n(&t.event_count, __ATOMIC_RELAXED) || t.stop_request) break;
    }
    if (!t0) t0 = lv2::system_time_us();
    wait_event(t, seq, spins);
  }
  if (t0) note_event_wait(t, t0);
  t.wait_ch.store(~0u, std::memory_order_relaxed);
}

// Marks the channel a thread may block on (diagnostics).
struct WaitMark {
  Thread& t;
  WaitMark(Thread& th, u32 ch) : t(th) { t.wait_ch.store(ch, std::memory_order_relaxed); }
  ~WaitMark() { t.wait_ch.store(~0u, std::memory_order_relaxed); }
};

u32 read_channel_impl(Thread& t, u32 ch);

// FMOD's "bus throttle" spin. FMOD's SPU mixer sums its mix time from the decrementer; when the sum
// passes 1 ms (its own test, FMOD task LS 0x11098) it spins "ai r3,r3,1; rdch r2,SPU_RdDec;
// ceq r49,r3,r4; brz r49" up to r4 = 17500 (LS 0x110a4) and then zeroes the sum. On the Cell that
// is some 30 us to let the memory bus breathe; here every decrementer read is a channel call (~260
// host cycles), so the spin took ~1.7 ms of a 5.33 ms audio block and ran on most combat blocks
// (17 M reads per 5 s, run 20261213-112250). Called at the rdch with r3 already incremented: r3
// gets the loop's end value (every word moves by the same amount, as the ai would), so the ceq
// ends the loop now and the code after it zeroes the sum as before. Only the time differs.
// The same fix as OveredV's acv_hook_fmod_throttle (shameless-vibecoder/OveredV,
// port/acv_spu_hooks.c, MIT; ACV's copy of the loop is at LS 0xF97C). ACVD_FMOD_THROTTLE=0 keeps
// the spin.
void skip_fmod_throttle(Thread& t) {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_FMOD_THROTTLE");
    return !(e && *e && std::atoi(e) == 0);
  }();
  if (!on) return;
  const u32 pc = t.pc;
  if (rd_ls32(t, pc - 4) != 0x1c004183u || rd_ls32(t, pc) != 0x01a00402u || rd_ls32(t, pc + 4) != 0x780101b1u ||
      rd_ls32(t, pc + 8) != 0x207ffeb1u)
    return;  // ai r3,r3,1 / rdch r2,ch8 / ceq r49,r3,r4 / brz r49,-3
  const u32 cur = t.gpr[3].u32x[3], lim = t.gpr[4].u32x[3];
  if (lim != 17500u || cur > lim) return;
  const u32 k = lim - cur;
  for (u32& w : t.gpr[3].u32x) w += k;
}

u32 read_channel(Thread& t, u32 ch) {
  WaitMark mark(t, ch);
  const bool diag = res::g_writer_diag_fast;
  if (__builtin_expect(diag, 0)) {
    t.last_ch_op = ch;
    t.last_ch_is_write = false;
    ++t.ch_reads;
    if (ch < 32) t.ch_stat[ch].reads.store(t.ch_stat[ch].reads.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  }
  u32 v = read_channel_impl(t, ch);
  if (__builtin_expect(diag, 0) && ch < 32) t.ch_stat[ch].last_val.store(v, std::memory_order_relaxed);
  if (t.traced && ch != SPU_RdDec && ch != MFC_RdTagStat && ch != MFC_RdAtomicStat && trace_on(t, ch == SPU_RdInMbox ? 4 : 2))
    LOG_I("spu-trace", "%s pc %05x rdch %u -> 0x%x", t.name.c_str(), t.pc, ch, v);
  return v;
}

u32 read_channel_impl(Thread& t, u32 ch) {
  switch (ch) {
    case SPU_RdEventStat: {
      u64 t0 = 0;
      EvWaitStart es;
      LineWatch watch(t);
      for (u32 spins = 0;; ++spins) {
        u32 seq = res::sequence();
        {
          std::lock_guard lk(t.m);
          poll_locked(t);
          if (__atomic_load_n(&t.event_count, __ATOMIC_RELAXED) || t.stop_request) {
            __atomic_store_n(&t.event_count, 0, __ATOMIC_RELAXED);
            const u32 st = __atomic_load_n(&t.event_stat, __ATOMIC_RELAXED) &
                           __atomic_load_n(&t.event_mask, __ATOMIC_RELAXED);
            if (t0) {
              note_event_wait(t, t0);
              ev_end(t, es, lv2::system_time_us() - t0, st);
            }
            return st;
          }
        }
        if (!t0) {
          t0 = lv2::system_time_us();
          es = ev_start(t);
        }
        wait_event(t, seq, spins);
      }
    }
    case SPU_RdSigNotify1:
    case SPU_RdSigNotify2: {
      u32 i = ch == SPU_RdSigNotify1 ? 0 : 1;
      std::unique_lock lk(t.m);
      t.cv.wait(lk, [&] { return t.snr_valid[i] || t.stop_request; });
      u32 v = t.snr[i];
      t.snr[i] = 0;
      t.snr_valid[i] = 0;
      return v;
    }
    case SPU_RdDec: {
      skip_fmod_throttle(t);
      std::lock_guard lk(t.m);
      return dec_read(t);
    }
    case SPU_RdEventMask:
      return __atomic_load_n(&t.event_mask, __ATOMIC_RELAXED);
    case SPU_RdMachStat:
      return t.int_enabled ? 1u : 0u;
    case SPU_RdSRR0:
      return t.srr0;
    case MFC_RdTagMask:
      return t.tag_mask;
    case MFC_RdTagStat: {
      update_tag_stat(t);
      if (!t.tag_stat_valid) {
        // Hardware would stall forever; report and return the completed set.
        LOG_E("spu", "SPU %s: MFC_RdTagStat without a satisfiable tag update request at pc 0x%05x", t.name.c_str(), t.pc);
        return t.tag_mask & ~t.stalled_mask;
      }
      t.tag_stat_valid = false;
      return t.tag_stat;
    }
    case MFC_RdListStallStat: {
      std::lock_guard lk(t.m);
      if (!t.stall_stat) LOG_E("spu", "SPU %s: MFC_RdListStallStat with no stalled list at pc 0x%05x", t.name.c_str(), t.pc);
      u32 v = t.stall_stat;
      t.stall_stat = 0;
      return v;
    }
    case MFC_RdAtomicStat: {
      if (!t.atomic_valid) LOG_E("spu", "SPU %s: MFC_RdAtomicStat with no atomic result at pc 0x%05x", t.name.c_str(), t.pc);
      t.atomic_valid = false;
      return t.atomic_stat;
    }
    case SPU_RdInMbox: {
      std::unique_lock lk(t.m);
      t.cv.wait(lk, [&] { return !t.in_mbox.empty() || t.stop_request; });
      if (t.in_mbox.empty()) return 0;
      u32 v = t.in_mbox.front();
      t.in_mbox.pop_front();
      return v;
    }
    default: {
      static std::set<u32> s_unimpl_rdch;
      static std::mutex s_mu;
      bool first = false;
      {
        std::lock_guard lk(s_mu);
        first = s_unimpl_rdch.insert(ch).second;
      }
      if (first) {
        LOG_E("spu", "SPU %s: read of unsupported channel %u at pc 0x%05x", t.name.c_str(), ch, t.pc);
      }
      return 0;
    }
  }
}

__attribute__((noinline)) static void write_channel_slow(Thread& t, u32 ch, u32 v) {
  if (__builtin_expect(res::g_writer_diag_fast, 0)) {
    t.last_ch_op = ch;
    t.last_ch_is_write = true;
    ++t.ch_writes;
    if (ch < 32) {
      t.ch_stat[ch].writes.store(t.ch_stat[ch].writes.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
      t.ch_stat[ch].last_val.store(v, std::memory_order_relaxed);
    }
  }
  if (t.traced && (ch == SPU_WrEventMask || ch == SPU_WrEventAck || ch == SPU_WrOutMbox || ch == SPU_WrOutIntrMbox ||
                   ch == SPU_WrDec || ch == MFC_WrListStallAck) && trace_on(t, ch == SPU_WrOutMbox || ch == SPU_WrOutIntrMbox ? 4 : 2))
    LOG_I("spu-trace", "%s pc %05x wrch %u 0x%x", t.name.c_str(), t.pc, ch, v);
  switch (ch) {
    case SPU_WrEventMask: {
      if ((v & ~EV_IMPLEMENTED) && !t.logged_bad_mask) {
        t.logged_bad_mask = true;
        LOG_E("spu", "SPU %s: event mask 0x%x includes unimplemented events (0x%x)", t.name.c_str(), v, v & ~EV_IMPLEMENTED);
      }
      __atomic_store_n(&t.event_mask, v, __ATOMIC_RELAXED);
      poll_locked(t);
      if (__atomic_load_n(&t.event_stat, __ATOMIC_RELAXED) & v) __atomic_store_n(&t.event_count, 1, __ATOMIC_RELAXED);
      return;
    }
    case SPU_WrEventAck: {
      const u32 mask = __atomic_load_n(&t.event_mask, __ATOMIC_RELAXED);
      if ((v & EV_TM) && !(mask & EV_TM) && !t.dec_frozen) {  // freezes the decrementer
        t.dec_value = dec_read(t);
        t.dec_frozen = true;
      }
      __atomic_fetch_and(&t.event_stat, ~v, __ATOMIC_RELAXED);
      if (__atomic_load_n(&t.event_stat, __ATOMIC_RELAXED) & mask) __atomic_store_n(&t.event_count, 1, __ATOMIC_RELAXED);
      return;
    }
    case SPU_WrDec: {
      std::lock_guard lk(t.m);
      poll_locked(t);  // a pending TM is collected first
      dec_load(t, v);
      return;
    }
    case SPU_WrSRR0:
      t.srr0 = v & 0x3FFFC;
      return;
    case MFC_LSA: t.mfc_lsa = v; return;
    case MFC_EAH: t.mfc_eah = v; return;
    case MFC_EAL: t.mfc_eal = v; return;
    case MFC_Size: t.mfc_size = std::min<u32>(v, 0xFFFF); return;
    case MFC_TagID: t.mfc_tag = v & 0x1F; return;
    case MFC_Cmd: mfc_command_impl(t, v); return;
    case MFC_WrTagMask:
      t.tag_mask = v;
      update_tag_stat(t);
      return;
    case MFC_WrTagUpdate:
      if (v > 2) LOG_E("spu", "SPU %s: invalid MFC_WrTagUpdate value %u", t.name.c_str(), v);
      t.tag_stat_valid = false;
      t.tag_update = (v & 3) + 1;  // 1 immediate, 2 any, 3 all
      update_tag_stat(t);
      return;
    case MFC_WrListStallAck: {
      u32 tag = v & 0x1F;
      if (!t.stalled[tag].active) {
        LOG_W("spu", "SPU %s: list stall ack for tag %u without a stalled list", t.name.c_str(), tag);
        return;
      }
      run_list(t, tag);
      update_tag_stat(t);
      return;
    }
    case MFC_WrMSSyncReq:
      LOG_E("spu", "SPU %s: MFC_WrMSSyncReq (multisource sync) is not implemented", t.name.c_str());
      return;
    case SPU_WrOutMbox: {
      WaitMark mark(t, ch);
      std::unique_lock lk(t.m);
      t.cv.wait(lk, [&] { return !t.out_mbox_full || t.stop_request; });
      t.out_mbox = v;
      t.out_mbox_full = true;
      return;
    }
    case SPU_WrOutIntrMbox:
      write_out_intr_mbox(t, v);
      return;
    case SPU_Set_Bkmk_Tag:
    case SPU_PM_Start_Ev:
    case SPU_PM_Stop_Ev:
      return;  // performance-monitor hooks: no effect
    default: {
      static std::set<u32> s_unimpl_wrch;
      static std::mutex s_mu;
      bool first = false;
      {
        std::lock_guard lk(s_mu);
        first = s_unimpl_wrch.insert(ch).second;
      }
      if (first) {
        LOG_E("spu", "SPU %s: write of unsupported channel %u (0x%x) at pc 0x%05x", t.name.c_str(), ch, v, t.pc);
      }
      return;
    }
  }
}

void write_channel(Thread& t, u32 ch, u32 v) {
  // Tag-mask/update writes are the hot channel writes of the SPU kernels (prebuilt AOT chunks call
  // write_channel for them); handle them before the out-of-line slow path's diagnostic frame and
  // channel switch.
  if (__builtin_expect(!res::g_writer_diag_fast, 1)) {
    if (ch == MFC_WrTagMask) {
      t.tag_mask = v;
      update_tag_stat(t);
      return;
    }
    if (ch == MFC_WrTagUpdate && v <= 2) {
      t.tag_stat_valid = false;
      t.tag_update = (v & 3) + 1;
      update_tag_stat(t);
      return;
    }
    if (!t.traced) {
      if (ch == SPU_WrEventMask && (!(v & ~EV_IMPLEMENTED) || t.logged_bad_mask)) {
        __atomic_store_n(&t.event_mask, v, __ATOMIC_RELAXED);
        poll_locked(t);
        if (__atomic_load_n(&t.event_stat, __ATOMIC_RELAXED) & v) __atomic_store_n(&t.event_count, 1, __ATOMIC_RELAXED);
        return;
      }
      if (ch == SPU_WrEventAck) {
        const u32 mask = __atomic_load_n(&t.event_mask, __ATOMIC_RELAXED);
        if ((v & EV_TM) && !(mask & EV_TM) && !t.dec_frozen) {  // freezes the decrementer
          t.dec_value = dec_read(t);
          t.dec_frozen = true;
        }
        __atomic_fetch_and(&t.event_stat, ~v, __ATOMIC_RELAXED);
        if (__atomic_load_n(&t.event_stat, __ATOMIC_RELAXED) & mask) __atomic_store_n(&t.event_count, 1, __ATOMIC_RELAXED);
        return;
      }
    }
  }
  write_channel_slow(t, ch, v);
}

u32 channel_count(Thread& t, u32 ch) {
  switch (ch) {
    case SPU_RdEventStat: {
      if (__builtin_expect(res::g_writer_diag_fast, 0)) ++t.op_hist[250];  // diagnostics: event-status count polls (ACVD_SPU_PROF)
      std::lock_guard lk(t.m);
      poll_locked(t);
      return __atomic_load_n(&t.event_count, __ATOMIC_RELAXED);
    }
    case SPU_RdSigNotify1:
    case SPU_RdSigNotify2: {
      std::lock_guard lk(t.m);
      return t.snr_valid[ch == SPU_RdSigNotify1 ? 0 : 1];
    }
    case SPU_RdInMbox: {
      std::lock_guard lk(t.m);
      return u32(t.in_mbox.size());
    }
    case SPU_WrOutMbox: {
      std::lock_guard lk(t.m);
      return t.out_mbox_full ? 0 : 1;
    }
    case SPU_WrOutIntrMbox:
      return 1;  // serviced synchronously for SPU threads (§7.5)
    case MFC_Cmd:
      return 16;  // the queue is always empty: transfers complete at issue
    case MFC_RdTagStat:
      update_tag_stat(t);
      return t.tag_stat_valid ? 1 : 0;
    case MFC_RdListStallStat: {
      std::lock_guard lk(t.m);
      return t.stall_stat ? 1 : 0;
    }
    case MFC_RdAtomicStat:
      return t.atomic_valid ? 1 : 0;
    case SPU_WrEventMask: case SPU_WrEventAck: case SPU_WrDec: case SPU_RdDec: case SPU_RdEventMask:
    case MFC_RdTagMask: case SPU_RdMachStat: case SPU_WrSRR0: case SPU_RdSRR0: case MFC_LSA: case MFC_EAH:
    case MFC_EAL: case MFC_Size: case MFC_TagID: case MFC_WrTagMask: case MFC_WrTagUpdate: case MFC_WrListStallAck:
    case SPU_Set_Bkmk_Tag: case SPU_PM_Start_Ev: case SPU_PM_Stop_Ev:
      return 1;
    default:
      LOG_E("spu", "SPU %s: channel count of unsupported channel %u at pc 0x%05x", t.name.c_str(), ch, t.pc);
      return 0;
  }
}

s32 write_in_mbox(Thread& t, u32 v) {
  {
    std::lock_guard lk(t.m);
    if (t.in_mbox.size() >= 4) t.in_mbox.back() = v;  // a full mailbox overwrites the newest entry (§4.3)
    else t.in_mbox.push_back(v);
  }
  t.cv.notify_all();
  return CELL_OK;
}

s32 write_snr(Thread& t, u32 which, u32 v) {
  {
    std::lock_guard lk(t.m);
    bool was_empty = !t.snr_valid[which];
    if (t.snr_or[which] && t.snr_valid[which]) t.snr[which] |= v;
    else t.snr[which] = v;
    t.snr_valid[which] = 1;
    if (was_empty) raise_locked(t, which == 0 ? EV_S1 : EV_S2);
  }
  t.cv.notify_all();
  res::notify_slow();  // wake an SPU blocked in SPU_RdEventStat
  return CELL_OK;
}

void on_thread_stopped(Thread& t) {
  std::lock_guard lk(t.m);
  t.in_mbox.clear();
}

}  // namespace rt::spu
