// Native versions of hot functions of the EdgeGeometry SPU job (roadmap step 6).
#pragma once

#include <string>

#include "runtime/spu/spu.h"

namespace rt::spu::edge {

// LS addresses where the job's code is loaded: slot A and slot B (libspurs_jq double buffer).
constexpr u32 kSlotA = 0x7c00, kSlotB = 0x34300;
constexpr u32 kNormalizeOff = 0xb60;    // edgeGeomNormalizeUniformTable
constexpr u32 kTransformOff = 0x45e0;  // edgeGeomTransformVertexesForCull
constexpr u32 kDecompOff = 0x7388;     // edgeGeomDecompressVertexes
constexpr u32 kSkinOff = 0x8060;       // edgeGeomSkinVertexes
constexpr u32 kFillOff = 0x6768;       // zero fill of a quadword buffer (DecompressVertexes calls it)
constexpr u32 kIdxOff = 0x69f0;        // edgeGeomDecompressIndexes
constexpr u32 kCullResumeOff = 0x540c;  // edgeGeomCullTriangles after its transform call
constexpr u32 kCullResume2Off = 0x4ae0; // ... after its callback

// True if a native version may exist for the function starting at `pc` (a cheap first test for
// the dispatcher).
inline bool candidate(u32 pc) {
  const u32 off = pc - (pc >= kSlotB ? kSlotB : kSlotA);
  return off == kNormalizeOff || off == kTransformOff || off == kDecompOff || off == kSkinOff || off == kFillOff || off == kIdxOff || off == kCullResumeOff || off == kCullResume2Off;
}

// Runs the native version of the function at t.pc if the code there is the expected one (checked
// against a hash of its bytes) and the arguments are in range. On success the function has
// returned: t.pc is the link register's address. False: nothing was done, run the SPU code.
bool call(Thread& t);

// SkinVertexes for the positions only: the job runner calls skin_check before each step while
// t.skin_pend is set; outside the code the job runs after skin when it outputs indexes only (or
// before the interpreter takes over), the normal and tangent tables are finished first.
bool skin_path_ok(const Thread& t);
void skin_finish(Thread& t);

// call() remembers per host thread which code it has checked, for one SPU thread. A host thread that
// runs several SPU threads in turns (jq_native.cpp) gives each its own memory: bind it before running
// that one. nullptr: the host thread's own.
void* new_code_cache();
void bind_code_cache(void* c);

// --edge-selftest <eboot.elf> <file offset of the job image>: runs each native function and the
// recompiled SPU code on the same fixed inputs and compares them. Returns the process exit code.
int selftest(const std::string& eboot, u64 job_offset);

}  // namespace rt::spu::edge
