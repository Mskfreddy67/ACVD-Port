// The EdgeGeometry JobQueue jobs on host threads (roadmap step 7, notes/findings.md 2026-12-17).
// The render ring consumer (SPURS kernel 0) pushes ~20k of these jobs a second through
// cellSpursJobQueuePort2PushJob2 and waits for them in Port2TrySync. Instead of the queue and the
// SPURS JobQueue policy module, the push copies the 256-byte descriptor and a host thread stages
// the job as the policy module does and runs its compiled code. The design follows OveredV's
// acv_jq_native.c (MIT, see THIRD_PARTY.md); no code is copied.
// ACVD_JQ_NATIVE=0 turns it off, =N sets the number of threads (1-8, default 4).
// ACVD_JQ_VERIFY=N (default off): every Nth job also runs on the SPU code without the native Edge hooks
// and the two sets of DMA writes are compared (log lines "VERIFY").
#pragma once
#include "runtime/spu/spu.h"

namespace rt::spu::jq {

constexpr u32 kPushPc = 0x13110;  // cellSpursJobQueuePort2PushJob2 on kernel 0

// At kPushPc: takes the push if it is the Edge job (r3 and pc set to return from the call).
// False: not ours or off; run the SPU code.
bool push(Thread& t);
// At Port2TrySync: waits a little for the native jobs. True: some are still running, the call has
// been answered EAGAIN. False: none left, run the SPU code.
bool trysync_busy(Thread& t);
// True once the native runner is running (the SPURS job kernels 1-3 then get no Edge jobs).
bool native_active();

}  // namespace rt::spu::jq
