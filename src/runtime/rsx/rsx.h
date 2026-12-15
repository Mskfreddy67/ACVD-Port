// RSX (GPU) front end: memory layout, IO mapping, FIFO processing, flips and vblank.
#pragma once
#include <atomic>
#include <string>

#include "common/bytes.h"
#include "runtime/w1diag.h"

namespace rt::rsx {

constexpr u32 kLocalBase = 0xC0000000;
// RSX device area (one 256 MiB address slot reserved at init), LV2 layout:
constexpr u32 kDeviceBase = 0x40000000;
constexpr u32 kContextAddr = kDeviceBase;               // CellGcmContextData (default context)
constexpr u32 kDmaControl = kDeviceBase + 0x100000;     // RsxDmaControl; CellGcmControl at +0x40
constexpr u32 kControlAddr = kDmaControl + 0x40;        // put/get/ref
constexpr u32 kDriverInfo = kDeviceBase + 0x200000;
constexpr u32 kReportsBase = kDeviceBase + 0x300000;    // RsxReports: semaphores(labels), notify, report
constexpr u32 kLabelAddr = kReportsBase;                // 256 labels, 16-byte stride
constexpr u32 kNotifyAddr = kReportsBase + 0x1000;
constexpr u32 kReportAddr = kReportsBase + 0x1400;      // 2048 reports, 16 bytes each
constexpr u32 kHleData = kDeviceBase + 0x400000;        // runtime-owned gcm structures
constexpr u32 kTileInfoAddr = kHleData + 0x0000;        // 15 * 16 bytes = 240 bytes
constexpr u32 kZcullInfoAddr = kHleData + 0x1000;       // 8 * 32 bytes = 256 bytes
constexpr u32 kDisplayInfoAddr = kHleData + 0x2000;     // 8 * 16 bytes = 128 bytes
constexpr u32 kDeviceSize = 0x500000;

void init(u32 io_ea, u32 io_size, u32 local_size);
bool initialized();
u32 local_size();

// IO mapping (main memory visible to RSX), 1 MiB granularity.
bool map_io(u32 ea, u32 io, u32 size);
bool unmap_io(u32 io, u32 size);
bool io_to_ea(u32 io, u32* ea);
bool ea_to_io(u32 ea, u32* io);
// RSX offset + location (0 = local, 1 = main/IO) -> guest effective address. Returns 0 if invalid.
u32 offset_to_ea(u32 offset, u32 location);

struct DisplayBuffer {
  u32 offset = 0, pitch = 0, width = 0, height = 0;
};
void set_display_buffer(u32 id, const DisplayBuffer& b);
DisplayBuffer get_display_buffer(u32 id);

// Flip / vblank state (cellGcm*Flip*).
u32 flip_status();
void reset_flip_status();
u64 last_flip_time();
void set_flip_mode(u32 mode);
void set_flip_handler(u32 opd);
void set_vblank_handler(u32 opd);
u64 vblank_count();

// Starts the RSX command processor and vblank threads (called once by cellGcmInit).
void start();
// The default command buffer's fragments (io offsets [lo, hi)), for FIFO diagnostics.
void set_ring(u32 io_lo, u32 io_hi);
// W1 diag: an SPU DMA write that landed in guest memory (`data` = the destination, big-endian);
// records the ones inside the command ring so a "jump to itself" guard can name its writer.
void note_spu_put(const char* who, u32 pc, u32 ea, u32 size, const u8* data);
void note_spu_get(const char* who, u32 pc, u32 ea, u32 size, const u8* data);
// Both only act while a frame report runs (rtlog) or with ACVD_W1_DIAG. Kernel 0 makes millions of GETLLARs a
// second, so the SPU callers test this inline before the call (round 29).
extern const std::atomic<int>* const g_rtlog_frames;  // frames left to report (renderer.cpp)
inline bool spu_notes_on() { return g_rtlog_frames->load(std::memory_order_relaxed) > 0 || w1_diag(); }
// Blocks the calling thread until the FIFO's GET offset is outside [lo, hi] (io offsets).
void wait_get_outside(u32 lo, u32 hi);
// Guest EA where the FIFO is parked on a jump-to-self placeholder (0 if not parked). Used by the
// native Edge job runner's ring-wait hook.
u32 fifo_park_ea();

// Debug statistics.
std::string stats();
u64 flips();  // flips executed so far
void dump();  // diagnostics: FIFO pointers, pending semaphore acquire, last methods
// Frame report: log the targets, clears, draws and transfers of the next N frames (control "rtlog N").
void rtlog_request(int frames);
// Surface dumps (control "rtdump N"): every rendered surface a draw samples in the next N frames is
// read back before that draw into <run>/rtdump/ (PNG + raw) with per-channel statistics in the log.
// "rtdump <hex offset>" (6+ digits): one frame, only the surface at that offset, no frame report.
void rtdump_request(int frames, u32 offset = 0);
// Dev: control "fpprobe <hash>:<n>:<expr>" (renderer.cpp fp_probe_patch); "fpprobe off".
void fp_probe_request(const std::string& spec);

}  // namespace rt::rsx
