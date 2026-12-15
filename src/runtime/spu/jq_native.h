// Native EdgeGeometry JobQueue runner (T004): host workers run the game's Edge job binary
// directly instead of the SPURS JobQueue policy module + kernels. Design and VD offsets:
// /var/mnt/scratch/acvd-t004-jq/DESIGN.md (ideas from OveredV port/acv_jq_native.c, MIT).
#pragma once

#include <string>

#include "runtime/spu/spu.h"

namespace rt::spu::jq {

// EdgeGeometry job LS layout (VD; verified by ACVD_JQ_CAPTURE against a real SPU worker).
constexpr u32 kSlotA = 0x7c00u;
constexpr u32 kSlotB = 0x34300u;

// Job-internal offsets hooked on native worker threads (same EdgeGeometry library layout as ACV).
constexpr u32 kAllocGateOff = 0x1f28u;  // ring allocation transaction entry (0x9b28 in slot A)
constexpr u32 kRingWaitOff = 0x6b8u;    // delay block inside edgeGeomAllocateOutputSpace (0x82b8)

// Thread-local marker of a native job worker and its return sentinel (the job's link PC).
extern thread_local void* t_worker;
extern thread_local u32 t_halt_pc;
inline bool worker_active() { return t_worker != nullptr; }
inline bool halt_reached(const Thread& t) { return t_halt_pc != 0 && t.pc == t_halt_pc; }
// PCs whose chunk lookup cache must stay cold so SPU_CHAIN never bypasses the hooks. 0x9b28 is
// a BRSL target and 0xd2b4 its return point (chunk entries). 0x82b8 (the ring-wait delay loop)
// is reached by direct branches inside one chunk and is deliberately NOT hooked; the original
// decrementer delay loop runs unchanged.
inline bool worker_hook_pc(u32 pc) { return pc == 0x9b28u || pc == 0xd2b4u; }
bool native_active();

// Hooks called from the SPU dispatcher (spu_interp.cpp). Return true if the instruction at t.pc
// was handled and execution must continue in the dispatcher loop.
bool push_hook(Thread& t);      // cellSpursJobQueuePort2PushJob2 at LS 0x13110
bool trysync_hook(Thread& t);   // cellSpursJobQueuePort2TrySync at LS 0x13360
bool worker_pc_hook(Thread& t); // ring alloc gate / wait block on native job workers

// ACVD_JQ_CAPTURE: log a real SPU worker's job-entry registers and LS staging once.
bool capture_on();
void capture_entry(Thread& t);
void capture_push(Thread& t);
// Diagnostics: count job entries reaching real SPU workers while the native runner is active.
void diag_spu_entry(Thread& t);

// --jq-selftest [eboot.elf] [job file offset]: descriptor validation / staging checks.
int selftest(const std::string& eboot, u64 job_offset);

// End-of-run summary (main.cpp stop path): push/done/declined/argdecl/failed/full + status.
void summary();

}  // namespace rt::spu::jq
