// SPURS kernel 0 ring-consumer hooks for the VD HighGraphics dispatcher (T004).
// Port of OveredV's acv_hook_ring_fetch/acv_ring_loop/acv_hook_ring_post (MIT), adapted to the
// VD local-store layout (+0x180: seg 0x16860, CUR 0x16910, desc 0x16950, state 0x16980,
// line 0x16a00, cmd 0x16af0, buf 0x16b00, done 0x16b80, LUT7 0x16180; loop 0x5420..0x56fc).
// Every piece is env-gated and any unsupported command/case falls back to the lifted SPU code.
#pragma once

#include "runtime/spu/spu.h"

namespace rt::spu::k0 {

// PCs that must stay cold in the chunk lookup cache so SPU_CHAIN returns to the dispatcher.
bool hook_pc(u32 pc);

// Called from the SPU dispatcher before chunk lookup / edge / jq hooks. Returns true if the
// instruction at t.pc was emulated and execution continues at t.pc.
bool hook(Thread& t);

// True when any K0 hook mode is enabled (used by the dispatcher's cache-cold test).
bool active();

// End-of-run counters (main stop path).
void summary();

// Environment knobs:
//   ACVD_RING_NATIVE=0|1|2  default 0: 1 native fetch + simple-command loop; 2 shadow compare
//                           one full lifted iteration per ACVD_RING_EVERY commands
//   ACVD_RING_LOOP=0|1      default 1: native simple-command loop (0 = fetch block only)
//   ACVD_RING_GET_SKIP=0|1  default 1: skip redundant 128-byte command-block GETs
//   ACVD_RING_PUT_EVERY=n   default 16: defer tag-9 state PUT by n cmds
//   ACVD_RING_WAIT=n        default 16: empty-ring pause cap in fetch
//   ACVD_RING_POST=0|1|2    default 0: fast path of VD post routine 0x37b0 (2 = shadow compare)
//   ACVD_RING_EVERY=n       default 64: shadow check cadence

}  // namespace rt::spu::k0
