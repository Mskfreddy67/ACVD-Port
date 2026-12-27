# Setup screen: rows dimmed after Pilot Name, FINISH dead

## Status (2026-12-08)
Not fixed yet. Diagnostic probe built; waiting for a run that reproduces the bug.

## What the log of run 20261207-111357 shows
- OSK: 0x502 → input ' msifreddy' (10 chars, note the leading space) → 0x503 → in its callback the
  game calls cellOskDialogUnloadAsync (result 0, cap 18) → 0x504. All delivered to slot 3.
- After that, on the main thread:
  `PILOT_NAME_C5F0` (f_0050c5f0 accepts the name, sets +348 = 0, calls vtable+68 of the parent)
  → `f_0049d274(setup=0x30637500, 1)` → `f_0049d0f8` → top of the focus stack == setup+728
  (the Pilot Name widget 0x30974c40) → pop → `f_0049ccf0` → EARLY_EXIT.
- f_0049ccf0 also exits early at 10.55 s, 13.25 s, 13.99 s, 21.36 s (before the OSK), always with
  "list +692 not in the stack" and an empty deferred queue.

## Setup screen object (this = 0x30637500)
- +28   message sink (vtable+12 gets 0x8031xxxx / 0x800exxxx codes)
- +32   focus manager M (see below)
- +692  the list widget (0x309529e0); +700, +712 other child widgets; +728 Pilot Name widget
- +752  deferred request queue: 8 × 20-byte entries, count at +912 (= 752+160)
- +916  second queue: 1560-byte entries, count at +916+6240
- +7156 flag also checked before running a request directly
- constructor: f_0049c220; reset: f_004988a4 (zeroes +912 and +7156)

## Focus manager M = setup+32 (f_0047c0a8, f_0047d300, f_0047d3e8, f_0047d778)
- M+4 stack[32] of widgets, count at M+132; M+136 second stack, count at M+264
- M+268 table of {state, widget}, count at M+524; states 1/2/3
- f_0047c0a8(M, w): 1 if w is in the stack
- f_0047d3e8(M, a, b): pop; popped widget → state 2 (vtable+80 or +76); new top → state 3
  (vtable+80 or +72) unless its state is 1
- f_0047d300(M, w, a): if w's state is 1 or 3 → state 2 (vtable+80 / +76)
- f_0047d778(M, a): pop until empty

## Request flow
- f_0049ca40(setup, req): open a child. If the list (+692) is in the stack, or vtable+36 says
  busy, or +7156 != 0 → append req to the +752 queue; else run it now (f_0049c670).
- f_0049ccf0(setup): run deferred requests. Exits at once while the list is in the stack;
  otherwise drains +916 then +752. With both empty it returns 0 (this is the "+912 = 0" exit).
- f_0049d288(setup, msg, param): message handler; removes queued entries with id `msg`, may pop
  the top if it matches, then calls f_0049ccf0.

So f_0049ccf0 exiting is a symptom: it only runs queued requests. The open question is what is on
the focus stack before and after the OSK, and which widget should be on top (state 3) after
f_0049d0f8 pops the Pilot Name widget.

## Diagnostics in place
- `tools/probe_focus.py` → `local/gen/ppu/ppu_gen_051.cpp`: `FM@…` dumps of the stack and the
  state table at f_0049ccf0, f_0049d0f8, f_0049ca40, f_0049d288; entry probes for f_0049c670.
  Backup of the file before: `local/backup/ppu_gen_051.cpp.before_fm`.

## Run 20261208-160824 (with FM probes): what it changed in our understanding
- The focus stack is consistent and NOT the cause. +692 (0x309529e0) is not the menu list: it is
  the message/dialog window. Every request pushes it (state 1); f_0049d288(msg == its id) pops it
  (state 2). Stack is empty between requests. f_0049ccf0 exiting early is normal.
- Pad buttons (btn2 0x40 = CROSS, btn1 0x40 Down / 0x20 Right / 0x80 Left) line up with requests:
  - 122.99 CROSS → request 0x2ced = text 11501 (f_008ad068, Pilot Name help, flags 1)
    → 123.22 CROSS closes it, param 1 → 124.54 OSK opens. Works.
  - after OSK ('MISKFREDDY'): Down, Right, 128.24 CROSS → request 0x2d50 = text 11600
    (f_008aa8e8, flags 257 = yes/no). Its check passed (11203 would be the "incomplete" error),
    so the game sees all fields as set. 128.79 Left, 128.90 CROSS → f_0049d288(0x2d50, param 1).
    After that: nothing. No savedata, no transition.
- f_01a4b364 → f_00277074 posts 0x800B0000 {id, text, flags} on the global message bus;
  f_0049d288 replies through setup+28 vtable+12 with (param, 0x800e0000|id). No code compares the
  full 0x800e constant, so the receiver matches on the id.
- **0x305ffad0 is NOT the FINISH button.** It ticks on DrawThread and its methods
  (f_016490b0, f_01649370, f_0164a710, …) sit next to the cellSail calls (lr 0x0164eaf8): most
  likely the background movie player. f_00f7b84c never running and +300 = 0 are unrelated to
  FINISH. The real FINISH path is f_008aa8e8 → dialog 11600 → (lost reply).

## Open question
Who should receive the reply to dialog 0x2d50, and does param 1 mean YES? (Left before CROSS may
have moved the cursor from YES to NO, or the other way.)

## Run 20261208-162007 (with ARM_GTRACE)
- The user saw NOTHING after pressing FINISH, but the game did open dialog 0x2d50 (text 11600,
  flags 0x101 = yes/no; c670 r6 = 0x101): it took Left + CROSS and closed with param 1.
  For 0x2ced (Pilot Name help) the flags are 0x1. => the yes/no dialog is not drawn (or drawn
  invisibly). Possibly the "dimmed rows" are the modal dim of an invisible dialog. To confirm.
- The reply IS delivered: bus 0x002777f4 → setup f_0049dd58(setup, 1, 0x800e2d50) →
  0x006c7edc(0x3080bb10) → 0x0091e028 → f_008aab04 (FINISH row). f_008aab04 does not test
  yes/no: it builds a chain of task nodes (f_0091870c / f_009183b8 / f_0091963c) and the game then
  posts 0x80100000 and 0x83ec0000. So FINISH is accepted.
- After that, no savedata, no scene change. The only new activity: thread 'NexusRevolution
  Surveillance' calls sceNpManagerGetStatus every second (only 2 calls in the 80 s before).
  Our HLE answers OFFLINE (-1), which matches a PS3 that is not signed in to PSN.
- 4000-line trace limit was hit in 56 ms (per-frame UI calls): next trace must filter.

## Changes log (one at a time)
1. Diagnostic only: focus-manager probes (above). No behaviour change.
2. Diagnostic only: `ARM_GTRACE`. `src/runtime/ppu_runtime.cpp` logs guest→guest indirect calls
   (`gtrace` lines) on main_thread for 3 s / max 4000 lines. It is armed by a probe at the
   entry of f_0049d288 when msg == 0x2d50 (tools/probe_focus.py). Shows where the reply goes.

## Root cause (runs 20261208-17xx): FMOD sound init fails, missing flashMP3.pic
- Settled earlier: grey rows offline are normal (this+940 == 0 skips Operation Base / Language /
  Play Type); the emblem is required ("Settings incomplete" without it); the 11600 dialog opens
  with Cancel selected.
- After OK, the FINISH task chain (f_008aab04) waits in f_008aa128 -> f_008aa1d4 ->
  f_011524c4(task+908): resource "00020303" (handle 0x00220023) must appear in the resource
  manager X = 0x219e8df0. It never does.
- The request goes into X+272, a ring buffer with no signal. It is drained by f_0115e220 in
  f_0115e708 on 'MOWrapperThread', which waits on event X+152 (cond 0x8600001a). Only the
  callbacks f_0115f18c / f_0115f158 set it. f_0115f650 registers them in the sound singleton
  obj 0x21945040 (+1892/+1900, +1896/+1904).
- They are called only from that singleton's frame loop f_014b66f8 (vtbl 0x1cef6d0 slot 0), which
  runs on 'MOMainThread'. The loop first calls its init, vtbl+28 = f_014c7070 (FMOD setup). The
  init returned 0, so the loop exited at once and MOMainThread ended (1.55 s). Nothing ever kicks
  the resource worker.
- Why the init fails (HLE trace inside f_014c7070): cellAudioInit/PortOpen are OK, then
  f_000c7b48 does cellFsOpen('/dev_flash/sys/external/flashMP3.pic') -> 0x80010006 (ENOENT).
  The tty shows "Multistream: mp3 failed to load MP3 codec" and "cellMP3Decoder: Error loading
  MP3 codec, -1". FMOD then tears down (cellAudioPortClose, cellAudioQuit) and returns failure.
- local/game/dev_flash has only flashATRAC.pic. src/common/known_inputs.h says flashATRAC.pic is
  "the only dev_flash file the game opens". That was true for AC4 and is wrong for ACVD.
  No flashMP3.pic exists on C: or D: (no RPCS3 install either).
- Fix: provide dev_flash/sys/external/flashMP3.pic from PS3 system software (RPCS3: install
  PS3UPDAT.PUP, then copy from RPCS3's dev_flash\sys\external) into
  local\game\dev_flash\sys\external\. Then add it to the imported inputs next to kFlashAtrac.
  Expected consequence: game sound comes back too (FMOD was down for the whole session).

## Changes log (continued)
3. Fix: screenshot readback moved into present_texture (gpu::request_shot). Intel driver crashes
   while taking shots are gone.
4. Diagnostic only: icall logs for callback registration, kick candidates, the resource worker,
   the frame loop f_014b66f8 and its gate, plus an HLE trace while inside the gate (t_in_gate).

## No RPCS3 on this PC: what was tried (20261208-18xx)
- Experiment (reverted): the VFS served a port-made minimal SPU ELF ("il $3,0; bi $lr") when
  flashMP3.pic was missing. FMOD accepted it, and that exposed a second bug (below). With both
  in place the sound init returned 1, MOMainThread's frame loop ran, the +1892/+1896 callbacks
  fired every frame and the resource worker woke up.
  Then at 16.4 s: "SPU CellSpursKernel0 halted (heqi) at pc 0x11130" in FMOD's SPURS group, at
  the first scene change.
- Why a stand-in cannot work: a scan of dvdbnd_layer0.bdt found 100 FSB headers. About 2/3 of
  the FSB4 banks have sample mode bit 0x200 (FSOUND_MPEG). The game's sound is mostly MP3, so FMOD
  must run the real SPU decoder. flashMP3.pic from PS3 system software is required.
- Second bug, FIXED (kept): cellAudioCreateNotifyEventQueue was a stub. It returned queue 1 and
  key 0x1000 without creating a queue, so cellAudioSetNotifyEventQueue failed with 0x8031070d
  (ERR_EVENT_QUEUE). FMOD then shut down even with the codec present. It now creates a real PPU
  event queue (32 entries) under key 0x80004d494f323221+n (lv2::event_queue_create_host).
- vfs.cpp now logs one clear error when flashMP3.pic is missing. The known_inputs.h comment
  ("the only dev_flash file the game opens") is corrected.
- Still to do: get flashMP3.pic into local/game/dev_flash/sys/external, then rerun the ctl
  scenario to FINISH -> OK.

## Changes log (continued)
5. Fix: cellAudioCreateNotifyEventQueue creates a real event queue (cellAudio.cpp, lv2/sync.*).
6. Diagnostics: LOG_E for a missing flashMP3.pic (vfs.cpp); comment fix in known_inputs.h.

## FIXED (run 20261208-18xx, test profile local/testuser)
- flashMP3.pic (69695 bytes) copied from the user's RPCS3 v0.0.44
  (Downloads\rpcs3-...\dev_flash\sys\external) to local/game/dev_flash/sys/external.
- Together with the cellAudioCreateNotifyEventQueue fix: the sound init (f_014c7070) returns 1 and
  the MOMainThread frame loop runs. FINISH -> OK now shows the loading indicator, then
  "Making operation file data" with a progress bar. All saves are written (DESIGN2, CUSMAP, VSLOG,
  SSIMAGE, UNAC, ... committed) and the game moves on to "View a tutorial on basic controls?".
  No fatal errors, no SPU halt.
- Both are needed: without the codec FMOD stops at the MP3 load, and without the queue fix it stops
  at cellAudioSetNotifyEventQueue.
- Still open: the launcher / Prepare files must import flashMP3.pic next to flashATRAC.pic. The
  diagnostic logging in ppu_runtime.cpp (gtrace, t_in_gate) can be removed.

## 2026-12-09: sound hiss fixed, hang after "Yes" narrowed down

### Sound (FIXED, no code change)
- Cause: FMOD's mixer SPU code (CellSpursKernel0, group 0x4000101) had no compiled version and ran
  in the SPU interpreter; it was too slow for real time. The log showed port 0 "late ~920,
  missed ~910" every 5 s, which means stale/empty blocks were mixed, heard as distortion and hiss.
- Fix: record the code with `--spu-collect` (ctl: `.\tools\ctl.ps1 start TESTPILOT --spu-collect`,
  561 -> 1737 records in local\spu_cache), then `.\tools\spu_aot.ps1`.
  After that late/missed = 0. The user confirmed: the sound is clean.
- To do: one more SPU code path (DLSpursManagerCellSpursKernel0 from 0x09850, after "Yes") is
  still interpreted; collect it as well.

### Hang after "View a tutorial... Yes"
Reproduced on testuser (runs 20261209-071735, 20261209-072851, and the verbose one after them).
The chain of waits:
1. main_thread in f_00f5b228 (lr 0x00f5b390): puts command 24 (arg = counter obj+2768) into a
   command ring, then waits `while (label[255] < counter) usleep(30)`. label[255] comes from
   f_01a6b768(255) = cellGcmGetLabelAddress(255). main_thread holds lwmutex 0x021bdcc8 (count 4);
   KeepPresentScreenThread waits on that lwmutex.
2. RSX: get 0x00032880, put 0x00033910. The command at get is a **jump to itself**
   (gdb: fifo_thread -> flow('J', 0x32880 -> 0x32880)). This is a placeholder that something
   should overwrite (typically an SPU job that writes the generated commands and then replaces the
   jump). The RSX is not in a semaphore acquire.
3. SPU DLSpursManagerCellSpursKernel0 (group 0x4000100): pc 0x060c0, spins on GETLLAR at
   0x021be700 (3.4 M/s, AOT chunk loop, no PUTLLC). Memory there:
   `36e3eed0 00000000 00000000 021be700 ...` (it looks like a list head with a self-pointer at +0xc).
   Kernels 1..3 are idle (blocked on ch 0).
- So: the SPU waits for 0x021be700 to change -> it never writes the RSX jump -> RSX never reaches
  label 255 -> main_thread never leaves f_00f5b228 (and keeps the lwmutex).
- Next: find who writes 0x021be700 (a PPU writer: KeepPresentScreenThread is blocked on the lwmutex
  held by main_thread, so a lock-order cycle is possible) and what the SPU code at 0x060c0
  compares (the spurec for that pc in local\spu_cache / local\gen\spu).

### Diagnostics changes
- main.cpp: the 5 s black-screen watchdog dump now also calls rsx::dump() (shown only with
  --verbose-diag, like every "dump" channel).
- tools\ctl.ps1: `start NAME [extra args]` passes extra arguments to acvd.exe; start removes a
  stale control file (an old "quit" stopped the next run at 0.6 s).
## 2026-12-09: hang on entering the first 3D scene (after "Yes" and "No")
The hang is the same for both tutorial answers, so it is the general transition into a 3D scene.
Repro: test profile with a saved team (backup in scratchpad save_3d_repro), title -> CAUTION
"not signed in" -> Cancel -> load. Hang at ~95-130 s; 0 frames/s afterwards.

### 1. SPU collection (--spu-collect + tools\spu_aot.ps1)
- 1741 -> 1754 -> 1794 records; after the last AOT the transition produced no new records and no
  "runs code without a compiled version". The hang stays: not caused by missing SPU code.

### 2. --spu-interp vs AOT
- Same hang, same chain of waits (run 20261209-153012 interp). AOT code is not the cause.

### 3. What 0x021be700 is (not a cellGcm label)
- Labels are at 0x40300000 + 16*i (label 255 = 0x40300ff0); the FIFO io map is 0x38700000 (3 MiB).
- 0x021be700 is the PRODUCER pointer of the game's PPU -> SPU render-command ring.
  Ring control at 0x021be680 (TOC 0x01daf800, slot toc-28488): +0x00 consumer, +0x10 begin,
  +0x14 end (ring 0x36e12980..0x36f12980, 1 MiB), +0x80 producer (= 0x021be700). Queue id slot
  toc-28484 -> 0x021be790 (event queue 0x8d000005).
- PPU threads write the ring (e.g. TexCreateThread in f_00f5b228: cmd 24 "label 255 = counter",
  then cmd 2 + sys_event_queue_receive). The consumer is the DLSpursManager job (SPURS wkl 1) on
  DLSpursManagerCellSpursKernel0: it polls the producer line with GETLLAR and translates commands
  into the GCM FIFO. At the hang consumer == producer: the ring is EMPTY, the SPU has consumed
  everything; its GETLLAR spin is its normal idle poll.
- Label 255 is written by the RSX: the SPU emitted the back-end semaphore release with 15050
  (swizzled 0x00ca3a00) at io 0x8778c, right before put. Label 255 = 15049; TexCreateThread waits
  for >= 15050.

### 4. GETLLAR/PUTLLC and lost reservation
- Lost reservation is detected by memcmp of the reserved line (poll_locked, at most 1 ms in a wait),
  so plain PPU stores are seen. PUTLLC is per-doubleword CAS against the reserved data.
- At the hang Kernel0's PUTLLC and EV_LR counters are frozen (756028 / 36911); it never reads the
  event channel in its loop (0x05454..0x060cc: GETLLAR + atomic status only). Kernels 1-3 wait on
  SPU_RdEventStat with nothing to do: CellSpurs 0x02202500 wklReadyCount1 = 0 for every workload
  except wkl1 (the running job). No sign that LR handling is involved.

### Actual chain of the hang
1. At the transition Kernel0 (job wkl1) for the first time in the run puts jump-to-self
   placeholder slots into the FIFO: 7 slots 0x80 apart + 2 (e.g. io 0xd6200..0xd6500, 0xd6b80,
   0xd7100), then the rest of the stream including the label 255 write; put is set past it.
2. Nothing ever overwrites those slots (no SPU DMA/PUTLLC/PUTLLUC writes them), so RSX sits on
   the first slot (get = slot, 0 frames).
3. TexCreateThread took the GPU lwmutex 0x021bdcc8 on purpose (f_00f5b458 -> f_00f63428, before
   calling f_00f5b228) and waits for label 255 while holding it.
4. DrawThread and KeepPresentScreenThread wait for that lwmutex; DrawThread is the thread that posts
   the frame's ring commands, so no new commands reach the SPU.
- SPUJobKickThread (semaphore 0x9600001a) is idle the whole run (no posts at all): unrelated.

### Open question / next step
Who fills the placeholder slots? Not an SPU in our runs. Candidates: ring commands that DrawThread
would post after the lock (then the game relies on an ordering we break: TexCreateThread must not
get the lock between the slot reservation and the fill), or SPURS sub-jobs (workloads 0, 2-5 are
RUNNABLE with ready count 0) that should have been made ready. Next: find which ring command makes
the job reserve slots and which PPU thread posted it (log ring writes from f_00f5b228-like
producers with thread name), or compare with RPCS3.

### Diagnostics
- Temporary: SPU DMA/PUTLLC/PUTLLUC logging of self-jumps in the FIFO ("fifo-slot"); removed.
- rsx::dump() in the watchdog; removed.

## 2026-12-09 (cont.): FIXED - hang entering the first 3D scene (run 20261209-173253)
Answer to the open question: the placeholder slots are filled by **SPURS job-queue jobs**, and two
port bugs stopped them.

### Who fills the slots
- Right before the slots, the render ring carries cmd 0x2b {0x021be800, 0xc, 0x08010000} with a
  payload naming a cellSpursJq job queue (jq 0x36f15480 in the LLE layout; 0x36f1a080 holds its job
  descriptors). For each slot line the render job (Kernel0, pc 0x0b594) writes
  `jump-to-self + record` (record = input ptr, 0x350019xx, sizes) and then pushes a job into that
  queue itself (SPU side: PUTLLC on jq/port 0x36f15480, descriptor at 0x36f1a180 + n*0x100).
  The PPU never pushes; that is why `_cellSpursJobQueuePort2*Push*` never appeared in the logs.
- The job binary is at 0x01b7fc00 (size 0xaca0, loaded to LS 0x7c00). It allocates space in RSX
  local memory through the 0x021be900/980/a00 rings (labels 0x40300870/880/890 mark free space),
  writes index data there and then patches the slot.
- Note: f_00f5ef68 (called by TexCreateThread) does NOT post cmd 13: its loop posts cmd 8
  {8, i, 9, 13}. The earlier "cmd 13" guess was wrong.

### Bug 1: cellSpursJq was HLE stubs
- cellSpursJq.cpp only logged and returned CELL_OK: no queue existed (its memory stayed zero), no
  job-queue workload was added to SPURS, so the pushed jobs never ran.
- Fix: run libspurs_jq natively, like libsre. Module id 0x0050 -> libspurs_jq.sprx /
  "cellSpursJq_Library" (dep 0x000a) in cellSysmodule.cpp. Image prepared by hand:
  decrypted with RPCS3 (`rpcs3.exe --decrypt libspurs_jq.sprx`, 4.93; prx sha256 dfe0a5b8...),
  relocated with tools/prx_reloc.py to base 0x0c800000 (checked: the same script reproduces
  acvd-prep's libpamf.elf byte for byte), put into local/game/BLUS31194/lle (+ manifest line).
  PPU code: `acvd-recomp emit eboot.elf <tmp> --module ... --module libspurs_jq.elf`; copied only
  libspurs_jq_gen_000.cpp, ppu_functab.cpp, gen_info.txt into local/gen/ppu. The other
  ppu_gen_*.cpp were NOT replaced: 11 of them carry hand edits (probes, trophy check bypass in
  ppu_gen_026.cpp), so a full re-emit would drop those.
- After that SPURS shows 6 job-queue workloads (policy module 0x0c807200) and Kernels 1-3 run the
  jobs. acvd-prep (no source in this repo) does not know libspurs_jq: if the lle folder is
  regenerated, redo the steps above.
- libspurs_jq imports cellFiber::cellFiberPpuSelf (0x5d9a7034) to choose fiber vs thread waits;
  it was unknown -> fatal when the game started. New HLE cellFiber.cpp: cellFiberPpuSelf returns 0
  (the game runs no fibers). cellFiberPpuWaitSignal (0x6c164b3b) is only used when Self != 0.

### Bug 2: SPU conditional indirect branch applied E/D even when not taken
- Every job died with "unhandled stop code 0x0 at pc 0x00000" right after writing its index data.
  The job's DMA helper (LS 0x8f50..) saves SPU_RdMachStat, disables interrupts (bid), issues the
  DMA, then restores with `bihz rMask, r2` + E bit, where rMask = all-ones if interrupts were
  OFF. Not taken = keep them off. The interpreter (and the AOT emitter) set int_enabled before
  testing the condition, so a pending interrupt sent the job to LS 0.
- Fix: spu_interp.cpp applies E/D only when the branch is taken (SPU ISA; RPCS3 does the same);
  spurecomp emits `if (take_)` for it. Current local/gen/spu has no conditional E/D branches, so
  it needed no regeneration.

### Result
Repro (save_3d_repro, TESTPILOT, cross/cross/right/cross/cross): loading screen "Basic Guide" ->
Start Game -> World Menu, steady 60 fps, no fatal, no SPU stops.
Still open: the World Menu globe (3D background) is not drawn: only menus and the emblem.

### Diagnostics
- DIAG(slot) in spu_channels.cpp and DIAG(jq) (branch ring + register dump at an unhandled stop)
  in spu.h/spu_interp.cpp/spu_thread.cpp: removed.
- gdb tips: `gdb -batch -p <pid>`; use `hbreak` (software breakpoints give stray SIGTRAPs);
  `handle SIGTRAP nostop noprint nopass`; detaching kills nothing, but killing gdb kills acvd.

## 2026-12-09: open bugs after the 3D-scene fix (reported by the user, World Menu)
1. World map not drawn. The World Menu background should show the world map / globe (the
   tutorial "World Menu Viewpoint" image shows it with the mission icon over Africa). In the
   game only the menus, "Team Information" and the SIGNS emblem are drawn on a dark-blue
   background. Seen in runs 20261209-173253 (TESTPILOT) and on the user's own profile.
2. Workshop: the game crashes (closes) when entering Workshop. Not reproduced yet: get the
   fatal line / crash report from the log of such a run.
3. Sortie: a mission cannot be selected. The user thinks missions are chosen by moving over the
   map (unconfirmed how it should work). Probably tied to bug 1: the mission icons are on the
   map, so with no map there may be nothing to select.
Next step: find why the map's draw calls are missing (render path of the World Menu 3D scene;
compare with the loading screen, which draws fine).

## 2026-12-09/10: Workshop crash (FIXED on entry, run 20261210-075615)
- Repro: World Menu -> Workshop (cross). New thread 'Garage/GarageSelectScene' dies: host access
  violation, guest read at 0 in f_0145a6d0 (Lua lexer). Chain: f_007bb270 (scene script loader)
  -> f_01358ff8 -> f_01357c44 (luaL_loadbuffer, chunk "(compiled)") -> parser.
- The scene's script buffer (vtable 0x01c63e20, made by f_007d2128 on main_thread) has
  data/size = 0, so Lua gets a 1-byte "" buffer and raises
  `[string "(compiled)"]:1: invalid control char near 'char(0)'`; then main_thread gets
  `attempt to call a nil value` (the scene's functions never got defined).
- Real bug: luaD_throw (f_0136bc64) longjmps to L->errorJmp, but this port's generated code had
  no guest setjmp/longjmp support wired in (runtime has it: src/runtime/guest_setjmp.cpp), so
  longjmp just returned and parsing went on with a dead state -> crash.
- ACVD addresses: setjmp 0x0018f708 (stubs 0x01a54c54, 0x01a57e04, 0x01a667e4 branch to it),
  longjmp 0x0018f82c (stubs 0x01a3e084, 0x01a47704, 0x01a57de4, 0x01a643d4).
- Change: emitter accepts several "setjmp" entries (EmitOptions::setjmp_addrs);
  data/ppu_hooks.txt lists them + longjmp. Re-emit: `acvd-recomp emit eboot.elf <tmp> --hooks
  data/ppu_hooks.txt --module ...(11 modules incl. libspurs_jq)`; 48 changed files merged into
  local/gen/ppu (46 copied, ppu_gen_100/251 patched to keep hand edits).
- Verified: with the hooks, `guest longjmp` lines appear and the Lua errors no longer crash
  the Lua state, but main_thread still crashed after the second error (f_0048b978, null object
  from the missing scene script).
- ROOT CAUSE: the Lua scripts live in bind/script.bhd.sdat + script.bdt.sdat (BHF3/BDF3 archive,
  e.g. garage\garageselectscene.lc). They are SDATA (NPD header, flags 0x0100003C: SDAT,
  encrypted block keys, 0x20 metadata before each 0x4000 block). LV2 decrypts them for
  cellFsSdataOpen; our HLE opened them raw, so every scene script lookup found nothing.
- FIX: src/runtime/sdata.{h,cpp} (SDAT decryption, AES via CNG in common/crypto),
  cellFsSdataOpen (and an open with the 8-byte {0x180,0x10} argument) decrypts once into
  <prepared>/sdata/<name>.<size>.dec and opens it with vfs::open_host. cellFsStat still reports
  the encrypted size, as on the console.
- Result: entering Workshop works (menu Assembly/Paint/... shown, no Lua errors, no longjmp).
- NEW (open): entering Assembly -> crash inside the Intel driver (igc64.dll, non-guest thread)
  after ~5 s at 3 fps; working set 2.7 GiB, 335k page faults/s, 76 surfaces created EVERY frame
  (AC model view). Looks like render-target churn / GPU memory exhaustion in our D3D11 backend.
  User note (2026-12-10): the test machine runs on integrated Intel graphics only (discrete GPU
  disabled), so the driver crash may be hardware-specific; the per-frame surface churn is still ours.
- World Menu map still not drawn after the SDATA fix (separate bug).
- gdb: host frames of recompiled code have symbols (f_xxxxxxxx), `bt` works; r[n] in ctx at
  offset 8*n; map host rip -> guest by disassembling acvd.exe near it (movq $lr, 0x400(%rsi)).

### Reference: expected Sortie "Select Mission" screen (user screenshot of in-game manual, 2026-12-10)
- Full-screen world map (satellite style) with area list on the left (thumbnails), mission icons
  on the map ("NEW"/"NEXT" tags), a popup with mission name/difficulty/enemy info.
- Controls: L stick picks an area, then L stick moves a cursor over the map to pick a mission.
  Triangle/Square zoom. Story missions: black-white icon = main story; crown = all subquests done.
- So bugs "World Menu map not drawn" and "Sortie: can't pick a mission" are likely the same
  issue: the map layer (and its mission icons) is not rendered/created.

## 2026-12-10: discrete GPU + Workshop rendering (run 20261210-081741)
- The port created its D3D11 device on the default adapter = Intel iGPU on this laptop (RTX 4050
  present). Now picks DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE (falls back to default on failure).
  Log: "D3D11 device on 'NVIDIA GeForce RTX 4050 Laptop GPU' (5920 MB VRAM)".
- On the RTX the problem is the same, so it is OURS, not the iGPU:
  * entering Workshop (garage view with AC model): ~1 fps. Per frame "methods ~1300 ms" on the
    FIFO thread, 74 surfaces created every frame, 350 draws / 231k vertices.
  * 2 fragment programs fail HLSL compile: X3504 array index out of bounds (lines 540/543).
  * ~25 s later: access violation in d3d11.dll (read at -1) on thread 14364, the thread that
    also logs "pixel count report" and control shots (not the rsx-submit thread) -> suspect
    D3D11 immediate context used from two threads (occlusion query readback?). Same pattern as
    the earlier igc64.dll crash on the Intel GPU.
- FIXED (run after 20261210-081741): the d3d11.dll crash was a use-after-free in
  bind_targets. In the garage the game binds color A and the zeta buffer at the same address
  (local 0x01170000, 1280x1280, shadow map). get_surface for the depth found the color surface,
  "recreated" it (destroy + delete) -> t.color[0] dangling -> OMSetRenderTargets with a released
  RTV on rsx-submit (submit.cpp:221). Now only the half the pass writes is bound (depth when the
  color target is masked off / depth-only clear, else color). Surfaces created per frame in the
  garage: 74 -> 4. Workshop and Assembly stay up (80+ s), no crash.
- Still open: garage/Assembly ~2 fps (FIFO "methods" ~500-1300 ms per frame), AC model not shown
  in ASSEMBLY VIEW, 2 fragment programs fail HLSL compile (X3504 array index out of bounds).

## 2026-12-10: stability crawl (RTX 4050, runs 20261210-090434 .. 092426)
- Workshop submenus: Paint, Name AC, AC Data, Shop, AC Test, Workshop Cust., Settings all open
  and close without crash (presses must be held ~700 ms at 2 fps).
- Intermittent fatal once, leaving Shop back to the garage: "RSX FIFO fetch from unmapped io
  offset 0xa3ed5d3c". FIFO was spinning on a jump-to-self placeholder at io 0x35000
  (ea 0x38735000) when that word became garbage. gdb watch: an SPU job on
  DLSpursManagerCellSpursKernel0 DMA-PUTs 7168 bytes of float data over io 0x35000 -> the game
  reuses that memory believing the RSX is past it while our FIFO still sits there. Not
  reproduced on the second try. Suspect: how the game learns RSX progress (get/ref/labels) vs our
  FIFO position. OPEN.
- GAMEPLAY REACHED via Workshop > AC Test > Start Test (no map needed): 'Ac4SortieScene' loads,
  HUD + level shown, no crash for 2+ min. But 0.2 fps: FIFO "methods" 4.8 s per frame (1436
  draws, everything else ~0). Picture washed out / geometry partly missing.
  Lead: FIFO time spent in methods = spinning on SPU-filled slots; SPU jobs run through
  rt::spu::interpret (seen in gdb backtrace) -> check SPU AOT coverage (tools/spu_aot.ps1,
  --spu-collect) for the libspurs_jq / render jobs.

## 2026-12-10: SPU AOT coverage -> big FPS gain (runs 20261210-094559, 100436)
- The SPURS kernels (DLSpursManagerCellSpursKernel0-3) ran render/job code in the interpreter
  ("runs code without a compiled version" from 0x00a00, 0x05f98, 0x09c74, 0x05f68).
- Two --spu-collect passes (menus + garage; then AC Test sortie): local/spu_cache 1794 -> 4010
  records, tools/spu_aot.ps1 -> local/gen/spu (54 files). No "without a compiled version" warning
  left on the route.
- Garage/Workshop: ~2 fps -> 30 fps. AC Test sortie: 0.2 fps -> ~6 fps; picture no longer
  washed out (it was a symptom of the slowness). Sortie frame (~165 ms): FIFO idle 50 ms,
  methods 108 ms -> next: find what the remaining "methods" time is (SPU slot waits vs our method
  handling), and why the game gives 30 fps (not 60) in the garage.
- Collection runs are slow and hit the intermittent "RSX FIFO fetch from unmapped io offset"
  once more (run with --spu-collect): the race gets likelier when RSX lags behind.
- Note: local/spu_cache and local/gen/spu are not in git; rerun the collection after SPU changes.

## 2026-12-10: sortie profile and SPU dispatch cost (run after 100436)
- Per-thread CPU in the AC Test sortie: the 4 DLSpursManagerCellSpursKernel threads 100% each,
  rsx-fifo 78% (spinning on SPU-filled jump-to-self slots), PPU threads <10%. The game is
  SPU-bound in our runtime.
- 100 SPU stack samples: ~20% in the dispatcher (lookup: unordered_map find + memcmp chunk
  revalidation). Cause: any write into a line that held validated code bumped code_gen and
  forced a full revalidation of every chunk; SPURS jobs DMA code/data into LS all the time.
- FIX: per-128-byte-line write sequence numbers (Thread::line_seq/write_seq). A cached chunk
  none of whose lines was written since its validation is confirmed without memcmp. Code-line
  marks are no longer cleared. Sortie 5.5 -> 6.5 fps, picture unchanged.
- Tried and reverted: refreshing last_exec_time_us every 256 chunks instead of every chunk
  (no measurable change).
- Next big lever: SPU codegen keeps every GPR in memory (g = t.gpr, -fno-strict-aliasing, LS
  stores may alias) -> no register allocation inside chunks. Copying used GPRs into a local
  array at chunk entry (constant indices -> SROA to registers) and back at exits/calls could
  give a multiple; needs care at channel ops / stops / interrupts that read t.gpr.
- FIX: CFLTS/CFLTU/CSFLT/CUFLT called std::ldexp (a libm call) for the scale on every use; 14%
  of SPURS kernel samples were in ldexp. Replaced with a power of two built from its bits
  (spu::ops::pow2), which folds to a constant in recompiled code. Sortie 6.5 -> 10.2 fps.
- Tried and dropped: recompiled chunks working on local register copies (load used GPRs at
  entry, store at a shared exit block). Measured 9.0 fps with it vs 10.2 without: chunks are
  short, so the copies cost more than the register allocation gains.
- SPU kernel time after this: ~50% in chunk code, ~20% in channel reads/writes, rest dispatcher.

## 2026-12-10: fragment programs with more than 256 inline constants
- The two "X3504 array index out of bounds" fragment programs (garage, ~200 s into the route)
  are large cube-map programs with 392 and 854 inline constants; FpConst held fc[256].
  FIX: kFpConstSlots = 1024 (fp_hlsl.h) for the HLSL cbuffer, the D3D buffer and the upload;
  the translator fails cleanly above it. Also sized Regs.r/h to cover the exported registers
  (MRT outputs, depth) the program may not write. No shader failures left on the route.
- Not the cause of the missing objects: the garage AC model and the sortie map (mountains,
  containers, trains on the preview) are still not drawn; sortie shows flat ground and
  black-striped building fragments.
- SPU channel samples (sortie): channel 0 (SPU_RdEventStat) waits are real idle of the SPURS
  kernels; MFC parameter writes (ch 16-22) spend ~7% in diagnostic atomic counters (ch_stat).

## 2026-12-10: why the scene objects are missing (garage AC model, sortie map)
Tools: a one-frame dump (draw list with targets/state, clears, FIFO jumps, methods after the
G-buffer clear, SPU DMA from RSX local memory, NV0039/NV3089 copies, render-target PNGs);
kept as local/diag/frame_dump.patch (git apply; trigger: create local/testuser/dumpframe).
- Garage frame: clear, 29 shadow-map draws (1280x1280 depth at local 0x1170000, includes the
  15422-vertex AC mesh), clear of the G-buffer (color 0x2c50000 + depth 0xdd0000, mask f1),
  then NO draws into it; ~120 blended light/effect draws into 0xa30000; 12 opaque draws into
  the fp16 HDR target 0x1ee0000 (black afterwards); bloom/tonemap chain; UI.
- Between the G-buffer clear and the next draw the FIFO runs ~65 KiB of SPU-built command
  blocks (chains of short forward jumps). They hold state, constants, textures and vertex
  arrays, but every draw is replaced by NO_OPERATION (0x0100) headers whose arguments are the
  index pairs (ARRAY_ELEMENT16-style) and SET_BEGIN_END appears as a 1-word NOP: the SPU
  culling job decided every object is invisible. Shadow casters are not culled.
- Same with --spu-interp (not a recompiler bug: shared SPU semantics, inputs, or game state).
- Not the cause: pixel-count reports (one per frame, the sun glare; modelled), zcull reports
  (none), conditional rendering (none), RSX copies to main memory (none in the frame), SPU
  reads of RSX local memory (only small command-block traffic, no depth reads).
- Next: find the SPU culling job (who writes the 0x0100 headers) and what it tests: frustum
  planes / bounding volumes (float semantics: SPU has no Inf/NaN, frest/frsqest estimates),
  or visibility data produced elsewhere. Compare its inputs with expected camera values.

## 2026-12-10: FIX for the missing objects: SPU float semantics (no Inf/NaN)
- The culling job (SPURS kernels, LS code around 0xc5c0..0xd700 when dumped) tests each
  triangle (loop 0xc960..0xcba4: snap to integer coords with cflts, area sign with fcgt,
  degenerate/equal-vertex compares, gb of the reject masks). The reject mask came from
  `fnms r90 = r3 - r8*r70` with r70 = 0xffffffff and r8 = 0: on the SPU 0xffffffff is an
  ordinary huge negative number, so 0*r70 = 0 and r90 = r3; on SSE it is NaN, so r90 was
  NaN (all bits set) and every triangle was rejected. Shadow casters use another path.
- FIX (spu_ops.h): single-precision FA/FS/FM/FMA/FMS/FNMS keep the SSE result unless an
  input or the result has exponent 255; those lanes are redone in double from the SPU
  encoding (exponent 255 is a number, denormals are zero) and saturate to +/-0x7fffffff.
  FCEQ/FCGT/FCMEQ/FCMGT compare integer keys (magnitude, denormals as zero) instead of SSE
  float compares. Garage AC model, floor, fences, the World Menu map and the sortie map
  (mountains, buildings, containers, trucks) are drawn now.
- Exposed next: with real draws the SPU command blocks are larger and the RSX crashed within
  seconds ("unknown FIFO command" with index data, then "fetch from unmapped io"). The RSX
  waits on a jump-to-self that a job's DMA put overwrites with a new block; our put was one
  memcpy from the start, so the RSX saw the new first command while the rest of the block
  was still being copied (SPU thread preempted). FIX (spu_channels.cpp dma): a put copies
  bytes 16.. first, then a release fence, then the first quadword. No FIFO errors since.
  Probably also the old intermittent "RSX FIFO fetch from unmapped io offset" crash.
- Still open: the player's AC is a black silhouette (lighting/material, not culling).
- Diagnostics kept: local/diag/spu_cull_trace.patch (interpreter hooks: triangle test
  registers, allocator/emit calls), local/diag/spu_dma_nopdraw_and_put.patch.
- Clean build: garage ~27 fps, sortie ~5 fps (was 10 with the scene culled away; the FIFO
  thread now spends ~108 ms per frame in methods: the next FPS target).

## 2026-12-10: mouse look; sortie speed with the scene drawn
- Mouse: raw movement was collected (input.cpp) but nothing passed it to the pad. bindings::sample
  now deflects the right stick by the mouse speed since the game's last read (full deflection at
  1500 counts/s x sensitivity, 0.2 minimum against the dead zone; invert settings apply; keys
  bound to the right stick win). The user confirmed the camera turns with the mouse.
- FIFO: SPU jobs put command blocks over a jump-to-self; the FIFO spun on that jump at full speed
  and read QueryPerformanceCounter per jump for the flow history (half the FIFO thread's samples,
  shown as "methods"). FIX: wait like an empty FIFO (pause, then renderer_idle + 20 us sleeps),
  flow timestamps from rdtsc. Sortie 5.1 -> 7.7 fps; machine CPU 80% -> 50%.
- Now: the FIFO idles ~95 ms per frame waiting for the SPU jobs; the four SPURS kernel threads are
  at 100% each (one host core each; the game decides how many). Tried: plain stores instead of
  locked adds for the channel statistics (no change, reverted).
- SPU kernel samples (132): ~55% recompiled chunks, ~10% dispatcher lookup/unchanged_since, ~5%
  xf_slow (the culling loop's fnms with 0xffffffff runs it per triangle), ~5% system_time_us per
  dispatch, the rest channels/DMA/atomics. Next gains need SPU codegen work: chunk chaining
  (direct jumps between chunks without lookup), a cheaper exponent-255 path, fewer clock reads.
- Tried and dropped: chunk-to-chunk dispatch (a fast loop in rt::spu::interpret running the next
  chunk straight from the dispatch cache while no stop/interrupt is pending, no clock read or
  locked add per chunk). A/B in sortie under the same machine load: 6.3 vs 6.2 fps. The SPU
  dispatch overhead seen in samples is not what bounds the frame.
- Run-to-run noise is large: the same build gave 7.7 fps (machine CPU 50%) and 6.2 fps (machine
  CPU 70%, other processes busy). Compare builds back to back only.
- SPU kernel samples are ~94% executing, but part of that is the SPURS kernels polling (mfc_atomic,
  LineLock, getllar/putllc loops); no thread but the four kernels is saturated (FIFO ~35%, busiest
  PPU thread ~35% of a core). The frame is likely bound by a wait chain between PPU, SPU jobs and
  the RSX, not by raw SPU speed. Next: measure per frame who waits on whom (PPU waits on SPURS
  job completion / event queues / lwcond, their wake-up latency, the order jobs are submitted).

### Sortie wait chain measured (2026-12-11)

- Per-PPU-thread wait accounting (patch kept in local/diag/ppu_wait_accounting.patch; it wraps
  lv2 `wait_us` and `sys_timer_usleep`): in sortie every PPU thread is blocked 90–100% of the time.
  main_thread sits in sys_cond_wait ~81 ms at ~11/s, DrawThread in sys_event_queue_receive
  ~165 ms per wait (once per frame), and the worker threads (RAYCAST, AI and PATH, CollisionSystem,
  ActivateGraphics, SmallJobRunner) in sys_semaphore_wait. The PPU is not the bottleneck; it
  waits for SPURS.
- SPURS with 5 SPUs instead of 4 (experiment: nSpus raised in _cellSpursAttributeInitialize):
  6.5 fps vs 6.3 with 4, back to back. More SPU throughput does not help: the chain is serial.
- Per-SPU-thread gdb samples (40 rounds): three kernels spread over kernel code and many jobs;
  one kernel spends ~2/3 of its samples in a job at LS 0x13138..0x13368. That code is a lock-line
  loop: GETLLAR 0x80 bytes into LS 0x80, test a byte at 0x93, PUTLLC (cmd 0xb4), repeat. One job
  spins on a sync word in main memory (a mutex/semaphore/barrier), so one SPU is busy waiting
  while the others finish their work. That is the likely serial point of the frame.
- Next: log the EA that loop polls (ch17/ch18 for cmd 0xd0 at pc 0x131d4) and who writes that
  line (PPU, another SPU job, or the RSX through a semaphore release), and how late it comes.

### The line the SPU job spins on: a 43-job fork/join (2026-12-11)

- Polled lines counted per (pc, line) (patch: local/diag/spu_llpoll_watch.patch; with
  ACVD_WATCH_LINE=<hex> it also records every PUTLLC and every GETLLAR that sees a change).
  Line 0x36f1a080 (same address every run) is read ~900k times/s from pc 13278, 131d4, 13b64.
- Layout seen: +0x00 u32 completed count; +0x10/+0x12 u16 issued counts; +0x16 byte lock/busy
  flag; +0x08/+0x20 pointer 0x36f15480 (a second line polled by the kernels), +0x18 0x36f1a180.
- Protocol: SPU0 (kernel 0) resets the counts, raises the issued count 0 -> 0x2b (43 items, one
  every ~30 us, 1-2 ms for all), and then sets/clears the byte at +0x16 in a tight loop (~1 us per
  round) until the completed count reaches 43. SPU1-3 take the items and raise the completed
  count (~14 each per batch, ~200 us of work per item). SPU0 never runs an item itself.
- Batches run back to back: ~3 ms each (one stall of 16 ms in 1.26 s), ~256 batches/s, not tied to
  the frame. Nobody outside the SPUs (PPU, RSX) writes the line: the release is the last worker
  finishing. Nothing on our side is late; the wait is worker job time plus SPU0 spinning.
- With 5 SPUs the frame rate did not change, so this chain alone is not what bounds the frame, or
  the fifth SPU was not added to it. Next candidates: what these 43-item batches are (the second
  line 0x36f15480 and the job code they run), and whether the RSX FIFO's ~115 ms idle per frame
  waits for command blocks those batches produce.

### Who the RSX waits for in a sortie (2026-12-11)

- FIFO idle split, and for each jump-to-self wait the SPU put that ended it (patch with the
  attribution and the wake-on-put attempt: local/diag/fifo_wait_attribution_and_wake_on_put.patch):
  per second ~220 ms empty FIFO (get == put, ~270 waits: the PPU has not flushed) and ~500 ms on
  jumps to themselves (~920 waits, ~540 us each). The blocks come from SPURS kernels 1-3, job code
  at LS pc 097e8 and 35ee8, the same three SPUs that run the 43-item batches (kernel 0 only
  hands out and spins). Kernel 0 never writes a block.
- Of the ~540 us, ~390 us was the FIFO noticing late (64 pauses, then sleep_us(20), which sleeps
  ~0.4 ms). Tried: the SPU put wakes the FIFO (WaitOnAddress / WakeByAddressSingle on a counter,
  the awaited EA published before re-reading the word). Noticed in 16 us, but the FIFO then just
  waits on the next block: ~2100 shorter waits per second, the same total, 6.5-6.8 fps vs 7.1-7.3
  (noise; machine busier). Reverted: no gain. Worth re-applying once the SPUs produce faster.
- So the frame is bound by how fast SPU1-3 run the command-block jobs (~200 us per item), plus
  ~220 ms/s where the PPU has not put anything (who and why is still open).

### SPU job code cost and the frame timeline (2026-12-11)

- Build: generated SPU code is -O2 -march=haswell (AVX2, FMA); ops are SSE/AVX intrinsics on
  v128 (vector, not scalar loops), except a few (MPYA etc.) written as 4-lane loops.
- SPU samples in sortie (60 gdb rounds, 251 SPU samples): ~46% inside chunk code, spread thin
  over many chunks (no single hot spot; chunks are 20-50 KB of x86 each). Outside the chunks:
  ~9% the dispatcher's own bookkeeping (interpret() calls system_time_us() -> QPC and a locked
  total_inst_count add on every chunk dispatch, only for the watchdog), ~6% lookup /
  unchanged_since (job code changes every job), ~6% float fix-up slow path (xf_slow/xf_dec/
  xf_enc: an input or result lane with exponent 255, scalar double per lane), ~8% write_channel
  (locked ch_stat add, ch mutexes), the rest waits on channels.
- Codegen: GPRs live in t.gpr (g = t.gpr). An LS store (vpshufb + store + code_lines bit test)
  may alias them for the compiler, so GPRs are reloaded from memory after every STQ* and every
  write to g[] is a store. ~10 x86 instructions per STQD.
- Frame timeline (patch local/diag/frame_timeline.patch, ACVD_FRAMELOG=<s>): per frame (~130 ms)
  DrawThread waits ~125-135 ms in sys_event_queue_receive for an event sent by SPU 0x2000000
  (kernel 0, sys_spu_thread_send_event); within ~1 ms main_thread flips. The PPU works ~5-10 ms
  per frame. The FIFO PUT is written by SPURS kernel 0 itself (DMA put of 4 bytes to 0x40100040,
  job pc 03a7c / 0323c / 0429c), ~700 times in 1.5 s. So the "empty FIFO" time (~220 ms/s) is
  also the SPU pipeline: nothing waits on the PPU. The frame is the SPU pipeline end to end.

### SPU speed-ups A / B / C, measured (2026-12-11)

Method: sortie, same spot, FPS averaged 75..115 s after Ac4SortieScene starts; two builds run
alternately (base, X, base, X, ...) so the background load hits both. The load from other
programs explains most of the spread (~-0.07 fps per % of machine CPU they take; 5% -> ~7.9 fps,
25% -> ~6.2 fps), so close other programs first. Tools: local/diag/perf_tools (measure_ab.ps1
copies local\build\release\acvd_<name>.exe over acvd.exe; crawl.ps1 + save_3d_repro reach the
sortie; measure_results.txt has every run).

- A (local/diag/A_bookkeeping.patch): the dispatcher's per-chunk QueryPerformanceCounter and
  locked total_inst_count add, and the locked ch_stat adds, made plain / once per 1024 runs.
  Alternating 3 pairs: base 7.03 (6.58, 7.28, 7.24), A 7.47 (7.91, 7.61, 6.88) = +6.3%; adjusted
  for the background load +3.9% +- 1.8% (1 sigma). Below the 5-10% noise band: reverted. Real but
  small; candidate to re-apply together with other changes.
- B (local/diag/B_restrict_gpr.patch, spurecomp + a text conversion of local/gen/spu): chunk body
  takes ppu::v128* __restrict g as a parameter. Audit first: nothing but the chunk touches
  t.gpr while it runs (prepare_start before start, interpret_block from the dispatcher only;
  the runtime calls made from chunks read/write no GPR). Result: the generated x86 is the same
  (hot chunk: loads 962 -> 959, stores 1368 -> 1367). Aliasing is not why GPRs go through memory:
  LLVM does not promote memory behind a pointer to registers across the chunk's many labels at
  all. Not built or measured (identical code); reverted. What would work (B'): copy the used
  GPRs into local v128 variables at chunk entry and write the changed ones back at every exit
  (SPU_EXIT, return false paths); SROA then keeps them in registers. Bigger, riskier change.
- C (local/diag/C_xf_slow_avx2.patch; test local/diag/perf_tools/xf_test.cpp): the float fix-up
  slow path for all four lanes at once in AVX2 doubles. Bit-identical to the per-lane version on
  24M cases (6 ops x 4M: random, exponent 255 / NaN / Inf patterns, denormals, +-0, near
  overflow and underflow) under the SPU MXCSR (FTZ, DAZ, RZ). Slow path alone 118 -> 104 cycles
  per call: little to gain. Alternating measurement stopped after 2.5 pairs: base 6.59, 6.34,
  6.74 (mean 6.56), C 7.04, 6.59 (mean 6.82, +4%): not conclusive. Measured again with 3 fresh
  alternating pairs (other programs closed): base 7.03 (7.20, 7.19, 6.69), C 7.02 (7.18, 6.93,
  6.96). No gain: dropped (patch kept).

### A re-applied, B' measured (2026-12-11)
- A is committed (8cf9805) at the user's request: small but real, and the clock read / locked
  adds were diagnostics only. It is the new baseline.
- B' (branch perf/spu-gpr-locals, commit aaa5180; local/diag/Bprime_gpr_locals.patch): spurecomp
  emits `ppu::v128 g[128]` local to the chunk, copies in every register named by any field of
  the chunk's instructions, writes back the rt / rrr_t ones at a single exit label (SPU_EXIT is
  now a goto). The regenerated code with the old spurecomp is byte-identical to local/gen/spu,
  so the generator is the only source. Checked before measuring: World Menu map, Workshop and the
  test arena load and draw, no fatal, no SPU stop; audio 0 underruns (late/missed periods only
  during loading, as in base runs).
- Codegen (hot chunk eb47f3c968db2768): instructions 10863 -> 10641, but memory operands
  4284 -> 6126; operands on rsp/rbp 1826 -> 5149. The array does not become registers: a chunk
  has far more live values than 16 ymm registers, so clang keeps the copy on the stack and adds
  the entry/exit copies (2957 copy-ins in one unit of 47 chunks).
- Test arena (Workshop > AC Test > Start Test), 3 alternating pairs, other programs 2.7-4.6% CPU:
  A 8.74 (8.89, 8.46, 8.86), B' 8.58 (8.28, 8.80, 8.68) = -1.8%. Criterion was >= +8%: dropped.
  The branch is kept as a record, not merged; local/gen/spu is back to the main-line generator.
- Lesson: per-register memory traffic is not fixed by moving the array. It needs per-instruction
  values with liveness in spurecomp (emit SSA temporaries, store only what is live at an exit),
  which is a generator rewrite, not a tweak.

## Remaining problems, by priority (2026-12-11)
1. Combat speed: test arena ~8.7 fps (target 30). The frame is the SPU pipeline end to end (four
   SPURS kernels at 100% of a core each; kernel 0 hands out work and writes the RSX put; the PPU
   idles ~120 ms per frame). Tried and dropped: chunk chaining, restrict, registers in locals,
   AVX2 float slow path. What is left needs bigger work: liveness-based SPU codegen (see above),
   or cheaper waiting in kernel 0's lock-line spin. Highest priority: the game is not playable.
2. Black AC: FIXED in the garage (6bc523d), STILL BLACK in the test arena and in mission 01 (seen
   2026-12-11 after the fix). In combat the AC samples other cube maps: 128x128 DXT1 (0x86) cubes
   at 0x3c87280 / 0x6ea6580 that are not render targets ("surface none" in the cube log), i.e.
   uploaded from guest memory. Next: probe fp 0x03b33f01 in the arena the same way (cube sample
   alpha 0?), and check DXT cube conversion (6 faces, block alignment of the small levels).
2a. FIXED (19670e2): the game quit after a mission / the AC test (FMOD heap panic, below).
2b. Textures sometimes disappear (user report 2026-12-11: in the arena, parts of objects or whole
   objects; not seen in my arena captures: static view stable, turning and moving looked whole). Suspects:
   texture cache eviction / surface trimming (surface_trim, 60 s unused), dynamic texture updates,
   DXT aliasing of rendered surfaces. Ask the user where it happens; then a frame dump there.
3. Launcher / Prepare files must import /dev_flash/sys/external/flashMP3.pic next to
   flashATRAC.pic. Without it FMOD init fails and the game stops before the tutorial question.
   Affects every new install; only the test profile has the file.
4. FIXED (1b25a7f, see below): a Sortie mission could not be picked with the keyboard (and W/A/S/D
   did not move the AC in missions).
5. Assembly view: the AC model was missing and the Intel iGPU driver crashed there (surfaces per
   frame 74 -> 4 since). Recheck on the user's integrated GPU; the RTX 4050 runs are fine.
6. Intermittent "RSX FIFO fetch from unmapped io offset": not seen since the DMA put ordering fix
   (2026-12-10). Watch for it; reopen with the jump-to-self overwrite as the first suspect.
7. DONE (a90f2ce..e20072d, 2026-12-11): the user's uncommitted changes were committed in four
   groups (sound, OSK, tracing only with --trace-hle, the ACVD_CTRL test driver). The one-off
   analysis scripts and patches from the repo root are in local/diag/root_scripts.

## 2026-12-11: keyboard stick, black AC fixed; how to raise the frame rate
### Mission map cursor and movement (1b25a7f)
- W/A/S/D are both MOVE (left stick, [keyboard]) and the menu d-pad ([menu]); menu keys took
  precedence, so the keyboard never deflected the left stick: the Sortie map cursor (left stick
  only) did not move and W did not move the AC in missions (checked with a temporary ctl
  keydown/keyup command, removed; local/diag/ctl_keydown_keyup.diff).
- First try: stick and d-pad together -> menus moved two steps per press. Kept: keys bound to a
  stick direction drive only the stick (menus accept it, one step per press); arrows stay d-pad.
- Checked: World Menu one step per press, area list, cursor onto mission 01 "Dirty Worker",
  briefing OK/Cancel, the mission starts, W moves the AC (954 m -> 841 m to the target).
### Black AC (6bc523d)
- Frame structure (frame dump, local/diag/frame_dump.patch): light pre-pass. Normals into the
  G-buffer, ~120 light quads into 0xa30000 (the AC is lit there), then the material pass into the
  fp16 target 0x1ee0000, where the AC turned black; fence and ground with the same pass were fine.
- Shader probe (temporary: stripes of intermediate values in program 0x03b33f01;
  local/diag/fp_probe_cube_log_frame_dump.patch): the output was large and negative; traced back
  to h5 = cube / cube.alpha with the cube sample (tex8, lod ~5) all zero: 0/0 = NaN, and the
  half-precision clamp turns NaN into -65504 on D3D.
- The cube maps (128x128 fp16 0x9a and ARGB8 0x85, mips 5) are rendered by the game: every face
  and level is a render target at the layout's address. texture_surface bound the first face's
  2D surface as the cube; a 2D view in a cube slot reads zeros.
- FIX: such cubes are assembled from the face surfaces (all 30 levels found for the ARGB8 cube;
  the fp16 one has level 0 of each face, the rest generated) and re-copied when a face is
  rendered again. Garage and arena show the AC with paint, metal and reflections.
- The user once saw the AC drawn right in an earlier run: plausible when the face surface had
  been trimmed and the texture read guest memory instead.
### How to raise the frame rate (proposals, not done)
Facts: arena ~8.7 fps, ~115-130 ms per frame, all SPU pipeline (4 SPURS kernels at 100% of a host
thread each; kernel 0 spins on a lock line handing out batches; PPU idle ~120 ms/frame; FIFO idle
~93 ms/frame). The CPU is a Core 5 210H: 4 P-cores with HT (8 threads) + 4 E-cores.
1. Thread placement (small, first): the four kernel threads may land on E-cores or share a P-core
   with HT. Put them on separate P-cores (SetThreadSelectedCpuSets), no power throttling
   (ThreadPowerThrottling off), other threads elsewhere. Measure per-thread core first (ETW or
   GetCurrentProcessorNumber sampling). Expected: large if they sit on E-cores today.
2. Kernel 0's lock-line spin (medium): it burns a P-core polling GETLLAR on 0x36f1a080. Detect a
   getllar loop on an unchanged line and wait for a write to it (WaitOnAddress / short pause)
   instead; frees a core for workers and the HT sibling.
3. Profile-guided optimisation of the generated SPU code and the runtime (small-medium): clang
   -fprofile-generate run in the arena, then -fprofile-use; branchy chunk code usually gains 5-15%.
4. Liveness-based SPU codegen (large): spurecomp keeps every SPU register in memory (B' showed
   moving the array does not help); emit per-instruction values and store only registers live at
   exits. Chunk code is ~46% of SPU time; 15-30% of that could go.
5. Smaller: write_channel / MFC command path (~8%), xf slow path (~6%, culling fnms with
   0xffffffff runs it per triangle: a cheaper exponent-255 test).

## 2026-12-11: mouse fire; Verdict Day controls (d493652)
- The keyboard defaults were For Answer's layout (Mouse1 Square, Mouse2 Cross, Space L2, Shift R2,
  Ctrl Triangle). In Verdict Day (Workshop > Settings > Controls, read from the game's screen):
  L1 boost on/off, Cross jump / boost drive, Square high boost / boost charge, L3 glide boost,
  R2 / L2 use right / left arm unit (scan mode: scan / spot), R1 shoulder unit, Circle recon unit,
  R3 change mode (scan), Triangle bay shift / ultimate weapon, D-pad down purge arm unit, left
  buzzer, right text chat. So a right click jumped and a left click high-boosted.
- New defaults: clicks L2 / R2, E R1, C Triangle, Q L1, Space Cross, Shift Square, Ctrl and
  middle click L3, F Circle, V R3. Files still at the For Answer defaults migrate (the test
  profile did: "keyboard bindings were the earlier defaults"). PC SETTINGS names follow VD.
- Even with R2 pressed, the arm units did not fire (ammo 420 / 90 unchanged, arena and mission
  01). The game calls cellPadSetPortSetting(port, 0x6: PRESS_ON | SENSOR_ON) and reads the
  triggers' pressure; the HLE ignored the call, so the data stayed 8 halfwords (digital only)
  and L2 / R2 read 0. Honouring it: right arm 420 -> 415, left 90 -> 88, tracers visible. This
  also affected a real controller.
- Checked with temporary ctl commands mousedown/mouseup and keydown/keyup (removed;
  local/diag/ctl_mouse_key_and_portsetting.diff).

## 2026-12-11: game quits after a mission / the AC test (19670e2)
- The user's runs 20261211-164541 (mission) and -152758 (AC test quit) and 20261210-195913 ended
  in "[Dantelion2 Panic] MOFmodCallback.cpp(800)": FMOD alloc of sample data (type 0x400004)
  failed in heap 4124 (allocSize 29432 / 96824, FreeSize ~480 KB, MaxFree 27904 / 16096), then
  the game's intentional crash. Reproduced: Workshop > AC Test > Start, SELECT, Quit, OK.
- Not the audio dropouts (my repro had none). Traced the game's FMOD memory callbacks
  (alloc 0x015054c0, realloc 0x01505130, free 0x01504f80, called through function pointers):
  frees run on MOMainThread (polls every 16.7 ms), loads on the scene thread. Entering the
  sortie the frees happened to come first; leaving it, main_thread allocated the menu banks
  within 9 ms, with the sortie's 4.6 MB still live (~10 MB live at the failure): heap full.
- A 200 ms wait before the first allocation proved it (548 frees instead of 158, no panic). Kept
  as src/runtime/fmod_memory.cpp: the first sample-data allocation after 2 s without any waits
  for releases (200 ms, longer while frees continue, at most 1 s). AC test quit twice: fine.
- Watch: a sample allocation in the middle of a mission after a quiet spell would also wait
  200 ms (none seen in the traces: allocations come in bursts at scene loads).

## 2026-12-11: objects vanishing in combat (roadmap step 1)
- After every pixel count report (GET_REPORT type 1, ~130 per frame in the arena) the game
  releases label 0x520 through NV406E_SEMAPHORE_RELEASE, 3 methods later, with a growing fence
  value; its PPU code polls the label and reads the report. zpass_report wrote the count only at
  the frame end, so the game read the previous count for that address (0 for a new one) and
  culled visible objects for a frame. OveredV (ACV) found the same (patches 0042/0045).
- Fix (renderer.cpp "Pixel counts", submit.cpp set_idle_poll, rsx_methods.cpp): a label
  released right after a report, with no draw between, is learned ("label at 0x40300520 is
  released after pixel count reports" in the log); its releases are held until the counts of
  every earlier report are in guest memory. The submission thread polls the queries in report
  order after each chunk and about every 1 ms while idle; semaphore_acquire flushes the recorder
  before it waits; a label held 200 ms is released without the counts (a warning, once).
  Only learned labels are held: holding every label stalled ACV's combat for ~150 ms.
- The user confirmed: objects no longer vanish. Sound (no underruns, mission audio at -7.6 dBFS
  peak), the menus and the sortie load are fine. FPS within the noise: notes/perf-roadmap.md.

## 2026-12-12: kernel 0 waits on the job queue reading only (roadmap step 2)
- Counted the atomics on the job queue line 0x36f1a080 (temporary diagnostic, removed): in 5 s
  SPURS kernel 0 called cellSpursJobQueuePort2TrySync (LS 0x13360, from 0xb84c; it sets
  il $4, 0 and branches to the lock-and-call helper at 0x13138) ~3M times: GETLLAR at 131d4,
  PUTLLC setting the lock byte +0x16 at 13224, GETLLAR 13278, PUTLLC clearing it at 132e0, a
  GETLLAR at 13b64. Only ~2000 of those found the jobs done. SPU1-3's PUTLLCs on the finished
  count (+0x00, pc 03448) failed 25-30% of the time: our PUTLLC compares the whole line with the
  reservation, and kernel 0 changed it ~1.2M times/s. PushJob2 is at 0x13110 (from 0xb81c,
  0xb890), ~17k/s.
- The library code is OveredV's (ACV) at +0x180: TrySync 0x131E0 there, PushJob2 0x12F90.
- Fix (spu_interp.cpp, "job queue TrySync"): when an SPU enters 0x13360 and the code there and at
  0x13138 matches, the dispatcher reads the header (+0x00 flag and finished count, +0x10 count
  waited for, +0x16 lock) and while the call would return EAGAIN waits with pause / yield, up to
  ~0.2 ms or a new event, reading only; then the game's TrySync runs unchanged (so a wrong guess
  only costs time). TrySync calls ~500/s instead of ~600k/s.
- Arena: +7.1% raw, +4.4% +- 1.4% adjusted for background load (notes/perf-roadmap.md). Sound
  (no underruns), menus and the sortie load are fine.

## 2026-12-12: what an SPU job costs (roadmap step 3)
- Temporary profiler (local/diag/step3_spu_time_profiler.patch, removed): rdtsc around every
  chunk run (by 4 KiB LS page of the chunk's entry, channel time subtracted) and every channel
  read / write (by channel), successful PUTLLCs on the job queue line; logged per SPU thread
  every 5 s. Arena, run 20261212-083312, 7.4 fps with the profiler (rdtsc per chunk and channel).
- Each worker (kernels 1-3), per 5 s: chunks 3420 ms, channels 1270 ms (of them RdEventStat,
  blocked waiting for work, ~1010 ms; MFC commands 150 ms; the rest ~110 ms), dispatcher and
  lookup ~300 ms. ~24.5k successful PUTLLCs on the queue line (one per finished job: before
  step 2, 29.1k per worker against 2053 batches x 43 / 3 = 29.4k jobs).
- Per job (~4.9k jobs/s per worker, ~204 us each): job code ~135 us (66%); JobQueue policy
  module (LS 0x3000-0x5fff, atomics at 033e4 / 03448) ~4.5 us; channels except the wait ~11 us;
  dispatcher ~12 us; waiting for the next job ~41 us (20%).
- Job code by LS page (ms per 5 s): 08 550, 0f 567, 0c 340, 34 335, 3c 330, 0d 273, 38 225,
  39 167, 0e 117 (05: 110, the policy module). Spread over many pages: no single hot spot.
- Kernel 0 per 5 s: chunks 1340 ms, channels 1140 ms (6.4M MFC commands: ~1.3M/s still, from
  PushJob2 at 0x13110 and the code at 13b64, not TrySync), TrySync waits ~2520 ms.
- Compared with OveredV (ACV: ~36 us per job, half of it overhead): our overhead per job (~27 us)
  is near theirs; the job code itself is ~7x slower (135 us vs ~18 us). So the generated SPU code
  of the Edge jobs is the cost: step 6 (native Edge functions) is justified, steps 4-5 (SPU
  float paths, vector width) act on the same code. The workers' 20% idle points at kernel 0's
  feeding (PushJob2 spin; OveredV's acv_hook_jq_push).

## 2026-12-12: the Edge job's cost by function (roadmap step 6, analysis)
- The EdgeGeometry job is at eboot.elf file offset 0x1b6fc00 (~0xAD00 bytes; ACV's is 0xAC20).
  It runs in two LS slots: A at 0x7c00, B at 0x34300 (ACV 0x34380). Functions (brsl $0
  targets) sit at the same offsets as in OveredV's ACV job: NormalizeUniformTable +0xB60,
  TransformVertexesForCull +0x45E0, the cull function +0x49C0 (calls the transform at +0x5408,
  then its triangle loop at +0x540C), DecompressVertexes +0x7388 (calls +0x6768), SkinVertexes
  +0x8060; +0x69F0 (called from the job's main at +0x5618) has no OveredV hook.
- Chunk time by entry pc (local/diag/step6_function_profile.patch, removed), kernel 1, 5 s in the
  arena, 3099 ms of chunk code, both slots summed:
  NormalizeUniformTable 776 ms (25.0%), SkinVertexes 749 (24.2%), TransformVertexesForCull 514
  (16.6%), cull triangle loop 368 (11.9%), +0x69F0 109 (3.5%), DecompressVertexes 100 (3.2%)
  + its +0x6768 62 (2.0%); the JobQueue module and kernel the rest (~14%).
- Per job (~24.5k jobs per 5 s per worker): normalize ~32 us, skin ~31, transform ~21, cull ~15.
  OveredV's native versions cut normalize by 69% and transform by 74% (its notes).

## 2026-12-12: native edgeGeomNormalizeUniformTable (roadmap step 6, 1/3)
- src/runtime/spu/edge_native.cpp: the dispatcher runs a native version when an SPU enters
  slot A / B + 0xb60 and the function's bytes hash to the expected value (re-hashed after every
  job image: ~0.2 us). ACVD_EDGE_NATIVE=0 turns it off (for comparisons).
- VD's code differs from OveredV's ACV version: no Newton step, just x * rsqrt(d2), and w goes
  through arithmetic (a denormal w becomes a zero of the same sign). Written with the runtime's
  own SPU float helpers it is bit-exact with the recompiled code.
- acvd.exe --edge-selftest [eboot] [job offset]: runs the recompiled SPU code and the native
  version on the same inputs (every count 1..40, then random counts; mixed, normal, tiny, huge
  values and edge bit patterns: zeros, -0, denormals, exponent 255, overflowing squares),
  1M elements per slot, 0.7 s: 0 differences.
- First native version took 22 us per job: the arena's tables are full of zero-length vectors
  (padding to 8), and rsqrt(0) is the SPU's largest number, which sent every such lane through
  xf_slow. Now 8 lanes with AVX, and x * 2^128 for zero lengths as two exact * 2^64 (a zero
  result is +0, as xf_slow gives): 5.5 us per job (~1280 elements per job, 2 calls).
- Arena, short runs (profiler of step 3, not kept): normalize ~32 us per job in SPU code ->
  5.5 us native. Busy time per job 153 -> 134-143 us (single runs vary ~8%). Arena and Assembly
  screenshots unchanged.

## 2026-12-12: native edgeGeomTransformVertexesForCull (roadmap step 6, 2/3)
- The SPU code is software-pipelined, so its order of operations was read off a symbolic run
  (local/diag/perf_tools/spu_symx.py: concrete addresses and context, symbolic floats; prints
  the expression of every output word; spu_edis.py lists the eboot's words with op names).
- VD's version: M = VP * (L with a row 0 0 0 1) as fm, fma, fma, fma per row; per vertex
  c = fma(z, M2, fma(y, M1, fma(x, M0, M3))) for x, y, z, w; r = frest(w), inv = fma(fnms(r, w,
  1), r, r); screen = fma((c * inv) ^ sign(w), scale, offset); flags as in OveredV (bit 7..1:
  x > max, min > x, y, y, z, z, w > 0); output {x, y, flags, 0}; no -0 flush (ACV had one).
  Count = 32 bits at +0x06 & 0x3ffff, output table index = byte 0 & 15. It also saves $80, $126
  and $1 below the stack: the native version writes the same bytes.
- Zero vertexes: the pipelined loop runs once and stores values left in registers; that case is
  left to the SPU code.
- Self-test: random contexts and positions (edge bit patterns, near the camera plane, in place),
  the whole LS compared, 1M vertexes per slot: 0 differences.
- SSE with the runtime's xf_fix was ~10 us per job; eight vertexes with AVX while no operand or
  result has exponent 255 (xf_fix then returns the plain IEEE result): 3x faster.
- Arena, short run: busy time per job 136 (normalize only) -> 111 us; native 8.9 us per job for
  both functions. Arena and Assembly screenshots unchanged.

## 2026-12-12: native edgeGeomSkinVertexes (roadmap step 6, 3/3)
- A diagnostic run (arena) counted every call by variant: only one kind is used, cfg0 0x83,
  flavor 5 (one bone, uniform scaling; c6 0x35 94%, 0x25 6%, the high nibble changes nothing),
  3x4 row-major matrices, position / normal / tangent tables (+0x5c +0x60 +0x64), none at +0x68.
  Two LS snapshots at the function's entry are in local/diag/skin_ls_*.bin (game data, local).
- What the SPU code does (symbolic runs from the snapshots, spu_symx_snap.py): rewrites the
  matrices in place into Edge's diagonal layout; the bone index is byte 3 of the normal table's
  row (normal x's low mantissa byte); position = fma(rot2(p), m2, fma(rot1(p), m1, fma(p, m0, t)))
  and the same with fm(v, m0) for the normal and the tangent, for count rounded up to 4 rows; then
  it calls normalize (+0xb60) on the tangent and the normal table (count, i.e. rounded up to 8:
  rows 4..7 past the loop are normalized untransformed); sets free pointer +0x58 = matrices; saves
  $0 at $1 + 16 (the caller's frame). Scratch: the stack below $1 and the extra uniform table
  (eg+0x1c, a row per vertex), dead after the return; not written by the native version (OveredV
  does not either). cfg0's low bits pick the scratch table, so only cfg0 0x83 runs natively.
- The tangent table of these meshes is garbage (huge values, exponent 255 after the products):
  those lanes take xf_slow in the recompiled code as well. The native version does the same
  double arithmetic on four lanes with AVX (xf_vec; checked against xf_slow on 6M operations).
- Lesson: the float helpers must be always_inline. Out of line, each __m128 goes through memory
  on this ABI: skin on a 816-vertex snapshot took 80 us; inlined 26 us; with two vertexes per AVX
  register 16 us.
- Self-test: random contexts (also the variants and layouts it must leave to the SPU code), and
  the two snapshots with other counts and numbers; LS compared except the scratch: 0 differences.
- Arena, short run: busy time per job 111 -> 96 us (base 153). Arena and Assembly screenshots
  unchanged.

## 2026-12-12: roadmap step 6, FPS A/B
- Base: a build of c17cfa4 (before step 6), local/build/release/acvd_base6.exe; change: a420221.
  Arena, 3 alternating pairs, other programs 3.0-5.5% CPU, mains power:
  base 9.26 / 9.23 / 9.14 (mean 9.21), native Edge 16.21 / 16.34 / 16.29 (mean 16.28): +76.8%.
  The short profiled runs showed less (~10-11 fps): the profiler itself costs time per chunk.
- Edge run: audio 0 underruns, peak -7.6 dBFS; no errors in the log; the sortie loads and runs.

## 2026-12-12: game quits after a mission (the 200 ms wait was not enough)
- The user's run 20261212-130716: mission completed, then the same Dantelion2 panic in
  MOFmodCallback.cpp(800) (heap 4124, allocSize 29432, MaxFree 27904) after the 200 ms wait.
- Counting the live sample data (diagnostic, local/diag/fmod_live_bytes_wait.patch): leaving the
  mission 8.8 MB of the ~10 MB heap were held and not one release came in 3 s of waiting (run
  20261212-132024): main_thread loads the menu's banks before the mission's are released, so no
  wait helps. (The 3 s wait also delayed the arena's load for nothing.)
- Fix (fmod_memory.cpp): the heap's own alloc inside the sample-data callback (virtual call at
  0x01505614, vtable slot 44 of the heap at singleton+4) returning 0 is answered with a block from
  runtime memory (vm::alloc, main area); the release callback for such a block frees it there;
  a realloc of such a block (site 0x0150527c, slot 52) moves it within that memory. Logged as
  "the heap is full; N bytes served outside it".
- Checked: a forced-spill test (every 8th sample allocation served outside): arena sound fine,
  163 such blocks released on quitting the AC test, menu sounds play. The user then finished a
  mission: Mission Report shown, no panic (run 20261212-133658). Entering the sortie already
  spilled 2.6 MB there; after the second sortie 5.8 MB were outside: watch for growth over a long
  session.
- Not fixed: sound distortion in combat. In run 20261212-130716 port 0 had ~600 of ~960 blocks
  per 5 s unwritten in time (late / missed) while the frame rate was 11-28 fps; none at 30 fps.
  The game's FMOD mixer does not keep up when the frame is slow: the FPS work addresses it.

## 2026-12-12: no music (cellSysutilGetBgmPlaybackStatus)
- No BGM anywhere: FMOD's "BGM status query thread" polls cellSysutilGetBgmPlaybackStatus once a
  second and mutes the game's music while the XMB player reports PLAY. Our stub wrote a be32 0
  into the first 4 bytes, i.e. playerState 0 (= PLAY) and enableState 0 (ENABLE).
- The real API fills CellSysutilBgmPlaybackStatus (0x28 bytes): +0 playerState (0 PLAY, 1 STOP),
  +1 enableState (0 ENABLE, 1 DISABLE), +2 contentId[16], +0x20 currentFadeRatio. Found via
  OveredV (ACV), patch 0029; RPCS3 does the same.
- Fix: zero the struct, playerState 1 (STOP), enableState 0.
- Checked on the start screen ("Start Game", no input): before, a short sound and then 100% silent
  (run 20261212-150233); after, continuous sound, silent 0%, rms about -22 dBFS (run
  20261212-145914). The user hears the music.

## 2026-12-12: roadmap step 4 (vector SPU float slow path) dropped
- xf_slow (the exponent-255 lanes of fa/fs/fm/fma/fms/fnms, in double) as one AVX2 pass over 4
  lanes instead of a scalar loop; bit-exact (self-test against the scalar version: 12M ops, 0
  differ). Patch: local/diag/step4_vector_xf_slow.patch.
- A/B edge (a420221) vs step4, arena, mains, RTX 4050: first run's pairs 1-2 were bad (edge never
  reached the arena; edge at 12 fps while the charger had just been connected), so two more pairs.
  Clean pairs: 16.01 / 16.61 / 16.53 vs 16.05 / 16.50 / 16.53: -0.1%, noise. Reverted.
- Combat FPS does not depend on the GPU (user's missions: RTX 4050 18.0 / 18.3, Intel 18.3 fps):
  the frame is CPU bound (SPU job code); next is step 7.

## 2026-12-12: profile before roadmap step 7
- Profiler local/diag/pre_step7_profile.patch (removed): the step-6 profiler plus chunk time by
  entry pc on every SPU thread, native Edge time by function, kernel 0's TrySync wait. Arena,
  run 20261212-175002, 11.3 fps with the profiler (16.4 without: rdtsc around every chunk and
  every channel op; kernel 0 makes ~2M channel ops/s, so its numbers are inflated the most).
- Per 5 s (ms), average of the workers (kernels 1-3) and kernel 0:

  | | worker | kernel 0 |
  |---|---:|---:|
  | recompiled SPU code | 1840 | 2065 |
  | native Edge | 575 | - |
  | waiting for work (RdEventStat) | 1500 (30%) | - |
  | TrySync wait (read-only, step 2) | - | 840 (17%) |
  | MFC channels (cmd 21, params 16-20, tags 22-24, 27) | 520 | 1640 |
  | other channels | 40 | 140 |
  | dispatcher, lookup ("rest") | 530 | 315 |

- Workers: ~7.4k jobs/s each, ~134 us per job: code 49, native 15, waiting 40, MFC 14, rest 14.
  Code by function (slot A + slot B): cull triangle loop (+0x540C) 540 ms (29% of the code),
  DecompressVertexes (+0x7388..0x7580, +0x6768) ~300, +0x6A08 ~160, JobQueue module (page 05)
  ~240, kernel (page 00) ~150. Native: skin 420, transform 151.
- Kernel 0 is busy all the time and feeds the workers, which wait 30%: it is the bottleneck. Its
  code is the HighGraphics ring consumer at the same LS addresses as OveredV's ACV one: 0x56F8
  (loop after the post call) 634 ms, 0x37B0 (post) 194, 0xA848 237 (GET-and-wait area),
  0x13110/0x13F68 (PushJob2) 178, 0x5xxx (fetch) ~200. ~9.7M MFC commands per 5 s (~2M/s),
  1.6 s of channel time: one or more DMA per ring command (OveredV: native fetch/post, a native
  loop for the 14 simple commands, GETs of an unchanged 128-byte block skipped, the state PUT
  deferred).
- RSX: the FIFO thread is idle ~57 of ~88 ms per frame (with the profiler; ~30 of 60 without):
  it waits for the SPUs, not the other way round.

## 2026-12-12: kernel 0's ring consumer in VD (roadmap 1a, analysis)
- LS snapshots of kernel 0 at 0x37b0 / 0xa848 (local/diag/k0_snapshot_dump.patch, removed;
  local/diag/k0_*.bin; disassembler local/diag/perf_tools/spu_lsdis.py).
- The loop 0x5420..0x56fc: reads the control line, GETs a 128-byte command block (MFC channels
  16-21, tag wait 22-24 in line), takes the command at 0x16af0, then at 0x56e0 calls 0xa6d8 and
  at 0x56f4 calls 0x37b0 (r3 = 0x16860, r4 = 0x16950, r5 = command byte).
- 0xa6d8 / 0xa848: library DMA helpers (split into aligned pieces, MFC PUT 0x20 / GET 0x40, wait
  for the tag, return the status).
- 0x37b0 is not ACV's fast "post" (an LS-only append, OveredV acv_hook_ring_post): it saves r80..
  r106, copies 15 quadwords of state, and loops over DMA puts (0x38d4..0x3c0c) calling 0xa568,
  0xa6d8 and 0x15fa0: it writes RSX command data and waits. A native version has to issue the
  same DMA in the same order; a self-test needs to record the MFC commands, not only LS and
  registers.

## 2026-12-13: cost of the SPU channel operations (C)
- Per op (local/diag/C_channel_cost_diag.patch, removed; arena, run 20261212-181536): channel
  wrapper (write_channel / read_channel of a parameter channel, 1M in place) ~14-20 cycles;
  mfc_command on kernel 0: GET 94, PUT 74, GETLLAR 249, PUTLLC 517 cycles (workers: GET ~830,
  PUT ~390, GETLLAR ~365, PUTLLC ~460). Kernel 0 makes ~13.7M channel ops/s, ~470k GETLLAR/s,
  ~390k PUTLLC/s.
- res::notify in PUTLLC: 282 cycles on average on kernel 0 (26% of the calls find waiters, and
  each of those calls WakeByAddressAll, ~1000 cycles), 142 on the workers.
- Change: wake only when a thread sleeps in WaitOnAddress (counter around it; seq_cst order).
  A/B, 3 pairs (display kept on with SetThreadExecutionState; earlier attempts were spoiled by
  battery, background load and a switched-off display: "0 displayed"): 15.78 vs 15.64, the
  clean runs 16.28 / 16.05 vs 16.14 / 15.84: no gain, reverted (local/diag/C_wake_only_sleepers.patch).
- Patch A (dispatcher bookkeeping) was already committed as b20af97 (2026-12-11).

## 2026-12-13: kernel 0 <-> worker hand-over latency
- Diagnostic local/diag/handover_latency_diag.patch (removed): rdtsc stamps of the successful
  PUTLLCs on the queue line (kernel 0: a push; a worker: a job done); a worker's RdEventStat wait
  that ends after a push records push -> wake, by the phase that ended it (pause: first 64
  rounds; yield: SwitchToThread up to 512; sleep: WaitOnAddress); kernel 0's trysync_wait records
  last job done -> queue seen done. Arena, run 20261213-073720, 16.4 fps, machine CPU 48%.
- Push -> worker wake (the worker takes the job within the same wake), per worker per 5 s:
  pause 8.5k wakes, p50 2.8 p90 4.3 p99 8.7 us; yield 3.5k, p50 3.0 p90 5.2 p99 30 us; sleep
  ~265 (1%), p50 4 p90 22-45 p99 ~350 us. (A few samples with a stamp from another core slightly
  ahead wrapped around: means and max of these phases are not usable, the percentiles are.)
  ~13.4k more waits per worker per 5 s end without a push (another worker's PUTLLC on the line):
  mean 57 us, p90 ~100 us: the worker wakes, finds no job and waits again.
- Last job done -> kernel 0 sees it: ~800 per s (~48 per frame). Seen while yielding (93%):
  p50 9.8 p90 18 p99 37 us; while spinning: p50 3 us; at TrySync entry: few, p50 25-38 us.
  ~190 per 5 s give up after ~1.2 ms (the batch was not done) and the game calls TrySync again.
- Per frame (~60 ms): wake latency ~1.2 ms per worker (~300 hand-overs x ~4 us), kernel 0 ~0.5 ms
  (48 x ~10 us): ~2-3% of the frame. Sleeping is rare (1% of the wakes): the waits already spin
  and yield, so an adaptive spin before sleeping has nothing to remove. The workers' 30% idle is
  time without work (kernel 0 still producing), not wake-up time. Not changed.
- Possible small item: trysync_wait polls only every ~256 pauses once in its yield phase (~10 us);
  a finer poll would save ~0.3-0.5 ms per frame (<1%): below the 3% bar, not tried.

## 2026-12-13: kernel 0 on its own P-core (ACVD_K0_PIN=1)
- CPU: Core 5 210H, 4 P-cores with HT (CPU sets 256-263, core index 0/2/4/6, efficiency class 1)
  and 4 E-cores (264-267, class 0).
- spu_interp.cpp pin_kernel0: with ACVD_K0_PIN=1, DLSpursManagerCellSpursKernel0 gets the first
  CPU set of the last core of the highest efficiency class (here 262, core 6) and
  THREAD_PRIORITY_HIGHEST; SetProcessDefaultCpuSets puts every other thread on the remaining
  sets (both of core 6's sets are kept out), so its HT sibling stays free. Off by default.
- A/B, 3 pairs, arena, mains, other programs 3.0-5.0%, display kept on: 16.30 vs 17.41 fps
  (+6.8%; per pair +1.60 / +0.30 / +1.42, 2 sigma of the mean 0.81). Min 5-s fps 16.2 / 16.4 /
  13.8 vs 17.8 / 16.7 / 17.0; 1% low (1000 / mean p99 frame time) 14.1 / 14.4 / 7.3 (one 599 ms
  hitch) vs 15.6 / 14.3 / 14.5. Sound: 0 underruns, 0 missed blocks; no error lines.

## 2026-12-13: what B (native 0x37b0 + ring loop) would remove: estimate
- Diagnostic local/diag/B_estimate_region_diag.patch (removed): kernel 0's chunk time by region
  (chunk entry pc; call/return tracking), channel ops and mfc_command per region, the DMA list
  of the loop body. Arena, runs 20261213-084301 and -085023 (the diagnostic's rdtsc pairs inflate
  the channel times: ~59M channel ops per 5 s; 9.3 fps under it).
- Loop structure (LS dump k0_037b0_00.bin): body 0x5420..0x56fc, brsl 0x37b0 at 0x56f4,
  brz 0x5420 at 0x56fc; exits to work at 0x5464 (brnz 0x60a8) and 0x5548 (bi r2).
- Per 5 s on kernel 0: ring loop body 1.19M iterations (~237k/s, ~14.6k per frame), code
  ~510-540 ms, channels 1100-1300 ms (29.7M ops, 4.7M MFC commands); 0x37b0: 1.19M calls, one
  chunk each, code ~160 ms, only ~1000 of the calls do any channel work (7k ops); TrySync wait
  ~520-560 ms; all other code ("other": job hand-out, 0xa848 DMA helper 181 ms, 13f68 96,
  09ea8 61, 06204 59, 08288 56, ...) ~1020-1100 ms code + ~730 ms channels.
- The loop body's DMA per iteration: PUT 16 bytes to 0x021be680 (every iteration), then
  GETLLAR + PUTLLC on the line 0x021be700 (every iteration). It is a polling loop: it spins
  ~14.6k times per frame and almost always finds nothing (0x37b0 returns at once).
- Estimate: B would make this polling faster, not shorter: it removes no time from the chain
  the frame waits on. The useful part of 0x37b0 is ~1000 calls per 5 s (a few ms). Expected FPS
  gain of B as planned: ~0. Side effect of the poll: a successful PUTLLC (and res::notify, which
  wakes the SPU threads waiting on line writes) ~237k times per second.
- The work kernel 0 does for the frame is in "other" (~35-40% of its time) and TrySync (~10%).

## 2026-12-13: correction: the kernel 0 ring loop is the ring consumer, not a poll
- Disassembly of 0x5360..0x5700 and 0x60a8 (k0_037b0_00.bin): one iteration consumes one command
  of the PPU -> SPU render ring (control 0x021be680: +0 consumer, +0x10 begin, +0x14 end;
  producer line 0x021be700, written by PPU threads, DrawThread among them): GETLLAR of the
  producer line, compare with the consumer (0x5454..0x5464); equal -> 0x60a8: rdch ch0 (wait
  for the lock-line event), ack, GETLLAR again, back to 0x5454; not equal -> PUTLLC of the
  unchanged line, GET of the command, PUT of the new consumer (16 bytes), dispatch through
  bi r2 (0x5548). ~237k commands per second in the arena.
- So the 2026-12-13 "polling loop" note above is wrong: the loop does real work; B still would
  not pay (the handlers sit in "other"). Same ring as the December hang (2026-12-09); not related.
- Each iteration's PUTLLC of an unchanged line calls res::notify (wakes the SPU threads waiting
  on line writes). Skipping it when no doubleword changed: diagnostic and change parked as
  local/diag/C2_skip_same_putllc_notify_diag.patch (not measured yet).

## 2026-12-13: combat hitches (100-1100 ms frames) come from FMOD's lock, not the GPU or SPURS
- Sessions 20261213-090324, -092655, -093916 (user's story mission). Stall frames: the FIFO idles
  for the whole frame; 0 shaders compiled; no file loads; no other programs (5%).
- Snapshot in the middle of a stall (local/diag/stall_snapshot_diag.patch, removed): in 39 of
  40 snapshots 'FMOD libAudio event receive thread' (0x1000014) owns lwmutex 0x214e1048 while it
  waits in sys_event_queue_receive (queue 0x8d000007, the cellAudio notify queue; code: receive
  at 0xb9e50, unlock at 0xb9e60: it holds the lock across the wait); MOMainThread (0x1000012)
  waits for that lwmutex and owns 0x21945220 and often 0x21945170; main_thread, DrawThread,
  MOWrapperThread wait for 0x21945170 or for semaphores; SPURS kernel 0 waits for ring commands
  (pc 0x060b0, channel 0).
- So every FMOD call of the game waits up to one audio period (5.3 ms) for that lock; in combat
  dozens per frame.
- In combat FMOD also misses its audio blocks: port 0 late ~730 / missed ~700 of ~980 periods
  per 5 s, 73% of the periods silent (quiet scenes: 30 / 20); the game logs
  "LIBAUDIO DROPOUT - LIBAUDIO POSITION NO LONGER INCREMENTING". FMOD mixes on raw SPU thread
  groups the game creates 20-60 times per second (sys_spu_thread_group_connect_event_all_threads
  counter; bursts of sys_spu_image_import from the audio thread at combat sound starts).
- Next: time that path (group create/start/join, the mixer's SPU run, the notify event, the
  lock's free time per period).
- The periodic "WATCHDOG 5s BLACK SCREEN DUMP" (main.cpp, armed once by the first loading screen,
  initial commit) is diagnostics left on: not aligned with the stalls, only log noise.

## 2026-12-13: kernel 0 pinning on by default on hybrid processors
- spu_interp.cpp pin_kernel0: on when the processor has more than one efficiency class
  (P- and E-cores); one core type: not pinned (logged); ACVD_K0_PIN=0 off, =1 forced.
- Checked by the user on 20261213-093916 (pinning active from the start): menus, sortie,
  combat, Mission Report reached; sound as without it (the FMOD problem above is the same with
  and without pinning). A/B (opt-in build): +6.8% (see above).

## 2026-12-13: story-mission SPU code was not compiled (FMOD and the graphics workers)
- The user's story mission ran SPU code without a compiled version on every SPURS kernel
  ("runs code without a compiled version": workers from 0x07c00, kernel 0 from 0x05ef8, FMOD's
  CellSpursKernel0 from 0x16028); FMOD's SPU ran 200-340k interpreted blocks per second in
  combat (stall snapshots). The test arena was fully covered, so it did not show this.
- Collected with collection forced on (temporary build) in two user sessions
  (20261213-095952: 960 records, mostly at the sortie start; -100618: 335, combat), compiled with
  tools/spu_aot.ps1 (local/spu_cache 4010 -> 5305 records). FMOD's records differ between
  sessions (other DSP overlays at the same LS addresses): OveredV fixed the same hitch by lifting
  all FMOD SPU overlays from a table (CHANGELOG "Eliminated Sortie Audio Hitching": the
  SFXReverb DSP overlay, 10-27 ms interpreter stalls per 5.33 ms block; scripts/spu_table.json:
  fmod_codec_raw, fmod_msmp3, fmod_dsp_compressor/distortion/echo/flange/highpass/lowpass_s/
  parameq/sfxreverb).
- Same mission after the compile (20261213-101648, pinning on): no "without a compiled version"
  warning at all. Combat 14.7-27.4 fps (before 11.9-20.5 / 13.5-21.1), worst frames 130-440 ms
  (before 250-1100 ms), audio missed ~290-465 of ~980 blocks per 5 s (before ~700), 30-48%
  silent (before 70-90%). Better, not solved: FMOD still misses blocks with compiled code.

## 2026-12-13: FMOD's audio path in combat (diagnostics; patch local/diag/fmod_path_diag_pin_decloop.patch)
Story mission, 5 s windows, runs 20261213-104126 (diagnostics), -105843 (+ FMOD's SPU thread on
P-cores), -112250 (+ per-chunk profile), -113719 (+ decrementer delay loop skipped).
- cellAudio's period event reaches 'FMOD libAudio event receive thread' in 0.02 ms (p99 < 0.3 ms):
  delivery is not the problem. In combat most events find the previous one still queued.
- That thread holds FMOD's lwmutex 0x214e1048 for the whole mix round (it waits for the SPU mix
  inside it): 3.5 ms calm, 8-10 ms (p99 20 ms) in heavy combat, longer than the 5.33 ms period.
  MOMainThread then waits ~7 ms on each of ~600 acquisitions per 5 s (about 4 s of every 5):
  the combat frame drops come from here too.
- FMOD's SPU thread ('CellSpursKernel0', SPURS instance 0x021a0c80, 1 SPU) is busy 94-99% in
  heavy combat: throughput-bound, not waiting. Channels take 1.2-1.7 of ~12 Gc per 5 s; the rest is
  compiled code. Interpreter 0.
- On P-cores only (+ HIGHEST priority) a calm round takes 1.3 ms instead of 3.5 ms (Windows had it on
  the E-cores); heavy combat still saturates the core.
- FMOD task (EA 0x1baaa00, LS 0x3000-) LS 0x110a4: "ai r3,r3,1; rdch r2,ch8; ceq r49,r3,r4; brz"
  with r4 = 17500, entered when a float > 1.0 (0x11098). In combat it ran ~once per block: 17 M
  decrementer reads per 5 s, 4.4 Gc (~1.7 ms per block, channel call ~260 cycles each). Skipping it
  (rA set to its end value at the rdch) removed that time, but heavy-combat mix rounds stayed at
  7-10 ms and blocks were still missed (270-490 of ~980): the time went to compiled code instead.
  The loop may be a throttle; not kept.
- Heavy-combat top chunk: LS 0x16110 (13-23%, ~170 kc per run, ~15 runs per block), in an overlay
  at EA 0x1c42630 (LS = EA - 0x1c2c520), present only in combat: float DSP (fma/fnms/frest/shufb),
  probably a per-voice filter or resampler. Next: the recompiled SPU code is the limit (registers
  in memory, etc.), or native versions of FMOD's hottest DSP routines.
- VD's FMOD is FMOD Ex 4.40.05 (fmodexsrc44005); none of OveredV's ACV FMOD overlays (SHA-256)
  occur in VD's EBOOT, so their table cannot be reused as is.
- Core layout (kernel 0 alone on P6, FMOD's SPU thread alone on P4, both HT siblings free, the
  rest on P0/P2 and the E-cores; local/diag/core_layout_k0_fmod.patch): arena 17.89/17.55 ->
  14.21/13.26 fps in the clean pairs (-22%), the last cores run also had 160-290 ms frames.
  Dropped (criterion: at most -3%).
- FMOD overlay function LS 0x16110 (EA 0x1c42630): dispatches on r7 = 1, 2, 6, 8 (else a general
  loop); the bodies are float loops with frest/fi (a division per step), fma/fnms and shufb.

## FMOD throttle skip and native mix8 (2026-12-14)

- f58cb54: the 17500-read decrementer spin (LS 0x110a4, entered when FMOD's accumulated mix time
  passes 1 ms) is skipped at the rdch, as OveredV's acv_hook_fmod_throttle. Arena, 3 clean pairs
  base8 / thr: 17.69/17.46/16.48 vs 17.55/17.65/17.44 fps (mean 17.21 vs 17.55), min and 1% low
  not lower. Kept (default on, ACVD_FMOD_THROTTLE=0 keeps the spin).
- 97c6313: the 8x8 output mix loop (LS 0x4938-0x49dc) and its function's epilogue (0x45e0) run
  natively (src/runtime/spu/fmod_native.cpp), after OveredV's acv_hook_fmod_mix8. Bit-exact:
  --fmod-selftest, 5 M samples incl. exponent 255 (NaN/inf on the host), denormals, zero volume,
  0 differ; a reversed fma order gives 9235 differing calls. Exponent-255 values fall back to the
  SPU code. Arena thr / mix8 (other load 3.6-6.5%): 17.00/17.13/17.05 vs 16.94/17.05/17.28 fps;
  min 5-s fps 15.97 vs 15.03, 1% low 12.68 vs 12.11 (pair spreads of the same size: noise).
  Two earlier A/B attempts were spoiled by the user's own use of the PC (300-700 ms frames in both
  builds) and are not counted.
- Story-mission battle with both (diag build, run 20261214-043316): 0x04938 is gone from the
  profile (it was 16-17% of FMOD's SPU time in moderate combat). Heavy combat is unchanged: FMOD's
  SPU thread 90-96% busy, ~11-12 Gc per 5 s, mix round 7.6-11 ms mean (p99 15-19 ms), 240-520 of
  ~980 blocks missed per 5 s (run 20261213-113719: 270-490). The top chunk there is the overlay
  function 0x16110 (15-25%, ~180 kc per run, 9-14 k runs per 5 s); the rest is spread over many
  chunks of 2-6% each. Demand in heavy combat is ~1.6-1.8x what one host thread running the
  recompiled code delivers: removing one 16% loop is not enough on its own.

## FMOD modules in heavy combat; native lowpass_simple (2026-12-14)
- Module split of the FMOD SPU thread (diag v3, `local/diag/fmod_diag_v3.patch`; run
  20261214-144620, heavy intervals, 10.1 Gc per 5 s): task (mixer, resampler etc.) 57%, msmp3
  decoder (`/dev_flash/sys/external/flashMP3.pic`, shown as "unknown") 18%, the DSP overlay at LS
  0x16110 12% (+0x16308 3%), flange 3%, highpass 3%, compressor 1.5%, echo 1%, native mix8 1%.
- Correction: the classifier matched the first 16-byte window, and the process functions of
  highpass_simple and lowpass_simple start the same, so 0x16110 was labelled highpass_simple. The
  chunk's ranges (0x15f90-0x16080, 0x16100-0x16dc4) match **lowpass_simple** (EA 0x1c4af80,
  loaded at LS 0x15ec0) word for word. Fix the classifier to compare whole ranges before trusting
  the other labels.
- lowpass_simple process (r3 instance, r4 in, r5 out, r6 frames, r7 channels): per channel two
  one-pole stages, x' = d + x; s1 = fma(c, x' - s1, s1); s2 = fma(c, s1 - s2, s2); out = s2.
  c at instance+512, states at instance+384+8*ch, d (~1e-20 at LS 0x16fd0) flips sign each frame.
  Specialised paths for 1/2/6/8 channels with all channels active.
- Native version in `fmod_native.cpp` (hash of 0x16110-0x16dd8, only those paths; coefficient
  update, c = 0 or 1, partial masks and overlapping buffers go to the SPU code).
  `--fmod-selftest`: 1870 calls, 657 native (126 with exponent 255 forced), 0 differ; with the d
  flip removed 280 differ. Microbenchmark, 8 ch x 256 frames: SPU code 123 us, native 15 us (x8).
- Not yet measured in game (the user runs the battle). Binary: `local/build/release/acvd_lps.exe`.

## Rendered surfaces read by RSX transfers; black AC still open (2026-12-14)
Diagnostics: `local/diag/blackac_diag_with_fix.patch` + `blackac_diag.h` (SPU DMA from surfaces,
RSX transfers from surfaces, all-zero textures, textures of draws that sample a cube, a write
watch on given addresses).
- The DXT1 cubes the AC samples in the arena and garage (0xc3c87280, 0xc6ea6580, 0xc670ad00) are
  ordinary loaded data (49-54k of 64k bytes nonzero), not built from rendered pixels. No SPU DMA
  reads a rendered surface.
- NV3089 copies from rendered surfaces: 0xc2ff0000 (A8R8G8B8, rendered as 256x256, 128x128 and
  64x64) into 0xc3b4b280, 0xc3bab280, 0xc3bcf280.. (eight 64x64), 0xc3c17280, 0xc47eb000; and
  0xc389de00 (512x256) into 0xc391de00. Those textures were all zero: the copy read guest memory,
  and rendered pixels never reach it. FIXED (b7ef1c2): `renderer_surface_read` stores the
  surface first (synchronous readback, once per rendering), as OveredV's patch 0032 does. After
  the fix the load-time copies are nonzero. Likely paint, decal and emblem images: the user should
  check emblems and the AC's decals.
- The AC is still dark in the arena (screenshot `local/testuser/shots/arena_fix.png`). Its material
  program 0x03b33f01 (garage) samples: t0 0x88 1024x512, t1/t2/t13 DXT1 1024x512, t3 0x85 1x1 at
  0xc39bcd00 (all zero, never written by SPU, RSX or a surface: the engine's own constant, probably
  meant to be 0), t6 DXT1 512x256, t8 the rendered 128x128 cube (assembled, 6bc523d), t10/t11/t12
  rendered 1280x720 / 640x360 surfaces (light buffers). The arena programs (0x03af..-0x03b3..) sample
  t8 = a 32x32 A8R8G8B8 cube at 0xc2610000, a render target, plus t10-t12 surfaces.
  Next: frame dump of an arena frame (`local/diag/frame_dump.patch`), the AC's draw: check the
  32x32 cube at 0xc2610000 (the garage fix assembles cubes from face surfaces; is this one
  complete?) and the light buffers t10-t12 at the AC's pixels.

## 2026-12-14: busiest threads in the perf log; arena frame dump for the black AC
- The 5-s perf line's "busiest threads" (was always "-") now lists the host threads by CPU use,
  as a share of one logical processor (src/runtime/main.cpp busiest_threads; threads are named
  ppu:, spu:, rsx-...). Arena (run 20261214-193947, ~13 fps with other load): DLSpursManager
  kernel 0 96-99%, kernels 1-3 90-92%, rsx-fifo 44-49%, CellSpursKernel0 (FMOD) 33-39%,
  rsx-submit 16-19%, ppu:DrawThread 13%, ppu:main_thread 10-12%. The four HighGraphics SPU
  kernels are saturated and nothing else is: the frame rate (and its drop with many objects) is
  the SPU job pipeline, with kernel 0 the serial part, as the 2026-12-12 profile found.
- Frame dump (local/diag/frame_dump_textures.patch: per-draw textures, a PNG of every rendered
  surface the frame samples; trigger: create local/testuser/dumpframe). Arena material draws
  sample t8 the 32x32 environment cube (all faces assembled, real content), t10/t12 640x360
  surfaces that are uniformly white (0x2660000, 0x3260000: shadow / light factor 1), t11 the
  1280x720 normal buffer (correct). t3 = the zero 1x1 at 0xc39bcd00 is used by 1145 draws of the
  frame, terrain included, so it is not what darkens the AC. Next for the black AC: dump the AC
  draw's fragment program (dump_shaders) and its constants (paint colours).
- One crash in this session: host 0xc0000005 in nvwgf2umx.dll (NVIDIA driver) at 257 s, while the
  sortie loaded (run 20261214-193225); the same run repeated did not crash.

## 2026-12-14: native render ring iteration on kernel 0 (src/runtime/spu/ring_native.cpp)
- Hook at 0x5420 (loop head) and 0x56f8 (return from the handlers' post call; the chunk there
  contains the loop, so 0x5420 alone is not reached every iteration). Code checked by hash
  (0x5420-0x554c 0xdda5a22bbb49aaa7, 0x56f8-0x5700 0xe6261d293e34b112; the same in all 24 LS
  snapshots in local/diag).
- When LS 0x16a00 (the producer line copy from the last GETLLAR) shows producer != consumer, the
  iteration runs natively without the GETLLAR and the PUTLLC of the unchanged line; GET of the
  command block, consumer += 16, tag-9 wait, PUT of the consumer and the jump-table dispatch go
  through the same channels; registers end as the SPU code's. Otherwise the SPU code runs.
- ACVD_RING_CHECK=1 (SPU code, then the native iteration from the same state; the fresh line copy
  is put in after r53-r55 are read, as the SPU code reads it before its GETLLAR; the fetched
  block's other quadwords are excluded: the PPU writes later commands there between the two GETs):
  4.06M iterations, 0 differ (run 20261214-200934).
- Arena without the check (run 20261214-201534): 14.7-15.1 fps with 58-62% machine CPU from other
  programs (not a clean A/B); sound 0 underruns / 0 missed; no errors. The user checks the FPS in
  a mission.

## 2026-12-14: mission crash (device removed) from the surface store before RSX transfers
- User run 20261214-202348: entering a story mission (~164 s) logged "a rendered surface could not
  be read back for an RSX transfer", then "the D3D11 device was removed (reason 0x887a0020)",
  black screen, and a host 0xc0000005 at 178 s after "texture creation failed".
- Cause: renderer_surface_read (b7ef1c2) wrote the surface's rows at the transfer's pitch over
  the whole surface height: a transfer with another pitch overwrote guest memory past the
  surface (vertex / command data), and the GPU faulted. The earlier nvwgf2umx.dll crash while a
  sortie loaded (run 20261214-193225) was probably the same.
- Fix: surfaces keep the pitch they were rendered with (SET_SURFACE_PITCH_A-D); only the bytes
  the transfer reads are stored, at that pitch; only A8R8G8B8 surfaces (R8G8B8A8 storage) rendered
  in the last two frames (an older surface's memory may hold newer data). Waiting for the user's
  mission run.
- The pitch fix did not help (user run 20261214-203033): again "could not be read back", device
  removed (0x887a0020) on entering the mission, crash at 99 s. The read-back itself is the
  trigger. call_sync ran it on the FIFO thread with the immediate context (after finish()); now it
  runs on the submission thread through rec().call + finish(). Until that is checked in a mission,
  the store is off by default (ACVD_SURFACE_STORE=1 turns it on): no transfer reads rendered
  pixels again, as before b7ef1c2.

## 2026-12-15: AC4 system dialogs; mouse control in other ports

- Which runtime windows Verdict Day reaches (all 577 runs in `local/runs`): only cellOskDialog
  (Pilot Name, AC Name, Team Name) and the runtime's own "Finish Setup? / Saving pilot profile..."
  around the first GAME20C8 AutoSave2. The game saves with AutoSave2/AutoLoad2 only; the save
  lists, overwrite/delete questions and save messages (cellSaveDataList*/Fixed*/Delete) are never
  called. The game draws its own CAUTION / CONFIRM / NOTICE windows (sign-in, autosave notice,
  "Start the game with these settings?", "Create new paint data?") and its own save icon.
- 24b7e1d: the first-save question and progress window are gone (they duplicated the game's own).
  Fresh test profile (saves set aside and restored): Setup, emblem, pilot name, and six silent
  AutoSave2 saves committed. The run did not reach the GAME20C8 save: the Team Menu's team emblem
  does not stick offline (the emblem previews stay empty; the 2026-12-09 run also looped there).
- 718e578: the text entry (needed: the game takes the name from it) and the unused save windows are
  drawn like the game's windows (band between orange rules, blue heading, OK / Cancel). A typed
  name reaches the game (cellOskDialog result 0). The two-line key hint was not seen on screen.
- Mouse, OveredV (ACV, MIT): `port/acv_input.*` and `port/acv_ui_mouse.*`. Two aim modes: Direct
  stick (velocity → stick with deadzone 0.30 and gamma 0.62) and Chase reticle (the mouse moves a
  turn target in 1280x720; the stick deflection grows with its offset and drains as the camera
  turns, tied to the game's lock-sight reticle); zoom-scaled sensitivity, separate Y scale; mouse
  in menus by reading the game's DRB CMenuDialog widget rects from guest memory (hover, click,
  wheel, sliders, < > steppers); hardware cursor; F2 capture, Esc / L3+R3 overlay.
- Mouse, GrayRats (ACV X360, GPL-3.0, ideas only): the SDK's synthetic controller, mouse = right
  stick, F8 toggles capture, Escape releases first; no in-menu mouse.
- Ours (`src/runtime/bindings.cpp`): mouse = right stick by speed (linear, 0.2 minimum deflection,
  full at 1500 counts/s); `[mouse] mode = camera` is stored and shown in PC SETTINGS but nothing
  reads it; no mouse in the game's menus.

## 2026-12-15: mouse curve; the game's icon

- d5f46d9: mouse → right stick as one vector: curve 0.65 on its speed from a 0.2 dead-zone floor,
  the floor only on an axis carrying ≥ 25% of the movement ([mouse] deadzone, curve). Stronger
  slow aim (300 counts/s: 0.36 → 0.48), diagonals keep direction, a sideways sweep with small
  drift no longer tilts the view (vertical 0.23 → 0.05). Not yet felt in play: user to check.
- eac64e6: tools/make_icon.ps1 makes local/acvd.ico from PS3_GAME/ICON0.PNG; the build embeds it
  when present. GDI+'s Icon class reads PNG entries below 256 px as noise, hence DIB entries there.

## 2026-12-15: launcher back, for Verdict Day; what still blocks a release

- src/launcher and src/prep restored from AC4's history (5710a71^) and made Verdict Day only:
  disc BLUS31194 01.00 (EU BLES01898 refused with a reason), EBOOT.elf checked by SHA-256
  (58242fdd..., 31446192 bytes; EBOOT.BIN d832c502...), 11 modules (libspurs_jq added at
  0x0c800000), flashATRAC.pic and flashMP3.pic (adbd9934..., 69695 bytes). The Game update
  (regulation) row is gone. Names: ACVD-Launcher.exe, acvd-prep/-recomp/-spurecomp, acvd.exe,
  data/ppu_hooks.txt, Saved Games\ARMORED CORE VERDICT DAY, "ACVD Port" in Local AppData.
  acvd-prep import checked on the real disc and EBOOT (a wrong EBOOT is refused); the modules
  were not at hand (no decrypted .prx left), so a full import was not run. The launcher's window
  was not opened.
- Blockers for a release (the launcher regenerates everything on the player's PC):
  1. Fresh `acvd-recomp emit` differs from local/gen/ppu in 11 files: 10 are diagnostics only
     (probes; 221 line endings), but ppu_gen_100 carries a hand edit that changes behaviour, the
     trophy-check bypass in f_0091f410 (dialog 30004). It must become a recompiler patch rule
     (today's --patches rewrites immediates only) or an HLE fix.
  2. No data/spu_manifest.txt for Verdict Day: a fresh setup runs all SPU code in the interpreter.
     acvd-recomp/gen_spu_manifest.py exists, untested (no working python here).
  3. No data/shader_manifest.txt: shaders compile while playing.
  4. DONE (2026-12-15): the SDATA keys are no longer in src/runtime/sdata.cpp; the player puts
     them into keys.txt (<data>\config\ or next to acvd.exe, README). They are still in the git
     history: rewritten 2026-12-15 (filter-branch, force-pushed main and
     fix/3d-scene-jq-setjmp). Still on GitHub: PR #1 and #2 refs and the fork
     WhoseverPainter/ACVD-Port (only GitHub support / the fork owner can remove those).

## 2026-12-15: user's play run on test/unconfirmed (run 20261215-091344, 25 min, 6 sorties)

- Combat: 23.9 fps mean over 209 five-second windows, min 5-s 14.9, ~15.7 fps 1% low (mean p99
  64 ms); 41 frames >= 100 ms, worst 1.64 s. Menus 60 fps. Machine CPU 58-80% in combat with
  ~20% from other programs.
- Sound: the game printed "LIBAUDIO DROPOUT" 4116 times, almost all in combat. Host side clean
  (0 underruns); the game's writer misses blocks in bursts (late/missed up to 120/81 per 5 s) when
  FMOD's SPURS kernel (spu:CellSpursKernel0) reaches 80-93%: the known FMOD SPU saturation
  (roadmap T/M), not a new fault. Earlier runs: 0-3608 per run.
- Crash at 1488 s in the garage (Assemble, 112 s after entering, while AcModelResource threads
  loaded parts): DrawThread, guest read at 0x8 in f_01172f4c (r3 = 0), backtrace 010c0ae0
  010c1084 00496e40 00f69828 00f6b678. Not seen in any earlier run.
- The watchdog's "5s BLACK SCREEN DUMP" fired 290 times in this run: diagnostic noise to remove.
- Run 20261215-095110 (after the garage guard, 14db4e9): the guard never fired (0 "null this");
  the game crashed at 250 s in a sortie: the D3D11 device was removed (0x887a0006 DEVICE_HUNG),
  then renderer.cpp feedback_copy read a null srv. All three device removals ever (20261214-
  202348, -203033 with ACVD_SURFACE_STORE on, and this one without it) came with the native render
  ring on; none in the many sortie runs before it. The "16-bit depth sampled" warning follows the
  removal in all three (a consequence). Suspect: the ring (d9562e0). Next: play with
  ACVD_RING_NATIVE=0 (local\run_ring_off.bat) for a long session. 1b9dad7: a removed device now
  ends the game with a message box instead of a crash.
- Run 20261215-102537 (17 min, 4 sorties; the ring was ON: "in use" in the log, so not the
  ring-off test): no device removal, no errors. Combat 22.8 fps mean, min 5-s 9.9, ~14.6 1% low,
  101 frames >= 100 ms; 3832 LIBAUDIO DROPOUT lines.
- DIAG transfer-reads-surface (patch local/diag/diag_transfer_reads_surface.patch, removed): RSX
  transfers read rendered surfaces in only 4 shapes, all small A8R8G8B8 colour surfaces (a
  256/128/64 chain at 0xc2ff0000, 512x256 at 0xc389de00), none a depth buffer. Effects seen
  through objects are therefore not a stale-depth transfer. Next suspect: pixel-count reports
  (~90 per combat frame), which games use to hide glows behind objects.

## 2026-12-15: SPU sampler in combat: the workers are the bottleneck now, not kernel 0
- Sampler (local/diag/k0_sampler_diag.patch, removed): a host thread looks at the four graphics
  SPURS kernels ~1200 times a second (t.pc by 16 bytes, t.wait_ch); no timing in the SPU threads.
  User's run 20261215-145021, story mission, combat 93-190 s (11-26 fps), 19 five-second windows.
- Kernel 0: 63% of samples at 0x13360, the TrySync wait (step 2's read-only wait): it waits for
  the workers. Ring loop and handlers (0x5430, 0x37b0, 0x54xx, 0xa9xx, 0x8280) ~15%, channels 1.6%.
  On 2026-12-12 the TrySync wait was 17%: the ring and Edge natives moved the bottleneck.
  ("busiest threads" shows kernel 0 at 98% because that wait spins.)
- Workers (kernels 1-3, the same in all three): waiting for work (ch0) ~17%. By Edge job function,
  slot A (LS 0x7c00) + slot B (0x34300):
  cull triangle loop +0x540C (0xd000 + 0x39700) ~20%; SkinVertexes +0x8060 (native) ~13%;
  +0x69F0/+0x6A08 (0xe600 + 0x3ad00) ~6%; DecompressVertexes +0x7580 (0xf180 + 0x3b880) ~4.6%;
  TransformVertexesForCull +0x45E0 (native) ~4.4%; +0x6768 (0xe360 + 0x3aa60) ~3.9%; JobQueue
  module and kernel (0x4830, 0x3770, 0x5d10, 0x340) ~3%; NormalizeUniformTable (native) below
  0.5%; the rest (~28%) in chunks under 0.5% each.
- Next FPS step: a native cull triangle loop (the largest piece of worker time not yet native).

## 2026-12-15: native Edge cull triangle loop (a2e36c2), user's run 20261215-152232
- `edge_native.cpp` cull(): the loop of edgeGeomCullTriangles after its transform (+0x540C /
  +0x4AE0 up to the call of +0x190), mode 1-3, ctx[0x140] != 5. Read off the disassembly (stage
  analysis of the software-pipelined loop: index loads, decision, packing/stores two groups
  apart). --edge-selftest: 6M triangles, 0 differ (whole LS + r0/r1/r3/r4/r80/r81); a broken
  backface test is caught at once. ~4x faster than the recompiled code (plain numbers).
- Run 20261215-152232 (40 min, 8 sorties, other programs 12% CPU): 33.5M native calls, 0 left to
  the SPU code (the +0x5020 loop never ran). Sortie windows (5 s, 3-31 fps): mean 25.8 fps, p10
  19.5, min 15.1, 26 frames >= 100 ms; earlier runs today 21.5-23.4 mean, p10 13-18, min 9.9-14.9,
  36-89 frames >= 100 ms. Sound: port 0 missed 0 per 5 s at the end (was hundreds in combat).
- The run ended at 2427 s in the game's own panic: "FMOD callback memory allocation failed,
  HeapId 4133, allocSize 664, FreeSize 34176, MaxFree 508" (fragmented), then DL_PANIC writes to 0
  (f_012d9928 on MOMainThread). The same panic ended runs 20261214-175806 (36 min) and
  20261215-134440 (52 min), both before this change: a long-session leak or fragmentation of the
  FMOD callback heap, not the cull loop. ~10k sys_spu_image_import of FMOD DSP images
  (0x01c4af80 lowpass_simple: 9752) in the session, no image close logged.

## 2026-12-17: "the sound gets worse with time" (run 20261215-201123, 48 min, 9 sorties)
- The sound breaks (port 0 missed ~600 of ~940 periods per 5 s, 60% silence) exactly when the
  FMOD SPURS kernel (host thread spu:CellSpursKernel0) is at 95-99%. In combat it is at 70-80%
  anyway (menus ~30%, the same at the start and at the end: no growing load, no leak there).
- Per sortie: missed 160 / 16 / 80 / 48 / 0 / 59 / 7024 / 0 / 18554. Sortie 8 (after the bad 7)
  was clean, so it is not a steady build-up; sorties 7 and 9 tipped over. Other programs' CPU
  in combat went from 11-16% (sorties 1-5) to 17-24% (6-9); FMOD SPU in sortie 9: 93-97%.
- Conclusion: FMOD's SPU work has little headroom in combat; more load from outside (or a
  heavier mission) pushes it over. Next: profile which FMOD SPU code takes the kernel's time now
  (the 8x8 mix and lowpass_simple are native already) and move the next piece to native code.
- Side notes: FileMan creates and destroys an SPU thread group ~37 times a second (#106800
  connects in the session); teardown frees host threads and ids, nothing found leaking.
  DIRECT image imports allocate a segment array that only sys_spu_image_close frees (close is
  not logged, so whether the game closes them is unknown).

## 2026-12-17: worker profile with the native cull loop in (plan step 1)
- User's run 20261217-142556 with local/diag/k0_sampler_diag.patch (removed again), combat
  204-276 s, ~15 fps (13-18), other programs ~11% CPU.
- Workers (kernels 1-3), share of samples by Edge job function (chunk entry, 256-byte bins):
  skin +0x80xx (native) 13.6%; cull +0x54xx (the native loop now) 6.4% (was ~20%);
  +0x6A00 5.7%; transform +0x45xx (native) 4.6%; DecompressVertexes +0x75xx 4.5%;
  +0x6700 3.5%; JobQueue module and kernel ~3%; waiting for work 29% (was 17%); the rest (~28%)
  in chunks under 0.5% each.
- Kernel 0: 54% in the TrySync wait at 0x13360 (was 63%).
- Next: native +0x69F0, then DecompressVertexes, then +0x6768. Each is 3.5-6% of worker time,
  so one step alone is probably within one mission's FPS spread.

## 2026-12-17: +0x69F0 looked at before writing it natively
- 0x69F0..0x71F0 (about 520 instructions, three software-pipelined loops; by its bit-count and
  stream handling most likely DecompressIndexes, not confirmed): integer only, 0 float
  instructions, 50 SHUFB. spu_ops.h already runs SHUFB and the quadword shifts with SIMD, so a
  native rewrite would gain far less than the float-heavy cull loop did (estimate 1.3-2x, i.e.
  ~2% of worker time, under 1% FPS: below the keep criterion). Not written.
- +0x7580 (DecompressVertexes, 4.5%) has 24 float instructions: a better native candidate.

## 2026-12-17: where the native SkinVertexes spends its time
- Temporary __rdtsc stage timers, replaying the two saved real calls (local/diag/skin_ls_*.bin)
  20000 times in --edge-selftest; removed afterwards. Absolute ticks move ~2x with the machine's
  load and clock, the shares hold.
- Setup (checks, matrix layout) ~3-4%; the vertex loop ~45-50%; normalizing the tangent and normal
  tables (second pass: load, byte swap, transpose, store again) ~50%. About 7-10% of the
  normalized elements take the narrow path (some rows have exponent-255 values).
- Change to try: normalize each vertex pair inside the skinning loop while it is still in
  registers (no second load/swap/transpose). Guess: SkinVertexes 25-35% faster, i.e. 3-5% of the
  workers' time; FPS gain probably under 3%.

## 2026-12-17: normalizing inside the skinning loop is slower (dropped)
- local/diag/skin_fuse.patch: the skinned normal and tangent of each vertex pair normalized in
  registers (ACVD_SKIN_FUSE). --edge-selftest: 0 differ with it on and off; a broken variant was
  caught. Fallbacks from the normalizing step on the two saved calls: none.
- Replay of the two saved calls, fastest of 20000 calls, ticks, off / on: 816 vertexes
  43-44k / 56-65k; 276 vertexes 12-13k / 16k. About 30% slower: each vertex pair pays its own
  sqrt and divide, while the second pass does one for 8 rows. The estimate before (25-35% faster)
  was wrong. Gaining here would need 4 rows per step and packed d2; the ceiling is small.
  Reverted.

## 2026-12-17: how much a native JobQueue runner could remove (plan step 4)
- User's run 20261217-151059, combat 70-106 s and 120-171 s (12-18 fps), sampler with region
  totals (k0_sampler_diag.patch plus totals by LS below / above 0x7c00; removed again).
- Workers: SPURS kernel + JobQueue module code (LS < 0x7c00) 17.2%, job code 64.3%, waiting for
  work 18.0%, other channel waits 0.5%. Other programs ~5% CPU.
- Kernel 0: 98.6% busy (includes its TrySync wait).
- Upper bound: all system code gone would shorten a batch by ~20% (17 of 82 busy); kernel 0 waits
  for the batch about half of its time (54% in the previous run), so at most ~10% more FPS.
  Realistic 3-7%: a runner still has to fetch jobs, do their DMA and signal completion. The keep
  criterion for a large change is +8%.

## 2026-12-17: step 7 protocol, read from OveredV's runner (MIT; credit if code or design is used)
Source: OveredV port/acv_jq_native.c, acv_hook_jq_push / trysync in acv_spu_hooks.c,
acv_hook_edge_alloc_gate / ring_wait in acv_edge_hooks.c. Same engine; VD's addresses differ
(PushJob2 0x13110, TrySync 0x13360).
- The push is taken before it reaches the queue: the 256-byte descriptor (eaBinary +4, binary
  size +8 >> 4, DMA list size +0xA, io +0x14, stack +0x1C >> 4, scratch +0x1E >> 4, list from
  +0x30) is queued; a host thread stages it as the policy module does (context at LS 0x68D0,
  input list to 0x12880, descriptor at 0x3F000, r0 = a halt address) and runs the job's compiled
  entry. The job does its own output DMA.
- TrySync returns EAGAIN while native jobs are outstanding.
- Ordering traps they hit: a job may start only within a window of 2 x threads of the oldest
  unfinished one; output-ring allocations are made in push order (a gate at the allocator); the
  push returns "full" at ~40 jobs in flight (the game flushes to the RSX only then); the ring
  record write-back after a failed allocation can undo another job's allocation.
- Their gain: +30% (Linux), +48-59% (Windows). The ceiling of ~10% in the section above is wrong:
  it assumed the same 3 workers. A host runner can use more threads than the 3 SPUs, which
  shortens the batch kernel 0 waits for. How much it gives here is unknown; our 12 threads are
  already ~50% busy.
- Next: src/runtime/spu/jq_probe_diag.h (temporary) logs the pushed descriptors in a mission, to
  check VD's layout and whether only the Edge job is pushed.
- Probe of the pushes in a mission (run 20261217-151831): ~110k pushes per 5 s (~22k/s), all the
  EdgeGeometry job (0x01b7fc00, 0xaca0 bytes) on one queue (0x36f1a080), 256-byte descriptors,
  DMA list 0x40, io <= 0x3a00, scratch <= 0x12a00, no stack size, no out or cache buffers: the
  shape OveredV's runner accepts. Next probe: the job's entry state (registers, context, input
  staging).
- Probe of the job entry in a mission (run 20261217-152331, 1.4M list elements checked, 0
  differ): the staging is OveredV's. Entry 0x7c00 (slot A) or 0x34300 (slot B); r0 = 0x5838 (into
  the policy module), r3 = context (0x68d0 / 0x6900), r4 = descriptor (0x3f000 / 0x3f100), r1 =
  top - 0x60 where top = io + size + scratch + 0x2000, r1 word 1 = space left above sBuffer.
  Context: +0 ioBuffer (0x12900 here), +0x14 0x20007a10, +0x18 numIoBuffer << 16, +0x1c oBuffer,
  +0x20 sBuffer = ioBuffer + io, +0x2c eaJobDescriptor = the queue's copy (0x36f1a180 + n*0x100;
  OveredV passes 0: check that the job does not use it).

## 2026-12-17: step 7, first version of the native job runner (not yet tried in a mission)
- src/runtime/spu/jq_native.cpp: PushJob2 (kernel 0, LS 0x13110) is answered by the port for the
  Edge job; 4 host threads stage and run it; TrySync answers EAGAIN while jobs are outstanding;
  "full" at 40 in flight; a job starts within 2 x threads of the oldest unfinished one; the output
  ring transaction (VD: LS 0x9b28, same as ACV) is made in push order. Slot A only.
  ACVD_JQ_NATIVE=0 off, =N threads; local/run_jq_off.bat.
- Not done: OveredV's ring-wait hook (stale write position; "RSX parked on this job's hole" counts
  the ring as empty). If the ring fills, the picture may freeze: the log then has "[jq] STALL".
- Built; headless 60 s with no errors (no 3D there, so no job reached the runner); edge selftest
  all equal.
- First mission run with the runner (20261217-154459, m3400 then m3330, the user playing): up to
  46k jobs/s, failed 0, declined 0, no stall, no errors, "full" ~35/s (of 40k jobs/s). m3330
  combat (33 windows) mean 20.9 fps against 15.9 (run 151831) and 16.3 (152331) in the same
  mission without it; the two earlier runs carried probes and were shorter, so not yet an A/B.
  CPU used by the game 70% (before ~50%). Kernel 0 still 99%. Audio: 333 missed blocks, all in
  the last 100 s with the FMOD SPU thread at 92-96%; earlier runs without the runner had both
  fewer (16) and far more (25941).
- Second run with the runner (20261217-161858, 21 min, five sorties m3600 / m3210 / m3500 /
  m3730 / m3100): no errors, no failed jobs, no "[jq] STALL", up to 33k jobs/s. Combat mostly
  22-30 fps; m3730 the heaviest (~18). Audio: 22213 missed blocks, most in sortie m3500
  (495-700 s, 500-600 of ~980 per 5 s) with FMOD's SPU thread at 95-97% while the machine was at
  ~60% and the runner carried ~10k jobs/s: FMOD's own mixer is the limit there, as before the
  runner (run 20261215-201123: 25941).

## 2026-12-17: FMOD's SPU thread on the fast cores (ACVD_FMOD_PCORE, not yet tried in combat)
- spu_interp.cpp place_fmod: the thread may use any P-core logical processor but kernel 0's core
  (no core reserved); every 5 s the log has "FMOD SPU thread: N% of its work on E-cores".
- Headless menu runs of 45 s: with it 0%; with ACVD_FMOD_PCORE=0 0-8%. So at light load Windows
  already keeps it mostly on P-cores; whether combat pushes it to E-cores, and whether this helps
  there, the user's run will show. local/run_fmod_pcore_off.bat.
- First play run with it (20261217-164600, ~20 min): FMOD's thread 0% on E-cores, port 0 missed
  1719 (the previous run 22213, other missions, so not comparable). Freeze near the end of a
  sortie (m3700): at ~937 s, just after a cross press, the output went to digital zero and stayed
  so until the game was closed at 1215 s. The game kept drawing at 30 fps (19.0k jobs/s,
  constant), FMOD kept delivering blocks on time (missed 0), no errors, no "[jq] STALL", no file
  reads. Not seen in earlier runs. Cause not found; new in this build: the job runner and the
  FMOD core choice.

## 2026-12-17: render artifacts from the user's play (screenshots), no frame dump yet
- A flat T-shaped grey sheet in the sky (story cutscene), solid black smoke with blocky edges,
  and after a long mission the AC in the Workshop glowing pink. Suspected to share a cause with
  the black AC (the surfaces the materials and effects sample); not confirmed.
- Diagnostic in the tree (not committed): local/diag/frame_dump_textures.patch plus F9 as the
  trigger and colour-target snapshots every 40 draws; output local/testuser/dumpN.
- Frame dumps of the user's run 20261217-172632 (dump1-5): the solid black shapes appear in the
  HDR target during the effect particle draws (dump3: draws 1014-1046 on 17b0000, programs
  0x416b001 / 0x416b181 / 0x416d281 / 0x3af3901 / 0x3b2de01, t1 = the 640x360 effect buffer,
  mostly exact zero), with blocky edges. Likely NaN (not verified per pixel). Change
  (ACVD_FP_SAFE, default on; local/run_fp_safe_off.bat): NRM / DIV / DIVSQ / RCP / RSQ / LG2 give
  numbers where plain HLSL gives NaN or infinity. The pink AC (dump5) is not analysed yet.
- The user, run 20261217-175221 with ACVD_FP_SAFE on: explosions look right (the black shapes are
  gone). Hitches during them: 77 frames >= 100 ms in 279 s, mostly while the shaders were
  compiled again (the helper functions changed every shader's source); later ones (100-195 ms,
  nothing compiled) at 82-91% machine CPU. The run ended in the F9 dump tool (a destroyed surface
  kept by pointer, fixed: fr_forget). Committed: the fp_hlsl change.
- Pink AC (Workshop only, dump5): the HDR scene 1ee0000 already holds the AC in saturated red
  before the post-processing; the pink halo is the bloom of it. The sky, the ground and the cube
  map (4840780) look normal. Open: whether this is the AC's chosen paint or a wrong material
  constant / lookup texture.
- A tower in missions draws as a flat grey sheet (the user's screenshot of how it should look,
  2026-12-17). Needs an F9 dump at that spot.
- Tower (dump7, run 20261217-184905): a cut-out picture on quads in the 17b0000 target (cf 11),
  its transparent parts drawn solid. The alpha test was switched off for every float target;
  now only for 32-bit float ones (ACVD_FP16_ALPHA=0: off as before; local/run_fp16_alpha_off.bat).
  Not yet confirmed in the game. The frame dump now lists alpha state and fragment constants, for
  the red AC too (dump it once in the right colours and once red).
- Black AC in a mission (dump8, run 20261217-190715; dump9 = the Workshop, drawn right): the AC
  is drawn by the forward material programs 0x3b3ac81 / 0x3b15a01 into 17b0000. Their shadow
  masks (2660000, 3260000: white), normal buffer and environment cube are good, and the fragment
  constants hold no paint colour. The darkness is in the programs or the vertex stage. F9 now
  writes each draw's HLSL (vp_*, fp_*) and vertex constants (vc_*); one more dump needed.
- dump10 (run 20261217-192003, cutscene): the AC's forward material (fp 3b3ac81) multiplies the
  diffuse texture by interpolant tc[5] (vertex output o12) and others; the vertex program was not
  usable (all draws' vp files had one name, the last draw overwrote it). Fixed: vp_<draw>.hlsl,
  and vc_<draw>.txt now ends with the vertex attributes. One more dump needed.
- dump11 (run 20261217-192713, the same cutscene): the AC vertex program passes attribute v3
  (4 bytes, "vertex colour") to tc[5]; the fragment program multiplies the diffuse texture by it
  and squares the result. Its material has no paint colour constants; the Workshop material
  (fp 3b33f01) has them (constants 6 and 12, with a paint mask in t6). So a black AC in a mission
  comes from t0 or v3. F9 now also writes level 0 of the DXT textures (raw_*.bin) and the byte
  ranges of 4-byte attributes (end of vc_*.txt). Needs a dump of the user's own black AC in a
  mission (the cutscene AC may be black by design).
- dump13 (run 20261217-193323, the user's AC in a mission): every colour texture of the AC (DXT1,
  e.g. 0xce070400, 0xce17a180, 0xce956200) holds only the blocks 00000000 ffffffff (black), the
  normal maps next to them are good, v3 is white. So the baked paint textures are never written.
  Now in the tree (not committed): a write watch on 0xce070400 and 0xce17a180 (end of
  renderer.cpp, log lines "texwatch" with the writer's stack as acvd.exe offsets). Also on the way:
  2026-12-14 "Rendered surfaces read by RSX transfers" (same kind of bake, fixed for NV3089).
- Run 20261217-195001 (watch): the two AC textures are filled by the SPU program
  spu_c_74f8e1c5d3a1808a with black blocks, so its input is black. Surface read-back before RSX
  transfers (renderer_surface_read, off since b1d9094 for a device removal at mission entry) is on
  by default in the tree for a test (ACVD_SURFACE_STORE=0: off; local/run_surface_store_off.bat).
  SPU DMA from surfaces does not go through it.
- Surface read-back on by default did not colour the AC (run 20261217-195739); reverted to off. The textures are written once at load and never again. Added a DIAG in spu_channels (log lines jobdma): the DMA reads of the job before it writes the two textures.
- Run 20261217-200329 (jobdma): the job only copies main memory 0x32336e60 to the texture; the source already holds the black blocks. Now watched: 0x32336e60 too (writers and file reads).
- Run 20261217-200856: the buffer 0x32336e60 is reused; SPU program spu_c_d63f19314c4534f7 writes into it shortly before the copy. Now logged: DMA puts of the black blocks into main memory (jobdma ... BLACK) and the writers just before the buffer turns black (texwatch before black).
- Black blocks come from the game's own CPU recolour of the AC textures: f_0148bf20 (DXT1 blocks from two paint colours), called by f_0148bb90 (0x0148bea0). DIAG: local/gen/spu untouched; local/gen/ppu/ppu_gen_230.cpp calls acvd_diag_paint (original in local/diag/ppu_gen_230.orig; restore after), log lines 'paint'.
- paint log (run 20261217-202434): every call of f_0148bf20 gets black colours; the code around it (f_013e63cc -> f_0148e1d0 -> f_0148ca68) reads as a DXT compressor, so its source pixels are probably black. DIAG acvd_diag_src at f_013e63cc (ppu_gen_222.cpp, original local/diag/ppu_gen_222.orig), log lines dxtsrc.
- dxtsrc log (run 20261217-202950): the compressor's source is a stack block, black, filled by f_013d6158 from its R8 image. DIAG moved to the entry of f_013d6158 (log lines compose), caller f_0125e6bc (layer table of the object: pitch, pointer).
- ROOT CAUSE of the black mission AC (compose log, run 20261217-203457): the game composites the AC texture on the RSX into a main-memory surface (ea 0x38800000 = io 0x00100000), waits for the label and DXT-compresses it on the CPU; our surfaces stay on the host, so it read zeros. FIX: main-location surfaces are stored to guest memory before label/reference writes (renderer_store_main_surfaces, ACVD_MAIN_SURFACE=0 off). TexWatch, jobdma and vfs diagnostics removed; compose hook (ppu_gen_222) still in; paint hook removed.
- Black AC: confirmed by the user in a mission (run 20261217-204154: 100+ surface stores, composer input nonzero, 0 errors): the AC has its colours.
- Emblems empty (user screenshot after the black-AC fix). Likely the NV3089 copies from rendered surfaces (2026-12-14: 0xc2ff0000 -> textures, zero without the store). Surface store on by default again (ACVD_SURFACE_STORE=0 off; local/run_surface_store_off.bat); waiting for the user's run. Watch for device removal (the 2026-12-14 reason it was turned off).
- Emblems: confirmed by the user with the surface store on by default. Next: the pink glowing AC in the workshop (the effect grows with time, user screenshot).
- Pink AC (user dumps 15 normal / 16, 17 pink, run 20261217-210548): the AC draw (fp 0x3b33f01) has identical fragment constants, the same fp, vertex constants differ only by the camera angle, t6/t8/t10/t11/t12 equal, and the AC's colour textures hold the SAME bytes in guest memory (only their addresses differ: bd85100.. normal, ba01100.. pink, also seen in a normal run). Yet the HDR scene differs (R mean 22 vs 54 before post). Hypothesis: the host texture cache holds an older texture for the reused address (stale), guest memory is right. DIAG: frame dump logs texcheck lines (cached upload hash vs guest memory hash). The user also sees brightness/contrast cranked briefly when leaving the menu (exposure adaptation?).
- Texcheck (run 20261218-055741, dump18 = the AC blown out to white this time): 565 texture checks, 0 stale: the texture cache is NOT the cause of the pink AC. The AC draw's fragment constants are identical again (normal, pink, white), so the varying input must be the vertex data (skinned by SPU Edge jobs; the native JobQueue runner d6e2822 is new) or something not yet logged. DIAG: the frame dump now logs min/max/mean and bad values of every float vertex attribute (vc_*.txt, lines "floats").
- Dumps 19 (normal) / 20 (pink), run 20261218-062201: the AC draws' vertex floats are sane (no NaN, positions and normals in range), vertex constants differ only by the camera, fragment constants, programs and texture bytes the same, no stale texture. Different parts of the AC use different draw numbers in the two frames, so compare by part. Observed: the normal frames sample t3 = surface c62fc00, the pink ones c2abc00 (two pairs; both surfaces are near black). Next DIAG: the full texture descriptors (remap, address, filter, control0, border) in the frame dump log.
- Dumps 21 (normal) / 22 (pink), run 20261218-063819: same pose and camera. All 31 AC draws (fp 0x3b33f01): identical texture descriptors (remap, address mode, filter, control0, border, mips, pitch), identical constants and programs; level 0 of t0 (DXT5) and t1 (DXT1) byte-identical although at different addresses (bd85100/bc83000 vs ba01100/b8ff000). Remaining suspect: the mip levels (8 of them) of the AC textures, built by the CPU DXT compressor from the RSX-composited surfaces (main-memory surface store). DIAG: the frame dump now writes all levels of each compressed texture.
- Dumps 23 (normal) / 24 (white), run 20261218-064934: all mip levels of every compressed AC texture are consistent in both (per-mip mean colours checked with local/diag/mipmean.py; the textures are healthy). Pink/white is therefore not texture contents, not stale cache, not vertex data, not descriptors. Left: what the GPU actually holds (constant buffer, sampled surfaces) versus the RSX-side values. DIAG: the frame dump now reads back the GPU fragment-constant buffer for every draw and logs "fpconst check ... N differ".
- Dumps 26 (normal) / 27, 28 (pink, 28 in photo mode), run 20261218-070918: fpconst check 989 draws, 0 differ (GPU buffer = RSX side): not an upload bug. The frame log only listed the first 48 of the AC shader's constants but the shader reads c[90]; the lighting (sun, ambient) constants live above 48. Now all are logged.
- FOUND (dumps 29-32, run 20261218-072741; 31 normal, 32 pink; all 92 fragment constants of the AC draws compared): the only difference is constants 63, 64, 65 of the AC's fragment program 0x3b33f01: 0,0,0,0 in the normal frames, junk in the pink one ((0.011,0.0101,0,0.376), (-0.0894,0.00996,0,0.329), (61.5,0.0101,0,20.9)); the shader lights the AC with them (61.5 and 20.9 = a huge light = the red/white blowout). The constants are patched by the game into the program image in guest memory: who writes the junk? DIAG: ConstWatch (read-only page + VEH) logs the writers ("cwatch" lines) when constants 63..65 turn nonzero.
- ConstWatch first run (20261218-075132): crashed at once: the page of the AC shader (0xc3b34000, video memory) was written by the RSX FIFO thread (a host thread; the runtime's fault handler calls that fatal, and my handler was registered behind it). So the program image with the constants is written by the RSX (an NV0039 copy from main memory into video memory), not by a guest thread. Handler now registered first; buffer_copy logs (cwatch "RSX copy") the copies over the constants with the source address and the values.
- ConstWatch run 20261218-075632: the AC program image exists at several addresses (0xc3b34d30 zeros, 0xc3b41a20 legit 1,0.5/1,0,0,0): the first detector (any nonzero = junk) toggled per draw and filled its 40-line cap in 1 s. Rewritten: per-address state, logs only changes, up to 16 pages.

## Open: guest crash in a mission (2026-12-18, to solve later)
- Run 20261218-080532, 649 s into a mission: host exception 0xc0000005 in the guest thread 0x10000b7 'CollisionSystem', in recompiled f_00b715e0 (+0x1c6): "guest read at 0x00000087 (outside all areas)" = a null pointer plus 0x87 read. Registers: r4 = r10 = 0x312883b0, r11 = 0x312ce690, r3 = 0xd0ed87dc (stack); guest backtrace 00c78518 00af9a60 00afa9e8 00b9c27c 00c73790 009f60b0 00c73b30 009f55ec 00c813c8 00c878a4. Not caused by the ConstWatch diagnostic (it watches two video-memory pages only).
- Same family of crashes earlier: 20261215-091344 (DrawThread), 20261215-134440 and -152232 (MOMainThread), 20261217-194445 / -194650 (FileMan, 37-62 s; most likely not one of them, see 2026-12-23). Unknown whether one cause: look at what f_00b715e0 reads at +0x87 (which structure, who should have filled it), and whether a job or a race (ACVD_JQ_NATIVE, FMOD core choice) is involved. Test the same mission with local\run_jq_off.bat.
- ConstWatch run 20261218-083824 (the AC went pink in it): at 289.9 s constants 63..65 of the program image at 0xc3b34d30 changed from zeros to (0.011,0.0101,0,0.3755 | -0.0894,0.00996,0,0.329 | 61.49,0.0101,0,20.855); the image at 0xc3b41a20 got (61.49,0.0101,0,20.855) in slot 63. The writer is the RSX FIFO thread, NV308A inline_color (rsx_methods.cpp:118) from execute_method: the game patches the program constants with inline transfers, so the junk is in the game's own command stream (its CPU/SPU-side source). DIAG: when the block appears, the guest memory is scanned for other copies of its last 16 bytes (the source buffer).
- Run 20261218-085134 (pink again): constants 63..65 turned to (2.288,0,0,0.763 | 2.007,0,0,0.669 | 92.94,0,0,30.98) at 291.2 s (the earlier run: 61.49.. at 289.9 s; both ~290 s into the session, values differ per run, x = 3 w each: not constants but a computed value). The shader uses them as three dot products of a vector (R.h[8]) = a colour/ambient transform; normally zero. Scan: the last row's 16 bytes also exist at guest 0x3047fd10 (and 24+ copies in 0x36e1xxxx..0x36eaxxxx = a pool): the source is game memory computed by the game. DIAG next: watch the page of the first copy and print the surrounding floats and the writers.
- Runs 20261218-090112 / -083824 / -085134: the junk always starts right after the garage is ENTERED again (emblem stat scan, threads Decoretion / AcModelResource / Garage/GarageSelectScene, then cellGcmSetFlipMode(2)), not at a time (289.9 s, 291.2 s, 1003.2 s). The first garage visit has zeros. Two runs gave identical junk (61.4901...), one a different one (92.94). Master copy of the matrix at guest 0x3047fd10 (stable address), layout: 0x3047fd00 = (0.5,0.5,0.5,1), then rows c65 (61.49,0.0101,0,20.86), c64, c63, then denormal-looking integers: a lighting/ambient object that is rebuilt on every garage entry (it looks like stale heap content). Page writes seen: object constructor f_0104ad80 (render thread). DIAG: spin-watch of page 0x3047f000 for writes to 0x3047fd00..d80 from the start, printed at the onset.
- Run 20261218-092401: junk (0.251,0.0101,0,0.295 | 0.132,0.00996,0,0.256 | -60.84,0.0101,0,61.63) at 375 s: different again; the source scan did not fire (its range test was too narrow): fixed. The pattern in every case: columns 2 (0.0100933 / 0.00996225) and 3 (0) fixed, x and w vary.
- Run 20261218-093348: master rows at 0x3047fd10 (57.97/22.30, -3.14/2.31, -2.78/1.43) were NOT written in the last 60 s before the onset (only 0x3047fd48/4c by thread 14776) so they are older; the watch now keeps every write to the rows (any age).
- Run 20261218-094930 (pink after the mission round trip): the rows at 0x3047fd10 are written by a vector function f_01200b24 (called from f_01200ca0 <- f_011d73d8 <- f_010489a8 <- f_011d8960 <- f_00fdf934; in ppu_gen_200.cpp): out0..2 = (c0 - c1)*mul, (c2 - c3)*mul, (c4 - c5)*mul from six vectors at r3 (an ambient cube: +X,-X,+Y,-Y,+Z,-Z colours), out3 = (sum + add)*k; 'stvx' stores to r4. It is called about every 10 s. So the junk is junk in the six input colours (R and A channels huge, G ~0.01). DIAG: acvd_diag_amb in ppu_gen_200.cpp (original in local/diag/ppu_gen_200.orig) logs 'ambcube' lines: the six inputs, the constants and the outputs.
- Run 20261218-100445 (junk at 462.1 s, after the round trip): f_01200b24's input (a stack buffer, six vectors) = in0 (124.0,0.889,1.127,1.5625), in1 (1795.8,2.83,1.93,0.977), in2 (0.0202,0.0199,0.0202,0.078), in3..in5 zeros; before it (the first garage visit and all earlier calls) all zeros. => out rows (-835.9,0.0101,0,320.0 | -0.97,0.00996,0,0.623 | -0.404,0.0101,0,0.514). The six colours are filled by f_01200ca0 (calls f_01262df0 per face, then a virtual fetch that writes the vector at r1+224..304; the object comes from the ambient probe data; f_01201158 decodes RGBE bytes: fcfid(byte)/F10 etc.). So the fetch returns junk for faces 0..2: stale/uninitialised probe data after a mission. DIAG: acvd_diag_pre/post around the six virtual fetches ('ambcube ... fetch fn obj args -> out'), in ppu_gen_200.cpp (original: local/diag/ppu_gen_200.orig).
- Run 20261218-102037 (junk at 828.0 s): the six colours are read by f_01201158 (RGBE decode of 8 texels, stride 512) straight from RSX VIDEO MEMORY: face 0 from 0xc485e780, face 1 from 0xc487d780 (stride between faces 0x1F000), i.e. the game reads back, with the CPU, an image the RSX is supposed to have rendered or that was uploaded there (the probe / env capture; near the env cube t8 at 0x4840780). Decoded (124.045,0.889,1.127,1.5625) and (1.065,1.069,1.106,1.719) for faces 0 and 1, face 2 (0.0202,0.0199,0.0202,0.078), faces 3..5 not fetched => zeros. The same numbers appear in different runs: the bytes in that VRAM area are deterministic leftovers. In the normal case the whole area is zero. Hypothesis: our guest VRAM keeps content that the real RSX would have overwritten (a render target in that area that we only keep on the host GPU) or the game expects it zero. DIAG now: the 8 source rows are dumped when a fetch is junk, and the pages 0xc485e000.. 0xc487e000 are watched from the start (writers printed).

## Fixed: the AC glowing pink / blown out white in the workshop (2026-12-18)
- Cause: the workshop's environment capture (surface t8, a 128x128 cube rendered by the RSX into video memory at 0x4840780) is read back by the game's CPU: f_01201158 decodes RGBE texels from video memory (0xc485e780, 0xc487d780, 8 rows with pitch 512) and f_01200b24 turns six such colours into three lighting rows that the AC shader 0x3b33f01 reads as fragment constants 63..65. Our rendered surfaces lived only on the host GPU, so guest video memory held zeros on the first visit (no ambient light: the 'normal' look) and the leftovers of the mission's textures after a mission: junk like (124, 0.89, 1.13, 1.56), (1795.8, ...) => rows with 61..835 => the AC blown out. The junk did not depend on time but on re-entering the workshop after a mission.
- Fix: the label/reference-time surface store (ACVD_MAIN_SURFACE) also stores the small video-memory surfaces (<= 128x128, R8G8B8A8). Verified in run 20261218-104419 (user played several workshop/mission rounds, the AC stayed fine): the six colours are now real (0.1..4.9) and the lighting rows stay below 3.6. The AC lighting is now the real ambient light, not zero: slightly different look than before. Off: ACVD_VRAM_SURFACE=0 (local/run_vram_surface_off.bat).
- Diagnostics (frame dump F9, ConstWatch, ambcube hooks): removed; the full diag renderer is in local/diag/renderer_diag_pinkac.cpp (.patch), the hooked generated file's original in local/diag/ppu_gen_200.orig.

## 2026-12-18: native runner profile in combat (run 20261218-114801, the user playing; jq_native.cpp diag, not committed)
- Combat windows (95-190 s, 289-400 s): 23.8 fps mean, min 14.5; machine CPU 81-85%.
- Runner threads (4): busy in jobs 63-85% of their time, of which job code ("steps") 44-59% and WAITING FOR THE RING TURN (the output transaction must be in push order) 17-27%; waiting for work 13-36%. Per job 120-145 us (steps 75-95 us). 20-30k jobs/s.
- So a fifth of the runner's thread time is the ring-turn wait, which spins (4000 pauses, then SwitchToThread) on a machine that is at 85%: a core's worth of spinning. Option ACVD_JQ_TURNWAIT=1: spin 300 pauses, then WaitOnAddress on alloc_next (woken by alloc_pass when a waiter exists). Not measured yet.
- The per-chunk table did not print (the '% of' in the log text was read as a format): fixed for the next run.
- Runs 20261218-121703 (turn wait spinning, 4.5 min, 8 heavy windows) and -122206 (ACVD_JQ_TURNWAIT=1, 6.9 min, 18 heavy windows), the user playing, mission not confirmed the same. Heavy windows: fps 18.4 (sd 2.3) vs 22.7 (sd 9.4: mixed scenes, not comparable); machine CPU 79% vs 70%; ring-turn wait 26.6% vs 21.7% of runner thread time; waiting for work 18% vs 28%; per job 107 vs 114 us. The sleeping wait frees ~9 points of machine CPU but no FPS gain is shown: the keep criterion (3 pairs, same mission, +3% and 2 sigma) is not met. Reverted, patch in local/diag/jq_profile_and_turnwait.patch (profile + option).
- Job code by chunk (share of step time, 5 combat windows): 0x8000 (SkinVertexes, native) 27.2%, 0x6700 17.0%, 0x6a00 12.9% (the integer +0x69F0), 0x5400 11.1% (cull, native), 0x4500 8.6% (transform, native), 0x7500 8.5% (DecompressVertexes), the rest ~1% each. 0x6700 is far above the earlier estimate (3.5-3.9%): next native candidate.

## 2026-12-18: +0x6768 is a zero fill; native (ACVD_EDGE_FILL=0 turns it off)
- Disassembled with local/diag/tools/spudis.cpp (a tiny SPU disassembler on src/spu/spu_isa.cpp; build with the toolchain clang++). LS 0xe368 (slot A) / 0x3aa68 (slot B), 0x78 bytes: memset(0) of $7 quadwords rounded up to 16 (256 bytes per loop turn, 16 STQD) at $3; $5 != 0 goes to the second, general path (0xe3e0..0xe5ec: bit-field stream code, not hot: bin 0x6800 < 0.3%). So the 17% in the bin 0x6700 was this loop (each turn is a chunk entry), not a decompressor.
- Native: memset on the LS + note_ls_write, registers $3 $4 $5 $6 $7 $20 exactly as the SPU code leaves them (all lanes); declined for $5 != 0, count 0 or > 16384, or a range that leaves the LS. --edge-selftest: 4000 calls per slot (363 declined as expected: non-zero fill values), whole LS and all 128 registers equal, 0 differ; the other tests unchanged (the fill test runs last so their random sequences stay as before).
- Side finding: with the fill test running FIRST (a shifted random sequence) the cull test showed 1 differ in 3M triangles (slot A, case 3825: 730 triangles, mode 2, fmt 6, kind 3: pc 07d90/07d90, r80 0x68a vs 0x687, registers differ); the usual sequence: 0 differ. A rare latent difference in the native cull loop, not investigated yet.
- Not yet played: FPS A/B with local\run_edge_fill_off.bat (the fill off) vs run.bat.

## 2026-12-18: DecompressVertexes, 16 bit position loop (+0x75c0) native (ACVD_EDGE_DECOMP=0 turns it off)
- The 0x7500 bin (8.5% of job code time) is a loop of 8 vertices per turn: 48 bytes (24 u16) -> 8 shuffles with zero bytes (u16 -> word) -> CUFLT (scale 1) -> FMA with $12 (scale) and $13 (bias) -> 8 quadwords {x, y, z, 0}, 128 bytes. Code +0x75c0..+0x766b (172 bytes, hash 0xe81654427e5e78ad); $14 source, $16 destination, $15 turns left; the shuffle controls are in $17..$24.
- Native: all turns but the last (the SPU code does the last one, so every temporary register ends as the SPU code leaves it); declined if a control byte does not zero the high half of a word, for fewer than 2 turns left, or for overlapping/out-of-LS ranges. The hook sees the loop head only after the first turn (the first entry falls through), so the first turn also stays with the SPU code.
- Test (--edge-selftest): reference = the loop's instructions one by one with ops::shufb / float(u32) / FMA with xf_fix, all turns but the last; 3000 calls per slot (230 declined as expected: broken controls), the whole LS region and all 128 registers equal. (Running the SPU code to the loop end was not possible: the compiled chunk contains the whole function.)
- First A/B (20261218-135845 / -140236): the hook never fired. The loop head +0x75c0 is a chunk entry, but the dispatcher only sees pc at chunk boundaries and the loop is entered from inside the chunk at +0x7580 (the return address after the third helper call, a real boundary). Fix: the hook is now at +0x7580 and does the 16 setup instructions (+0x7580..+0x75bf) itself too, then all loop turns but the last, and leaves pc at +0x75c0 for the SPU chunk. Hash over +0x7580..+0x766b (236 bytes). Self-test now covers setup + loop: 3000 calls per slot, 0 differ.
- Second A/B (20261218-141351 on / -141709 off): the hook fired (2.1M calls, 140M turns, ~67 turns per call; 0 errors) but FPS did not rise: on 20.15 (median 18.45, sd 4.3, 22 samples), off 22.76 (median 21.50, sd 5.0, 22 samples); the difference is within the noise and not a gain. Dropped by the rule (below 3% and 2 sigma): the patch is in local/diag/decomp_loop_native.patch, the code reverted. Likely reason: the loop is ~8% of job code time by the profile's bin attribution, but one SPU turn is only about 30 instructions of vector code that the host already runs fast; the saving is small next to the 10 s noise.

## 2026-12-18: paired A/B inside one mission (ACVD_AB=1, local\run_ab.bat)
- src/runtime/ab_switch.h: with ACVD_AB=1 the Edge hooks (normalize, transform, skin, cull, fill) go on and off every 30 s (ACVD_AB_PERIOD seconds; ACVD_AB_SCOPE=all also toggles the render ring and the FMOD hooks), starting with "on". The watchdog logs each switch ("perf ab: the native SPU hooks are now ON/OFF") and every 5 s perf line ends with " ab on" / " ab off" / " ab mixed" (the state changed inside that window). Off unless ACVD_AB is set: no cost otherwise (one relaxed load per hook call).
- Report: `python -I local/diag/perf_tools/ab_report.py <run>/acvd.log [min_jobs_per_s]` takes the busy (combat) clean windows, prints the mean +- standard error for on and off, and the paired difference over neighbouring 30 s blocks with its sigma. The window is 5 s (the perf log period), not 10 s.
- Headless check: switch every 7 s, labels and switch lines as expected, 0 errors. Not covered: the jq native runner (ACVD_JQ_NATIVE) is not toggled, a switch while jobs run is safe since every hook is stateless per call and checks the code hash.

## 2026-12-18: ACVD_JQ_VERIFY (job self-check) and what it found
- ACVD_JQ_VERIFY=N (default off; local\run_jq_verify.bat sets 1): every Nth job of the native runner runs twice from the same local store: first normally (native Edge hooks), recording its DMA writes (EA + bytes), its DMA reads and its atomic commands (GETLLAR data, PUTLLC data and result); then a reference run on another Thread with `no_native` (step() skips the Edge hooks) that replays the recorded reads and atomic results, writes nothing to memory and records its own writes. The two lists of writes must be equal, the replay must consume every recorded read and atomic command. A reference run that diverges (a replay mismatch or 3M steps) stops itself, so a divergence cannot hang the output ring. Log: "VERIFY: N jobs checked against the SPU code, M differ" every 5 s, and per divergence (first 12) the write that differs or the two sets of last MFC commands. Costs about 3x the job time (the game runs at ~6 fps in the garage scene).
- Two sortie runs on the test profile (20261218-152510, -153308): 2.4M and 4.8M jobs checked, 8 and 19 differ (about 4 per million), no job with different output data in the same write sequence; failed 0, no stall after the guard. Every divergence has the same signature: replay "reads 3, replayed 2", the reference run stops after the output ring's PUTLLC, i.e. the PUTLLC line (the size the job reserves in the output ring) differs between the native and the SPU path. The size depends on how many triangles the cull keeps, so this is a rare difference in the native Edge cull loop: the same as the one self-test case seen when the random sequence shifted (cull case 3825: 730 triangles, mode 2, fmt 6, kind 3, r80 0x68a SPU code against 0x687 native). 4 in a million jobs, the native version keeps or drops a few triangles differently. Not fixed yet.
- First version of the check compared EAs only and flagged thousands: the output ring state is read by plain DMA GETs, which differ between the two runs unless replayed: the replay of reads fixed that.

## 2026-12-18: SPU modules not in the game files (the 264 records outside data/spu_manifest.txt)
- local/spu_cache has 5305 records; 5041 are found byte for byte in eboot.elf or lle/*.elf and are in data/spu_manifest.txt. The other 264 are variants of one SPU module loaded at LS 0x1b218..0x245a4 (about 37 KB, 289 entry points, 137 distinct code ranges; different records are different stages of its discovery). Their code is in none of the prepared files, nor (32 byte head searched) in any file of the disc including the 5.5 GB bind\dvdbnd_layer0.bdt: the bytes are packed in the archives or made at run time.
- Hotness (temporary counter on chunk entries unique to these records, patch local/diag/ovdiag_spu_interp.patch): 2.5% of the SPU chunk runs in the garage scene and sortie (2.5-2.6% per 5 s window). Not hot, but not nothing: without these records that code runs interpreted until it is collected.
- No file offsets can describe it. What the launcher could do: nothing ahead of time without unpacking the game's archives (the format is not implemented); the runtime's own way (--spu-collect records, then acvd-spurecomp) is how it is covered on the developer's PC. Open: whether the runtime should collect it by itself on the player's first run and translate it for the next start.

## Стан на 2026-12-18 (зупинка посеред пунктів 1–4)

**1. Розбіжність відсікання (JQ_VERIFY, ~4 на мільйон завдань).**
- Самотест відтворює її лише з «дикими» індексами вершин (випадкове 16-бітне значення поза масивом): `ACVD_SELFTEST_ONLY=cull ACVD_SELFTEST_SEED=3|4|6|8 acvd.exe --edge-selftest` дає 1–2 різниці; з `ACVD_SELFTEST_NOWILD=1` — 0 різниць на 8 зернах. Отже різниця в порядку читання вершин відносно запису результату, коли адреса вершини потрапляє в область індексів/виходу.
- Нові перемикачі самотесту (лише діагностика): `ACVD_SELFTEST_ONLY=cull`, `ACVD_SELFTEST_SEED=N`, `ACVD_SELFTEST_NOWILD=1`; при розбіжності друкується перший відмінний вихідний трикутник і його вершини.
- Незакомічена правка в `cull()` (edge_native.cpp, цикл груп): маска наступної групи рахується до запису поточної (конвеєрний порядок). НЕ перевірена: збірка впала, бо acvd.exe був запущений. Перевірити тими самими зернами; якщо не допомагає — повернути, як було.
- **Важливо:** прогін `ACVD_JQ_VERIFY=1 ACVD_EDGE_CULL=0` (лог 20261218-160143) дав ті самі ~21 розбіжностей на 5.3 млн завдань при нуль рідних викликів відсікання. Тобто відсікання, ймовірно, НЕ причина реальних розбіжностей у грі. Рішальний експеримент: `ACVD_EDGE_NATIVE=0` + verify (запущено, результат у лозі найновішого каталогу `local\runs`). Якщо й там розбіжності — причина в самій перевірці/кільці виводу, а не в рідних хуках.

**2. Гараж 0 fps (лог 145954).** STALL 206.9 с був від першої версії verify (повисання еталонного прогону, пізніше захищено лімітом). STALL трапляється й у прогонах без verify (десятки логів 12-17/12-18, 1–8 разів за сесію, власні прогони користувача), тож це окрема стара проблема кільця, не гараж. Не відтворено без verify; не перевірено навмисним прогоном ≥250 с.

**3. 264 записи SPU при першому запуску.** Не зроблено. Основа: `--spu-collect` пише `<data>\spu_cache`; лаунчер (setup.cpp, крок kSpu) стирає spu_cache і збирає з маніфесту; план: гра збирає під час першої сесії, лаунчер після виходу (WM_GAME_EXIT) пропонує «Оптимізувати» = `acvd-spurecomp` + збірка. README описати.

**4. Блокери релізу.** `tools/release/export.py` відсутній у репозиторії (CMakeLists.txt:170 і лаунчер на нього посилаються). `data/shader_manifest.txt` відсутній (старий був від AC4 і видалений); `acvd-recomp/gen_shader_manifest.py` — заготовка з «placeholder» магіками; шейдери ACVD лежать в архівах, не серед 57 файлів диска, тож потрібен інструмент, що шукає байти з `.shrec` (`--shader-collect`, зараз 8 записів) в архівах. `release-checklist.md` не існує; статус блокерів — `notes/plan.md`.

**Результат рішального прогону (лог 20261218-161349):** `ACVD_JQ_VERIFY=1 ACVD_EDGE_NATIVE=0` (жодного рідного хука): 3,89 млн завдань, 8 розбіжностей, ті самі ~2 на мільйон. Отже розбіжності НЕ від рідних Edge-хуків (відсікання теж: прогін з `ACVD_EDGE_CULL=0` дав те саме). Причина в самій перевірці (еталонний прогін не відтворює стан кільця виводу точно) або в справжній залежності завдання від часу. Правку порядку в `cull()` відкочено як непотрібну. Рідне відсікання лишається як було; дикі індекси в самотесті — штучний випадок.

**Пункт 3 (записи SPU, зроблено):** гра, запущена лаунчером, пише `--spu-collect --spu-cache <data>\spu_collected` (новий прапор `--spu-cache`, типово як було `<data>/spu_cache`). Крок kSpu копіює ці записи в `spu_cache` разом із маніфестними й транслює все; хеш імен записів у штампі кроку → зміна набору веде до повторного кроку й перебудови гри. Після виходу з гри лаунчер питає «Translate them now?» (раз на кількість; «ні» → More > Rebuild the game). Перевірено лише збірку й прийняття прапора в headless (0 записів: там усе покрито). НЕ перевірено: повний цикл у лаунчері (потрібен чистий каталог/інший ПК), додати до `notes/launcher-e2e-test.md` кроки: зіграти сесію, перевірити `spu_collected`, відповісти «так», побачити в `launcher.log` рядок «SPU code the game recorded…».

## 2026-12-23: jobs set aside at the output ring (jq_native.cpp, ACVD_JQ_PARK=0 turns it off)
- The output ring transaction must be made in push order. A thread whose job got there early used to
  spin until its turn. Now it waits ~4 us (100 pauses), then stores the job in `parked[seq]` and takes
  the next queued one. 3 job states (local store, registers) per thread; the start window is 3 per thread
  (2 without it).
- Hand-over: whoever passes the turn on (alloc_pass) looks at `parked[alloc_next]` before anything else and
  finishes that job; the thread that sets a job aside looks again after storing it. Both sides are
  sequentially consistent, so a job whose turn has come cannot be left behind. A job is only set aside
  before its transaction, never inside it.
- The native Edge hooks kept their "code checked" memory per host thread, assuming one SPU thread per
  host thread. Each job state now has its own (edge::bind_code_cache).
- ACVD_JQ_VERIFY runs without it (the check needs the job to run in one piece).
- Arena: ~28,000 of ~47,000 jobs/s are set aside; 0 errors, 0 missed audio blocks. The STALL snapshot
  now also shows how many jobs are set aside.

## 2026-12-23: sound breaks in mission m3500: FMOD's SPU thread is full (known, not new; fixed below)
- The user's 18 min session with the sleeping idle kernels and the set-aside jobs (20261223-174406,
  4 sorties, no errors, no STALL): m3100, m3230 and m3530 fine, in m3500 about half of the blocks missed from the
  first seconds on, at 27-30 fps and only 42-51% machine CPU; FMOD's SPU thread at 92-99%.
- The same mission lost 32% of its blocks on 2026-12-17 (20261217-161858), before both changes. The
  other missions of ~50 older sorties are at 0-3% (m3130 once 8%). So the load is the mission's own
  sound (its mix does not fit into one SPU thread), not the machine's load.
- (Wrong guess, see the next section: the code was interpreted.)
  local/diag/perf_tools/audio_by_mission.py lists missed blocks per sortie.

## 2026-12-23: m3500's sound fixed: FMOD's SFX reverb had no compiled version
- Profile of FMOD's SPU thread in m3500 (local/diag/fmod_prof_v4_diag.patch, run 20261223-184405): 56-60%
  of the thread in the interpreter, 56% of the blocks missed. The only uncompiled code was the sfxreverb
  DSP plugin (EBOOT EA 0x1c52b80, entry vaddr 0x2c40, LS base 0x1dd40, so LS 0x20980: the address in the
  warning "runs code without a compiled version" of every m3500 session). It had never been collected.
- Its record was built from the EBOOT without a collection run (local/diag/perf_tools/plugin_record.cpp:
  the closure of the entry, then sweeps for functions reached only through pointers) and added to
  data/spu_manifest.txt (+1 record, 5042 verified equal), so players get it with the next build.
- After (20261223-190704, m3500, 85 s): 0 blocks missed, interpreter 0%, the reverb 5.4% of the thread,
  the thread ~69% busy; no error. The user: sound fine.
- Lesson: check the log for "without a compiled version" first. Still seen in some sessions, not FMOD:
  the job threads from 0x0f744, SPURS kernels 1-3 from 0x00a00 / 0x07c00 (not collected yet).

## 2026-12-23: effects through walls and missing sun shadows: color memory used as a depth buffer
- The game draws the scene's depth, reduced to 640x360 and 320x180, as A8R8G8B8 color (0x30e0000 and
  0x3210000 in the frame dumps), then binds the same memory as the Z24S8 depth buffer of the half-size
  passes: the sun's shadow mask and the effects (smoke, dust, part of the booster glow). We created the
  depth surface anew, cleared to the far plane: those effects were never hidden and the shadows never drawn.
- Fix (from PR #2 by WhoseverPainter): the color texels become the depth when the surface is bound as
  depth (color_to_depth, renderer.cpp). Stencil stays 0. ACVD_COLOR_DEPTH=0 / ACVD_AB_SCOPE=cdepth.
- Arena, switch on/off inside one run (20261223-192913 and the next one): with it the AC's leg hides the
  glow behind it and a wall hides the dust, the ground lies in the shade of mountains and buildings;
  without it neither. 3 runs, 18 on/off pairs: -0.06 +- 0.34 fps (other programs 9-29% of the CPU).
- The pixel-count reports suspected before were not the cause.

## 2026-12-23: the mouse in the menus
- The game starts a thread named after each scene; 'Ac4SortieScene' is a mission, any other '...Scene' a
  menu (bindings::scene_started). In menus 120 mouse counts = one 50 ms push of the left stick.
- Checked headless with the new control lines (ctl.ps1 send mouse/click/wheel/hold/release) and
  screenshots: local/diag/perf_tools/menu_mouse_test.ps1. In a mission the mouse turns the view as before.
- Not covered: the pause menu inside a mission (same scene), pointing at a line.

## 2026-12-23: the three identical crashes of 2026-12-19 were an experiment, not the port
- Runs 20261219-154457, -155303 and -161511 (folder names are UTC): "guest read at 0x1e1f0480" at
  acvd.exe+0x11d3bf right after the first native DecompressVertexes. They are the three c1 runs of
  measure_results_ceil.txt: acvd_ceil.exe with ACVD_CEIL=1, which skipped the job function +0x69F0 to
  measure a speed ceiling (local/diag/jq_chunk_profile_and_ceiling_diag.patch). The offset resolves to
  mfc_atomic in that exe. All three c1 runs crashed, all three c0 runs (same exe, without the skip) did not.
  Never committed; DecompressVertexes only happened to be the last line before.
- Other fatal errors since 2026-12-17: 20261219-083935 is PR #2's own build (0.8.0, data_pr);
  20261219-164025 is an injected FMOD failure without the fallback (fmods0); 20261218-075132 is ConstWatch.
  20261217-194224 / -194445 / -194650 touch 0xce0703e0-0xce070400, the page the uncommitted texture write
  watch protected that evening: very likely the watch.
- Since 2026-12-19 19:15 (local time): no fatal error in 32 sorties, 220 minutes of logs.
- 20261215-134440 and -152232 (MOMainThread, listed above as the same family) are FMOD's out-of-memory panic
  (heap 4133, f_012d9928, the log has the panic text), covered by the fallback of v0.1.1.
- Still unexplained, seen once each: 20261218-080532 (CollisionSystem, null + 0x87, 649 s) and
  20261215-091344 (DrawThread, f_01172f4c, null + 8, 1488 s).

## 2026-12-23/24: shader stalls
- Baseline, arena with an empty shader cache (20261223-202613): 150 shaders compiled on the FIFO thread,
  28.3 s in all, 104 of them over 100 ms; loading freezes of 8.0, 6.6 and 4.8 s.
- Change: shader_warm.cpp reads the game's own archive (4 bundles of dvdbnd_layer0.bdt, 556 programs) and
  compiles 571 variants into the cache; no manifest. acvd --warm-shaders (the launcher's shader step) does it
  before the first run: 33.5 s on 11 threads, 0 failed. The game also starts it in the background
  (lowest priority, a quarter of the threads; ACVD_SHADER_WARM=0 turns it off); 0.1 s when all is cached.
- Texture kinds are not in the program: 2D, a cube map in unit 8, by file name CubeMap*/CubeTex a cube map in
  units 0/1 and *Shadow* also a depth compare in unit 12. A unit without a texture now gets the usual kind
  (null view, zeros) instead of a shader of its own (renderer.cpp).
- First version, before that last point (20261223-203900): 24 compiles, 1.8 s in all.
- Final version, the same arena script, one run each:
  | cache at the start | compiled on the FIFO thread | time | run |
  | --- | --- | --- | --- |
  | empty, before the change | 150 | 28.3 s | 20261223-202613 |
  | filled by --warm-shaders | 5 | 0.2 s | 20261224-062607 |
  | empty, background only (done after 54 s, in the menus) | 20 | 1.0 s | 20261224-063202 |
- The ones left are not in the four bundles (small programs at 0x00a28xxx, probably inside the EBOOT); one of
  them took 635 ms on a loading screen in the last run.
- In the sortie 43 of 44 stalls fall on the script's 43 screenshots (checked by time); the other one is 3 s
  after the scene starts (278 / 609 ms), on loading. So no stall came from play itself.
- 0 errors in both logs, the screenshots look right, --edge-selftest and --fmod-selftest 0 differ. Without the
  archives --warm-shaders says so and returns 1; the launcher goes on. The launcher itself was not run.

## 2026-12-25: heavy maps (m3200, m3330): where the frame goes; shorter skin checks (dropped)
- User's 0.1.2 runs, per map (all logs): m3300 18.0, m3330 18.3 -> 23.7 on 0.1.2, m3730 18.7,
  m3200 19.9 -> 23.4, m3700 20.0 ... m3210 29.9 fps. Scripted headless route on a copy of the
  user's save (local/diag/perf_tools/m3200_run.ps1, save_user_20261225; m3200_stats.py): Story,
  area 3, mission 06-5 ("Next") loads m3200; ~75 s of scripted combat until the debriefing,
  22.7-24.9 fps mean.
- Profile (local/diag/m3200_profile_diag.patch: jq_native step/idle timers + the K0 sampler),
  12 combat windows: job threads compute 59% of their time, asleep 33%, but asleep with jobs
  queued (start window full) only 3-9%; kernel 0 waits for room in the queue 24%, TrySync 7%,
  channels 6%, the rest (~62%) its own work (0x54xx ring/handlers, 0x60c0, 0xa8xx-0xa9xx, 0x37b0).
  So most of the frame waits on kernel 0's own work; the job code limits only while the queue is
  full. Runner step time: skin (0xfc60) 35%, cull 14.5%, +0x69F0 14%, transform 11%, decompress 8%.
- In-game skin counters: ~30M vertexes/s; vertex loop 62%, normalizing 38% of skin; 1.4% of the
  vertex pairs take the narrow (SPU arithmetic) path. The tangent table of some meshes holds
  garbage (random bits): a magnitude bound on the inputs sent 2.5x more pairs to the narrow path
  in the real call (dropped at once).
- Shorter checks, bit-exact: in skin an exponent-255 input or step always reaches the result
  (each step is the next one's addend), so the three results stand for all twelve values; in
  normalize8 d2 stands for all eight. Real calls 8-10% faster; arena paired A/B (ACVD_AB_SCOPE=
  skinchk, 18 pairs, other programs 5-8%) +1.8%, 1.4 sigma: below the bar, reverted
  (local/diag/skin_shorter_overflow_checks_ab.patch). The arena is at 28-29 fps, close to the
  cap: small gains need a heavy map to show.
- Next for heavy maps: kernel 0's own work (the dispatcher's ring and command handlers).

## 2026-12-25: route to m3330; skin checks dropped for good; kernel 0 by command
- m3330 is Story mission 02 "Trickster" (area 4 "South Islands", the white shield). Other maps
  found on the way: 06-4 m3100, 06-5 and 08-8 m3200, 07-4 / 07-8 and two more m3300, two m3310,
  one m3320. local/diag/perf_tools/m3330_run.ps1 drives the menus closed-loop
  (menu/area4.ps1 reads the selected area thumbnail, menu/goto.ps1 the map crosshair, from shots;
  the mouse acts like a stick with a dead zone and acceleration). In a mission: select opens the
  mission menu (Retire); the report offers "Sortie Again". The run log can be flushed mid-run
  with a failing control shot (shot Z:/no/x.png logs a warning).
- Run 20261225-103319 (ACVD_AB_SCOPE=skinchk, period 10 s, other programs 8%): scripted combat
  sits at the 30 fps cap most of the time (mean 28.3, median 29.9); skin +3.6%, 0.6 sigma over 5
  pairs. With the arena's +1.8% / 1.4 sigma: dropped for good.
- Kernel 0 histogram (local/diag/k0_cmd_own_wait_hist_diag.patch: ring_native per-command time
  minus the time in the job queue's full spin and TrySync): iterate 9.7%; commands 53% of the wall
  time, 33.4% of it waiting for the job queue (all in c35). Own work: c35 8.1% (~4 us per batch,
  ~20k per s), c21 2.6%, c19 2.1%, c34 1.6%, c12 1.5%, the rest below 1% each; about 47% of the
  wall time is outside the ring commands (at the cap kernel 0 mostly waits for the next frame).
  No handler with a large reserve: a native c35 would save at most ~6% of kernel 0 time, the
  K0-ring about 10%; both likely below +3% FPS. Measuring them needs a scene below the cap.

## 2026-12-25: measuring without the frame cap; skin checks, third A/B; FPS stage closed
- The first uncapped run (ACVD_VSYNC_FORCE=1, --fps uncapped) stayed at 30 fps with no "sim]"
  lines: local/gen/ppu was generated on 2026-12-09, before the vsync_set / frame_dt hooks entered
  data/ppu_hooks.txt (2026-12-14/19). Regenerated with acvd-recomp emit (the launcher's
  "Translating" step, 1.5 min; 2 files changed: ppu_gen_026, ppu_gen_230; the old copy is in
  local/backup/gen_ppu_20261209). Players' installs regenerate when the hooks file changes
  (setup.cpp hashes it), so this concerned only this checkout.
- The vblank still caps at 60: display.cpp target_fps() runs at 60 outside missions and nothing
  calls gameplay_started() since frame_policy.cpp went in 5710a71 (2026-11-21). So the Uncapped
  and 120/144 settings acted as 60 in missions too. Fixed the same day (below).
- Run 20261225-110214 on m3330: 20-58 fps (median 36), game speed 1.000 in combat (the 0.81-0.99
  windows are before the sortie: see "game speed" below). Skin checks: +18.2% paired, 1.8 sigma, 5 pairs; other programs 22%,
  and the scene falls from 58 to 23 fps during the run while "on" leads every pair. Dropped for
  good (three A/Bs: +1.8% / 1.4 sigma, +3.6% / 0.6, +18.2% / 1.8).
- Rule from now on (perf-roadmap.md): FPS measurements without the frame cap.

## 2026-12-25: skin checks kept; settings above 60 in missions; game speed; branches
- Skin checks: kept on by default as a safe change without 2 sigma (the user's decision):
  bit-exact, --edge-selftest 0 differ with and without ACVD_SKIN_FASTCHECK=0; roadmap v0.3-9.
- Mission marker: frame_policy.cpp (from the ACFA port) keyed on FcsManager and *SortieScene; in
  this game Ac4SortieScene lives ~2 s at the sortie and there is no FcsManager. The thread
  CollisionSystem lives from the sortie to the debriefing (4 sorties in run 20261225-094357;
  ActivateGraphics, RAYCAST and "AI and PATH" too). ppu_thread.cpp now calls
  gameplay_started()/stopped() on its start/exit. Run 20261225-111553 (m3330, --fps uncapped,
  ACVD_VSYNC_FORCE=1): "mission started: frame rate target uncapped", menus 60 fps, the mission
  62-74 fps, 0 errors. The script's retire did not open the menu there, so the exit side was not
  seen in that run (it is the same thread's exit, logged in every earlier sortie).
- Game speed (the frame_dt hook's 5 s windows): the logs at 30 steps/s have none (the hook was
  not in that generated code), so there is no direct 30 / 60 comparison. In both 60 steps/s
  logs (-110214, -111553) game speed is 1.000 in combat except single windows (0.94-0.95) with
  one 350 ms frame; the 0.81-0.94 stretch is before the sortie (briefing and map loading,
  ~225-295 s), each window holding a 270-610 ms frame. The step is the elapsed time, capped at
  6 frames (100 ms; "clamp above 600 frames -> x6"), so a long frame loses its time beyond
  100 ms at 30 and at 60 steps/s alike: loading stalls, not the 60 Hz mode. The launcher's 60 Hz
  caption and the README stay as they are.
- Branches: perf/spu-gpr-locals (25 of 26 commits in main; the B' experiment is
  local/diag/Bprime_gpr_locals.patch and the 2026-12-11 notes) and pr2-publish-60fps (identical
  to the open PR #2 head a834c83 on GitHub; its clean worktree local/wt/pr2 removed) deleted;
  both kept in local/backup/branches_spu-gpr-locals_pr2-publish-60fps_20261225.bundle.

## 2026-12-25: graphics options (branch feature/graphics): anisotropy, render scale, FXAA; MSAA
All off / 100 % by default: the picture does not change until the player turns them on.
Checked with local/diag/graphics/gfx_shots.ps1 (headless: Workshop, Paint > Coloring, the AC Test
arena start; 60 steps/s and --fps uncapped; ~20 s of frame times in the arena) on the laptop.
- Anisotropic filtering (settings.ini anisotropy = off|2|4|8|16, launcher More menu): only guest
  textures with more than one level, mipmapped linear min and linear mag filters, normalized
  coordinates, no depth compare, 2D or cube; surfaces (render targets) keep the game's sampler.
  At 16x in the arena ~3.9M draws per 10 s used it, 0.18M sampled surfaces and kept theirs.
  The picture changes little at 720p (0.1 % / 0.7 % of pixels in the two scenes: oblique ground
  and walls). Arena 27.9 vs 29.3 fps: within the noise of 2-window runs (26.5-30.3 at 100 %).
- Render scale (render_scale 50-200, already in the port; More > Render scale in 25 % steps):
  headless runs now scale against a 1280x720 output. 50 / 150 / 200 % in the Workshop, Coloring
  (render-to-texture previews and part icons) and the arena: the same picture as 100 % at the
  other resolution, post effects, the exhaust smoke (soft particles read depth), HUD in place,
  0 errors. Cube maps take their size from the scaled surfaces (cube_from_surfaces); pixel counts
  are scaled back by the storage area (g_last_area). Not seen in these scenes: the emblem editor
  and a sun flare (the pixel-count user), so those two stay unchecked. Arena fps 29.3 / 29.5 /
  29.0 at 100 / 150 / 200 %: the arena is SPU-bound on this laptop, the GPU has room.
- FXAA (antialiasing = off|fxaa): in present_texture the copy at the render resolution is drawn
  through an edge-directed filter and the window shows it; captures see it too. Edges of the AC
  and structures smoother; the HUD text softens a little (it is in the same frame). Arena 30.3 fps
  (no measurable cost).
- MSAA (not done; what it would break): surfaces are sampled as textures all the time (render to
  texture, feedback copies, cube maps from surfaces) and would each need a resolve; depth is read
  as a texture (depth_as_color, shadow compare, soft particles), and D3D11 has no resolve for
  depth, so every depth read would need a custom per-sample shader; color-to-depth aliasing and
  CopySubresourceRegion transfers need equal sample counts; pixel counts (ZPASS) would count
  samples; alpha-tested foliage and fences would need alpha-to-coverage; memory x4 at 4x on top
  of the render scale. Estimate: several days, with a risk of new black or missing effects.

## 2026-12-25: the 266 runtime SPU records are not in the game's files, packed or not
- A clean Set up (the user's, 0.1.4) builds the 5042 manifest records; the first session then collects
  266 more (local/spu_collected) and runs them slowly until the launcher translates them: 4.5 s and 4.1 s
  stalls, 12 s at 0.01 game speed while the Workshop loaded, "LIBAUDIO DROPOUT" (run 20261225-142518).
- Searched (local/diag/spu_runtime/scan_bdt.py, 36 pieces of 32 bytes of the module at LS 0x1b418..0x24418):
  all 16931 files of dvdbnd_layer0.bdt, unpacked (BND3, DCX zlib, DCX EDGE: 9386 files, 3.3 GB, checked by
  size), zlib streams in the other files, eboot.elf, the 11 lle/*.elf, the decrypted script archives:
  0 hits. So the module is packed some other way or built in memory; no manifest entry can describe it.
- When they are collected in that run: 211 in the first 12 s (boot, before the logos), 17 more by 30 s,
  33 by 60 s (menus, Workshop), 5 at 75 s. A short headless start during Set up (like --warm-shaders)
  would collect nearly all of them before the first session; not done.

## 2026-12-25: Set up records the runtime SPU code itself (branch feature/setup-precollect)
- Step 'Prepare game code' at the end of Set up: acvd.exe --headless --seconds 50 --auto-confirm
  --spu-collect into <data>\spu_collected, its own --user folder (removed after), the launcher's limit
  120 s; then the SPU step and the game build again. Skipped when done for this build
  (state\precollect.txt), without keys.txt / decrypted scripts, or by Skip; never fatal.
- On the user's install with spu_collected emptied: the run took 53 s and recorded 263 records (the
  user's first session had 266). First version: translating them recompiled all 80 SPU units (12 min).
  acvd-spurecomp now puts each input folder's chunks into units of their own (spu_gen_1_*.cpp for the
  recorded code): 14 units compiled, the step added 3 min 41 s (17:41:09 -> 17:44:50).
- First session after it, scripted (local/diag/spu_runtime/first_run.ps1: boot, Workshop, AC Test arena,
  20 s): 0 records written, no stall over 1 s, no game speed drop, no LIBAUDIO DROPOUT (20261225-154550).
- Skip after 5 s: run ended at 14 s, Set up finished, PLAY enabled, the status says it was skipped.
  A Set up with nothing to rebuild does not run it again (89 s). Not tried: the time limit and the
  missing keys.txt branches.
- The 3-4 records the short run does not reach were put back from the first session (backup in
  local/backup/spu_collected_20261225) and translated: the install has 267 recorded records.
- The run now ends on quiet instead of a fixed 50 s: the launcher counts spu_collected every second and
  stops the game 20 s after the last new record (60 s when none comes); the game's own --seconds is 110,
  the launcher's limit 120 s. Emptied spu_collected: 62 s, 263 records (the last at 39 s game time).
  Nothing new to record: 65 s, done. Limit test (a build with the limit at 15 s): stopped at 16 s, the
  game process gone, Set up finished, precollect.txt not written, the status says it did not finish.
  keys.txt missing (a build with scripts_ready forced false): the step is skipped with its note, Set up
  finishes. Both test edits reverted.

## 2026-12-25: missions hung on NOW LOADING with --spu-collect
- The user's m3530 (story 06-5) stayed on NOW LOADING for 110 s (run 20261225-175337): 25 draws per
  frame, silent sound, no more file reads; 57 records collected at the start of the load from
  DLSpursManagerCellSpursKernel1 (LS 0x00a00..0x04610).
- Reproduced headless on a copy of the user's save (local/testuser_m3530, local/diag/m3530/route.ps1;
  the sortie map needs the left stick, added to the DIAG control file for the test only:
  local/diag/m3530/ctl_stick.patch). With --spu-collect: hangs (twice, also without the 63 mission
  records of feature/spu-manifest-mission). Without --spu-collect: loads, fight, Mission Report.
- Cause: collect() walked the whole chunk closure (~100 chunks) before checking whether the record was
  already written, at every load of the job code. Fix: hash the first chunk (the record's name) and
  skip a known one before walking. After: with --spu-collect the mission loads (up to 2115 draws per
  frame), plays and reaches the Mission Report; 395 records written.

## 2026-12-25: the mission jobs' SPU code is in EBOOT.elf; 63 records added to the manifest
- The user's first mission after v0.1.5's Set up (run 20261225-173105) recorded 63 new records at 109 s
  (mission start), from DLSpursManagerCellSpursKernel1/2, LS 0x7c00..0xa270: the "SPURS kernels 1-3
  from 0x07c00" of 2026-12-23. From then on fights ran at 17-25 fps (the code in the interpreter);
  sound had 0 missed blocks the whole session.
- All 36 sampled 32-byte pieces of that code are in the decrypted EBOOT.elf (local/diag/spu_runtime/
  needles2.py, rawscan.py). acvd-recomp/gen_spu_manifest.py over spu_cache + the 63 records: 5105 records,
  0 not found, verify through acvd-prep 5105 equal; the manifest gets exactly 63 new lines.
- Not known: whether other missions or modes run more SPU code that is not in the manifest. The
  launcher's question after a session shows them; add them the same way.

## 2026-12-25: 57 more mission records are in libsre.elf; added to the manifest
- The user's m3530 session recorded 57 records not in the manifest (DLSpursManagerCellSpursKernel1/2,
  LS 0x00a00..0x0469c, at the start of a mission load). None of their 54 needles is in eboot.elf;
  all 54 are in lle/libsre.elf (already a manifest source; raw search of local/game and
  local/decrypted, local/diag/spu_runtime/m3530).
- gen_spu_manifest.py on spu_cache + the 57: 5162 records, 0 not found, --verify 5162 equal; the
  manifest gets 57 lines, nothing else changes.

## 2026-12-25: more missions headless with --spu-collect: 178 records from m3400
- local/diag/m3530/mission.ps1 (Sortie > Story > area > map cursor by the DIAG stick command, a copy
  of the game built with local/diag/m3530/ctl_stick.patch): m3100 (area 1) recorded nothing new;
  m3400 (area 5, Europe) recorded 178 records at the start of its load (DLSpursManagerCellSpursKernel1
  52, Kernel2 1, Kernel3 125; LS 0x7c00..0x3e230), loaded and played (the collection fix holds).
  Areas 2, 4 and 6 missed their mission (cursor timing); area 7 has no story mission open.
- All 57 needles of the 178 are in EBOOT.elf. gen_spu_manifest.py: 5340 records, 0 not found,
  --verify 5340 equal; the manifest gets 178 lines.
- Map cursor speed with the stick fully pushed: ~0.30 px/ms across, ~0.39 px/ms up/down (1280x720).
- 2026-12-26, the cursor 35 px higher: m3620 (area 2), m3330 (area 4) and m3520 (area 6) loaded and
  played (1660-2030 draws per frame). m3620 and m3330 recorded the same 178 records as m3400
  (already in the manifest on this branch); m3520 recorded none. Nothing new: with the 57 + 178 the
  manifest covers the six story missions tried, one per open area.


## 2026-12-26: 100 more records from playing m3530 (06-5) with the 0.1.6 launcher
- The author's own session in story mission 06-5 (run 20261226-092249) recorded 100 records 74-82 s
  in (DLSpursManagerCellSpursKernel1 59, Kernel2 41; LS 0x0c68..0x8c5c), none of them in the 5340:
  the fight went further than the headless run, which met only the 57 at LS 0x0a00..0x469c. The
  launcher's only-new question asked about exactly these 100.
- gen_spu_manifest.py: 5440 records, 0 not found (ranges in eboot.elf, lle/libsre.elf and
  lle/libspurs_jq.elf), --verify 5440 equal; the manifest gets 100 lines. Records kept in
  local/diag/spu_runtime/m3530_play.
- Which SPU jobs run depends on what happens in the fight, so one headless pass per mission does not
  find all of its code; players' sessions keep adding a few, fewer each time.

## 2026-12-26: static survey of the SPU images in eboot.elf, libsre.elf, libspurs_jq.elf (analysis only)
Scripts in local/diag/spu_static (clos2.cpp: discover_closure from src/spu over a file slice at a
given LS base; cmpjobs.py / cmpelf.py compare with the manifest's ranges).
- eboot.elf holds 29 SPURS job binaries ("JOBCRT Ver14" header, code at +0x60; file 0x1b6c580..
  0x1c1d800) and 24 SPU ELFs (0x1b7a900..0x1c45e80); libsre.elf 2 SPU ELFs (va 0x100) plus the raw
  SPURS kernel / policy code (LS 0xa00); libspurs_jq.elf no ELF, raw job queue code at LS 0xa00.
  Every manifest range in these files lies inside one of these images.
- Coverage by the 5440 records: jobs 19 of 29 (80-90 % of each job's code bytes, i.e. all of its
  code; the rest is data), 10 jobs not at all (0x1bb0c00, 0x1bb9180, 0x1bc5200, 0x1bd4600,
  0x1bd8280, 0x1c09180, 0x1c0ff00, 0x1c14800, 0x1c18080, 0x1c1b300; ~116 KB of code). ELFs: the 4
  at va 0x3000 all covered (92-100 %, 0x1b90200 66 %); of the 20 at va 0x80, 9 covered, 11 not;
  libsre: 1 of 2. libsre/libspurs_jq raw code covered.
- Load addresses: jobs are position-independent (the same bytes run at several bases). The main
  job manager loads a job at 0x7c00 or at (0x3efa0 - size) & ~0x7f (size = header word +0x3c);
  this rule fits all 13 jobs seen at a high base. Two jobs ran elsewhere (0x1b6c580 at 0x4c00 /
  0x5800, 0x1bb3b00 at 0x6f20 / 0x37020): another manager. The va 0x3000 ELFs run at their vaddr;
  the va 0x80 ELFs run at bases the game picks at run time (0x15eb0..0x1df60 seen), not knowable
  statically.
- Entry points: a closure from the job entry alone finds 2-4 chunks (crt0 calls main indirectly).
  Adding every function prologue (stqd $lr,16($sp) = 0x24004080) and every word after bi $lr as
  starts covers 98-99 % of the recorded bytes of 17 of the 19 jobs (0x1b6fc00 90 %, 0x1b6c580 70 %);
  ~5 recorded entries per job (mid-function resume points) are not found.
- Estimate for translating the 10 uncovered jobs at both main slots: ~105 KB of found code per
  slot, ~53 k instructions in all, +5 % on today's 997 k (5440 records, 82 units); Set up's SPU
  build ~ +0.5-1 min on a first full build. No manifest change made.
- Done the same day as acvd-prep spu-jobs (src/prep/spu_jobs.cpp), run by Set up after spu-records:
  JOBCRT jobs in eboot.elf, those with no manifest range (>= 0x40 bytes) inside them, at both
  slots; one record per job and slot (named by the record's sha256), in <data>/spu_jobs, given to
  acvd-spurecomp as a third group (after spu_cache and spu_collected). On BLUS31194: 29 jobs, 19
  covered, 20 records, 2250 chunks; the build gets +2069 chunks, +96 k instructions (997 k ->
  1094 k), 8 units of ~83 s CPU each (660 s; the other units ~105 s). Full SPU rebuild in the dev
  build: 12 min on 11 threads. (All 29 jobs at both slots gave +4063 chunks / +181 k: the covered
  jobs' code cut into chunks at other entries, duplicates; hence the manifest check.)

## 2026-12-26: the game's icon from the player's ICON0.PNG (feature/game-icon)
- src/launcher/icon.cpp (WIC decode, box-filter scale, ICO of 32-bit DIBs 16/32/48/256; 32 px and
  up the whole 320x176 logo letterboxed on black, 16 px the middle square, as tools/make_icon.ps1).
  Set up writes <data>/icon/game.ico before configuring (rewritten only when it changes, else the
  game would relink every time; removed when ICON0.PNG is gone) and passes -DACVD_ICON=. CMake
  writes build/game_icon.rc ("1 ICON <path>", or none) in place of src/runtime/game.rc; empty
  ACVD_ICON falls back to local/acvd.ico (dev). built_stamp includes ICON0.PNG's stamp.
- Shortcuts: create_link takes the icon (game.ico when present, else the launcher exe); after a
  Set up update_shortcut_icons() redoes the ones the launcher made. The launcher window gets the
  icon by WM_SETICON (startup, after Set up, after a data folder change); the release exe has no
  ICON resource (launcher.rc only with local/acvd.ico, absent in the exported tree).
- Checked: harness on D:/ACVD_disc (4 entries, 256 px viewed), missing PNG removes game.ico; acvd.exe
  with -DACVD_ICON has ICON 1-4 + GROUP_ICON, with a missing file none; the launcher's Set up made
  local/icon/game.ico and relinked acvd; WM_GETICON gives icons other than the class icon; a
  create_link harness: icon location game.ico, or the exe without it.
- .gitignore: *.ico, ICON0.PNG; export.py refuses tracked .ico / .png.

## 2026-12-26: 12 records from a movie (libdmuxpamf), the author's session 20261226-112701
- The session (19 min; m3310, m3300, m3230, m3530 and the garage) recorded nothing in the fights;
  12 records at 973 s, right after vdec opened an MPEG-2 stream (a movie): DLSpursManagerCellSpurs
  Kernel1, LS 0x30e0..0x6cc8, code in lle/libdmuxpamf.elf (97 ranges) and eboot.elf (9 ranges).
- gen_spu_manifest.py: 5452 records, 0 not found, --verify 5452 equal; the manifest gets 12 lines.
  Records kept in local/diag/spu_runtime/movie_dmux.
- The same session: the heaviest fight (445-525 s, 2400-2700 draws per frame) ran at 18-22 steps/s
  with 19 stalls of 100-190 ms; FIFO thread ~28 ms on CPU per frame (methods ~18 ms): the known
  fight frame rate issue (perf-roadmap), not the SPU code.

## 2026-12-26: m3200 (06-5) uncapped profile: where the heavy-fight frame goes now
- Runs 20261226-120039 (4 job threads) and -120739 (ACVD_JQ_NATIVE=6), m3200_run.ps1 -Combat 60,
  --fps uncapped, ACVD_VSYNC_FORCE=1, m3200_profile_diag.patch + ACVD_K0_PROF=1, other programs
  ~17% CPU. The fight goes from 460 to 2160 draws per frame; at >= 1900 draws: 4 threads 23.6 /
  19.9 / 19.8 / 21.2 steps/s, 6 threads 23.3 / 18.4 / 20.3 / 21.3: no gain from more threads
  (as v0.2-8).
- At >= 1900 draws (4 threads): job threads compute 70-75% of their time, asleep 15-20%, turn
  wait 4%; kernel 0 at 100% CPU, of it waiting for queue room 35-39% and TrySync 3-6%, so its own
  work is ~60%. FIFO thread: idle 10-15 ms of a 45-50 ms frame, on CPU 22-27 ms (methods 16 ms,
  vertices 6-9 ms; ~11 MiB of vertex data uploaded per frame). FMOD's SPU thread 82-91%.
  The process uses 57-62% of the machine (~7 of 12 logical CPUs).
- So three parts are close to the limit at once: the job threads (the current limit: kernel 0
  waits for them), kernel 0's own work (ceiling ~33 fps if the jobs cost nothing), and the FIFO
  thread (~26-30 fps if it never waited). 30 fps in these fights needs the job code ~30% cheaper
  and then kernel 0 and the FIFO trimmed as well; no single step gets there.

## 2026-12-26: SkinVertexes on the GPU? (analysis only, no code)
What is known (edge_native.cpp, jq_native.cpp, earlier notes); the open points are marked.
1. Where skinning goes. The Edge job decompresses the vertexes into uniform tables in LS
   (DecompressVertexes), skins them in place (SkinVertexes: one bone per vertex, the bone index
   in byte 3 of the normal row, 3x4 matrices DMA'd into LS with the job's input list; position,
   normal, tangent; then normal and tangent normalized), transforms the skinned positions to
   screen space (TransformVertexesForCull) and culls triangles on them (cull loop: area, winding,
   clip flags), then takes space in the output ring (ring transaction at +0x9b28, the native
   runner keeps those in push order), converts and DMAs the kept vertexes and indexes there
   and writes the RSX command block (vertex array offsets into that space, the indexed draw).
   The RSX only ever sees the skinned, converted stream; our FIFO reads it from guest memory at
   draw time (in the m3200 fight ~2100 draws per frame, ~11 MiB of vertex data uploaded per
   frame, 0 cached). Open: the output vertex format of the skinned meshes (float3 or packed
   normals) and whether the bone index survives the conversion (probably not: it rides in the
   normal's w).
2. Inputs instead of results: possible only if each draw can be tied to its job. The runner knows
   the output address of every job, so it could leave {output range -> matrices, bone indexes,
   format} in a side table that the FIFO looks up by the draw's vertex array offset, and the
   translated vertex program would get a skinning prologue (shader variants, attribute mapping
   from the Edge stream description). The ring space is reused, so entries need a generation
   check.
3. What is in the way:
   - Cull needs skinned positions on the CPU: its index output (what gets drawn, how much ring
     space is taken) depends on them. Skipping skin for positions means culling unskinned
     triangles (wrong) or not culling (about twice the indexes, more ring space than the game
     sized, more upload work for the FIFO, which is already at ~25 ms per frame).
   - So only a hybrid holds: positions skinned on the CPU (about a third of the vertex loop),
     normal and tangent skinning and both normalizations on the GPU. Those are ~40% (vertex loop)
     + ~38% (normalizing) of skin time, about 75-80% of it.
   - The GPU needs per draw the matrix palette and a bone index stream: extra uploads on the FIFO
     thread (~1000 skinned draws x tens of matrices, ~1-2 MiB per frame), which is close to its
     own limit.
   - Not bit-exact any more (GPU float, other rounding): the self-tests and ACVD_JQ_VERIFY no
     longer cover it; differences show as lighting, not geometry.
   - Order and sync: the job finishes before its command block runs (the FIFO waits on it), so the
     side table is filled in time; the risk is reuse of the ring space and jobs with other skin
     flavors (left to the SPU code).
4. Gain and work: skin is 33-35% of the job code, so the hybrid takes ~25-27% off the job threads'
   work. In the m3200 fight that moves the limit to kernel 0 (~33 fps ceiling) and the FIFO
   (~26-30 fps, more so with the matrix uploads): expect ~21 -> 24-27 fps, not 30 by itself.
   Work: 1-2 weeks, high risk (output formats per mesh, shader injection, side table lifetime).
   A cheap first gate (1-2 h, diagnostic): dump the output stream description and the formats of
   the skinned jobs, and check whether normals and tangents are converted from the skinned
   tables and in what format; if they are packed without the bone index, the side stream is
   mandatory.

## 2026-12-26: FIFO idle and the last skin reserve (code reading only); FPS work paused
- FIFO idle (rsx_core.cpp fifo_thread) is counted in exactly two places: GET == PUT (nothing new
  from the PPU / kernel 0) and a jump to itself (the slot an SPU job has not yet written its
  command block over). Both are the FIFO waiting for its producers, which are the frame's limit
  (the job threads, then kernel 0); it is not work the FIFO could do. The wait spins 64 pauses,
  then sleeps 20 us on a high-resolution timer; spinning longer takes a core from the job threads
  (why the sleep went in), and a late wake mid-frame is absorbed by the FIFO's 10-15 ms of slack.
  No cheap change shortens the frame there.
- Skin: the shorter overflow checks are already in (907d35b); normalizing inside the skinning
  loop was tried on 2026-12-17 and was ~30% slower (local/diag/skin_fuse.patch); note_ls_write is
  ~1-2% of skin. Nothing left at 2-4% that is bit-exact and cheap.
- So the remaining reserve is in large changes only (GPU hybrid skinning, native kernel 0
  handlers, +0x69F0); the user paused the FPS work here (2026-12-26).

## 2026-12-26: native edgeGeomDecompressIndexes (+0x69F0), bit-exact (ACVD_EDGE_IDX=0 turns it off)
- The algorithm is OveredV's (port/acv_edge_hooks.c section 6, MIT): delta lanes, the 1-bit stream,
  the 2-bit triangle codes. Done as SIMD/branch-free code: deltas 8 lanes at a time, the merge one
  1-bit-stream byte at a time with pshufb tables, triangles with the corners picked by shift.
- What the SPU code writes besides the indexes, all reproduced (ACVD_JQ_VERIFY found the first
  two: a small index buffer goes out in a 128-byte DMA write, so its junk is output):
  - the delta buffer at src + align16(8 + n1 + n2), 32 deltas (64 bytes) at a time, the running
    sums as stored; deltas read past the stream come from the bytes after it;
  - the triangles to the end of the last 8-triangle group, decoded on from the scratch; they go
    over the delta buffer;
  - its scratch in the uniform table ctx[0] & 15: the merged list (16 entries at a time) and a copy
    of 16 * ceil(n2 / 16) bytes from s2, made after the delta buffer was written (so its end may
    hold deltas). The padding triangles read past that copy, i.e. what the table held, so the
    native version writes the scratch too: otherwise the SPU code's junk would depend on which
    path ran before.
- Declines (the SPU code runs) only on stream shapes no real call had (byte 7, first code, 1-bit
  stream length, bits vs deltas, n < 12, overlaps).
- Self-test (--edge-selftest): 6000 random calls per slot and 150 snapshots of real m3200 calls
  (local/diag/idx_dump), the whole LS compared except the stack frame below $1: 0 differ, 0 real
  calls declined. ACVD_JQ_VERIFY=20 in the m3200 fight (run 20261226-135928): 64,255 jobs, 0
  differ (with ACVD_EDGE_IDX=0: 62,936 jobs, 0 differ; the first version without the junk: 1453
  differ). One mismatch at exit had the old replay signature (reads 3, replayed 2; 2026-12-18).
- Speed on the real snapshots, warm: ~4.5 us per 1000 indexes against ~12 us for the recompiled
  SPU code (2.7x; a straight scalar version was only 1.2x: random bits and codes, branches).
  The function was 12-14% of the job code in combat, so ~8% of the job threads' work. FPS is
  measured once with the next steps together (the user's plan, 2026-12-26).
- One uncapped m3200 run with an in-run switch (run 20261226-141621: ACVD_AB=1, ACVD_AB_SCOPE=idx
  (new), ACVD_AB_PERIOD=10, --fps uncapped, ACVD_VSYNC_FORCE=1; other programs ~24% CPU). Combat
  268-339 s, 5-s windows by phase: on 38.1 27.9 | off 35.7 31.7 | on 21.4 22.8 | off 22.2 19.9 |
  on 20.3 21.0 | off 26.8 26.3 fps. The fight's load changes by 30% inside 10 s (draws ramp up,
  the end is light), so three blocks cannot show a few percent: no FPS figure. Kept as a safe
  bit-exact change by the user's decision (2026-12-26), like skin; no longer A/B.

## 2026-12-26: GPU skin hybrid, stage 1: the skinned Edge jobs output indexes only
Diagnostic (patch local\diag\gpu_skin_stage1_dump.patch, removed): with ACVD_JQ_VERIFY=40 every
40th job recorded its DMA writes; for those that called SkinVertexes the LS tables after skin and
the writes went to a file (m3200 fight, run 20261226-145108, 37,420 skinned jobs).
- No skinned job writes vertex data. Each writes 1-2 blocks: the index buffer (u16, e.g. 6560
  bytes for 1584 vertexes) and a 128/256-byte RSX command block: SET_INDEX_ARRAY (0x181c, u16),
  DRAW_INDEX_ARRAY (0x1824), nothing in 0x1680/0x1740. The skinned positions (searched in every
  write) never leave LS: they are only for the cull.
- So the vertex arrays of these draws are the game's own buffers and the vertex program skins on
  the GPU already (draw formats: float3 position, ub4 attributes, CMP 11-11-10 normals). The
  planned hybrid (normals and tangents on the GPU) has nothing left to move.
- The "normal" table holds only the bone index (byte 3; all 37,420 tables are zero after skin);
  the "tangent" table holds other data (unit vectors in ~90%, junk in the rest), transformed and
  normalized for nothing: only the positions feed the cull.
- Consequence: the normal/tangent transform and both normalizations in SkinVertexes are dead work
  for this game (~75-80% of skin time, skin ~33-35% of the job code: ~25% of the job threads'
  work). Skipping them changes LS scratch only, not the DMA output; ACVD_JQ_VERIFY (compares the
  writes) would prove it, the LS-level self-test would need to compare the positions and the
  context only.

## 2026-12-26: SkinVertexes for the positions only (ACVD_SKIN_POSONLY=0 turns it off)
- Why: the skinned jobs output indexes only (stage 1 above); the normals and tangents skin computes
  never leave LS.
- Where the decision comes from (job code, eboot.elf 0x1b6fc00): main +0x5410 calls decompress
  (+0x7388), skin (+0x8060), +0x69F0, the cull (+0x49C0), +0x5C08, then +0x7FF8 (index buffer
  size), +0x9330 (ring), +0x1F28 (index DMA); on its result either the command block (+0x1650,
  +0x19A8) or +0x1350 (another index DMA) and +0x1650. The vertex output (+0x14A8, reads the
  output format id from ctx byte 4 and calls +0x24E8) is not called from main. Every chunk entry
  the job runs after skin was recorded in the m3200 fight (patch local\diag\gpu_skin_stage2_pcs.patch):
  56 entries, all in those functions and their helpers.
- How: skin (edge_native.cpp) skins the positions; with t.skin_lazy (set by the jq runner, whose
  step() checks every chunk) and the code from +0x60 to +0x9B70 hashing as expected it keeps the
  matrices (their LS space is free after skin) and leaves normals and tangents pending. step()
  finishes them (skin_finish: the same per-row arithmetic, tangents first since the normal rows
  hold the bone indexes, then both normalizations) before any chunk entry outside the recorded set,
  before the interpreter (it runs on through calls) and so before any code that could read them.
  The tables are split per table now (skin_rows): each element's result does not depend on which
  rows went through AVX, so the split is bit-exact.
- Checks: --edge-selftest all equal (every other skin case positions only: positions, matrices and
  context compared, then skin_finish and the whole LS). ACVD_JQ_VERIFY (verify_scenes.ps1 in
  local\diag\perf_tools): garage Workshop/Assembly 847,032 jobs (every job) 4 differ, AC Test
  1,224,574 (every job) 4, m3200 151,155 (every 8th) 0, m3330 123,500 (every 8th) 0. All 8 have the
  old signature (reads 3, replayed 2: the native cull's ring size, ~4 per million, 2026-12-18);
  the same two scenes with ACVD_SKIN_POSONLY=0: 863,639 jobs 1 differ, 1,451,202 jobs 6 differ.
  Share: every native skin call in all four scenes went positions only, none was finished later.
  Audio underruns 0, the sorties loaded.
- FPS after it (2026-12-26). The user's session 20261226-170355 (local\build\acvd.exe rebuilt from
  main; maps m3330, m3530, m3100, no m3200), combat windows from local\diag\perf_tools\combat_compare.py:
  m3330 25.4 mean / 22.5 min / 23.5 low 10% (0.1.2 notes: 23.7 mean), workers 75%, FIFO idle 8.0
  ms/frame, 2233 draws; m3530 27.7 / 20.4 / 21.1 (the user's 11:27 session without it: 26.3 / 17.5 /
  20.8), workers 63% at 34k jobs/s (before 57% at 28k), 1877 draws (before 1629). One headless m3200
  pair (same script and save): on 25.8 / 16.2 / 22.0 (20261226-172614), off 22.7 / 14.7 / 17.8
  (-173828), workers 64% both, FIFO idle 10.4 / 12.1 ms per frame. One pair only: a hint (+14% mean),
  not a measurement by the roadmap rule.
- The limit now: neither the workers (63-75% of 4 threads, below saturation) nor the FIFO (8-12 ms
  idle per ~36-40 ms frame, waiting for its producers as found earlier); the PPU main thread is at
  31-36%. By elimination it is kernel 0, the job dispatcher (its own share cannot be read from the
  thread load: it spins at ~100% either way); the earlier estimate put its own work at a ~33 fps
  ceiling.

## 2026-12-26: kernel 0 after the positions-only skin (headless m3200, uncapped)
Run 20261226-180931 (diag patch local\diag\k0_profile_after_skinpos_diag.patch, removed: jq thread
timers, kernel 0 queue waits, ring command histogram, K0 sampler), combat 278-345 s.
- Heavy windows (19-22 fps): kernel 0 iterate ~18%, own command work ~36% (c35 ~18%, c21 ~6%,
  c12/c19 ~3% each, c34 2-4%), waiting for room in the job queue (full) 33-35% + TrySync 5-8%, so
  ~54% own work, ~40% waiting. Job threads: steps 65-75%, asleep 16-29%, asleep with the start
  window full only ~3.5%.
- Lighter windows (31-42 fps): kernel 0 waits 21-28%, job threads asleep 26-35%.
- So at the worst moments kernel 0 is not the limit: it waits ~40% for the jobs to finish. A native
  c35 (its own part ~18% of kernel 0 time, ~6 us per call) would mostly turn into more waiting
  there; the K0-ring (PR #2) has less to win (iterate ~18%, the small commands ~0.4 us each).

## 2026-12-26: dead work in the jobs? None left; the code checks were the waste (ACVD_CODE_SEQ=0 turns the fix off)
- Profile after the positions-only skin (run 20261226-180931, m3200_profile_diag.patch): skin still
  37% of the job threads' step time. Cause: code_ok re-hashed every hooked function about 9 times a
  job (~53 KB per job; counted in run 20261226-182342): each job writes header words at +0x3C..+0x44,
  in the image's first 128-byte line, which also holds code, so code_gen moved every job and every
  cached check was redone; the positions-only skin's 39 KB path hash made it much worse.
- Fix (edge_native.cpp code_ok): keep the write sequence number of the check; after a code_gen
  change the code is the same if none of its lines was written since (Thread::line_seq, the way
  compiled chunks are kept, spu_interp.cpp unchanged_since). The path check is split: +0x60..+0x80
  (the shared line) hashed every time, +0x80..+0x9B70 through code_ok.
- After it (run 20261226-184508, uncapped): job code by function: cull 21%, transform 16%, +0x69F0
  14%, decompress 11%, skin 11% (was 37%), main 5%; job threads' steps 73% -> 57%, kernel 0
  waiting for the queue 34% -> 21%, FIFO idle 9 -> 4 ms per frame.
- Dead work of the skin kind: none. DecompressVertexes writes only the positions and the bone
  indexes for flavor 5 (the weights table, ut2, only for flavors 1-3: why the "tangent" table holds
  stale data); transform's screen x, y and clip flags all feed the cull; +0x69F0's triangles feed
  the cull; the cull's indexes are the output.
- Checks: --edge-selftest all equal; ACVD_JQ_VERIFY garage 860,845 jobs 4 differ, m3200 182,086 1,
  all the old cull signature. One headless m3200 pair (20261226-190427 / -191021): on 28.2 mean /
  24.2 min / 24.2 low 10%, off 24.5 / 20.8 / 20.9; workers 57% at 42.5k jobs/s against 67% at 36.4k.

## 2026-12-27: FIFO time per frame; NV3089 copy of a rendered surface on the GPU (ACVD_GPU_BLIT)
- FIFO profile, m3200 combat (diag local\diag\fifo_nv3089_profile_diag.patch, removed): "methods"
  12-16 ms per frame was almost all one NV3089 copy per frame, 512x256 from the rendered surface at
  0xc389de00 to 0xc391de00 (scale 1): renderer_surface_read reads the surface back (rec().finish()
  and a staging map: 4-10 ms waiting for the GPU) plus ~1 ms of CPU blit. The rest: vertices 5-9,
  textures ~2, shaders ~2, uploads ~2, constants ~1, surfaces ~1, draw calls ~1 ms. Vertex data:
  1 stream cached of ~1800 per frame (6.8 MB through the ring, uploads ~2 ms): the element range
  changes every frame with the jobs' culled indexes; not worth a cache next to the readback.
- Who reads 0xc391de00: only texture lookups (512x256 0x85, ~4 per frame, also in the garage). No
  SPU DMA (whole run), no PPU/SPU access in 16 frames under page protection (the FIFO's own reads
  stepped over).
- Change (renderer.cpp "NV3089 copies"): such a copy (32-bit pixels, each output pixel the next
  source pixel, from 0,0; source one rendered surface the CPU path would store now; no surface at
  the destination) becomes a texture of its own, made by a pass that loads the pixel
  store_surfaces would pick. A texture lookup of exactly that image (0x85, linear, no border texels,
  one level, remap that keeps R,G,B,A) gets it; any other read of the range stores it to guest
  memory first; a guest write drops it. The first 300 copies to an address are made on both (guest
  memory has it) with the whole pages under it protected: an access by another thread keeps that
  address on the CPU (m3200: an SPU job writes 0xc5428000 during its trial; the load-time emblem
  copies are written over). The protection stays as a guard afterwards.
- Checks: ACVD_GPU_BLIT=2 (both every time, the copy against the texture from guest memory): 1024+
  compared, 0 differ. Screenshots garage/m3200 with 0 and 1: same picture. No errors in the logs.
- One headless m3200 pair (20261226-215000 / -215555): on 28.1 mean / 24.4 min / 25.4 low 10%,
  off 27.4 / 23.8 / 24.1. FIFO methods 13-15 -> 5-7 ms per frame, FIFO idle 8 -> 12 ms: the FIFO
  is no longer the limit; workers 58%, kernel 0 99%.

## 2026-12-27: SPU registers in locals in the recompiled chunks: dropped
- Recompiler change (local\diag\spurecomp_local_regs.patch): chunks of >= 64 instructions without
  STOP copy the registers they can name into a local array on entry and back at every exit
  (SPU_EXIT redefined per chunk), so the compiler could keep them in host registers. 3017 chunks,
  c35's (0xbd00..0xc62c, 588 instructions) among them. Generator with it off: byte-identical to
  before (9360 common chunks). VERIFY garage 809,282 / 4, m3200 179,930 / 2 (old cull signature).
- One m3200 pair (20261227-075634 new / -080229 old): 23.8 / 14.7 / 18.0 against 26.6 / 20.7 /
  22.5, with 25-40% background CPU (Firefox, AyuGram, Wallpaper Engine). Not repeated: the second
  minus for this idea after B' (2026-12-17); dropped, local/gen/spu regenerated without it.

## 2026-12-27: kernel 0's draw command (ring command 35) natively (ACVD_DRAW_NATIVE=0 turns it off)
- The function at 0xbcd0 (called only from 0x5f5c: $3 = 0x16950 the command buffer context, word
  2 the write pointer; $4 = 0x16a80: word 0 the 16-byte command, word 16 the vertex state, word 20
  the state shadow) calls 0x6178 (room in the buffer, may wait), then, without calls or channels:
  for the 16 vertex attributes in pairs, format 0x1740+4i / offset 0x1680+4i when enabled (bit i of
  the upper half of state +0x484, descriptor at +0x27d0+8i names a stream entry at +880+16*byte)
  and different from the shadow (+0x1ba0+16i), else the disabled pair (2, 0) once, as a 16-byte
  unaligned store; then 0x1714 = 0, SET_INDEX_ARRAY (offset = (A2 << index size) + state +0x470,
  type | location), BEGIN_END (A1 & 0xff), DRAW_INDEX_ARRAY runs of 256 (a first run up to the
  index data's 128-byte boundary when the count allows; 0x5ffc1824 headers above 0x7ff00
  indices), BEGIN_END = 0. Command words: A1 = first vertex << 8 | primitive, A2 = first index,
  A3 = index count.
- draw_native.cpp runs the body (0xbd00..0xc378) natively, the same loads and stores in the same
  order (the write pointer re-read after each store) and the return; $2..$79 are left as they were
  (compiled code; the caller sets $3..$5 before reading them). Code hash over 0xbcd0..0xc630 and the
  five lqr constants checked.
- ACVD_DRAW_CHECK=1 (SPU code first, then native from the same state; LS, $0, $1, $80..$127, pc):
  garage 131,072 calls, m3200 65,536, 0 differ. VERIFY garage 837,752 / 4, m3200 193,572 / 2 (old
  cull signature). m3200 run 20261227-090341 with it on: sortie, combat, sound fine, 27.4 / 23.1 /
  24.6 with background load (not a comparison). FPS pair pending (needs the background closed).
- Per-call time (ACVD_DRAW_CHECK with TSC timers, run 20261227-093736, local\diag\
  draw_native_cycles_diag.patch): the body 0xbd00..0xc378 costs ~2200-2600 cycles a call in the
  recompiled code, ~1000 native (both warm). Saved ~0.45 us x ~20k calls/s: ~1% of kernel 0, below
  what a pair can show. So the ~6 us "c35 own" of the K0 profile is not the body: it is 0x6178
  (room in the command buffer) and the handler around it. Dropped and reverted (patch
  local\diag\draw_native_c35.patch). The m3200 pairs of 09:12-09:30 were unusable anyway (one run
  desynced in the menus; background load up to 20-40%: 29.5 off in the clean run, 17.9 / 26.0 in
  the loaded pair).

## 2026-12-27: mouse in the menus: lists by the wheel, the mission map by the movement
- 39d7784: in the menu lists the mouse movement no longer steps the selection ([mouse] menu_move,
  off by default); the wheel and the buttons do.
- The map has no thread or scene of its own (the threads 'StoryMission' / 'MapBackLoad' start only
  when a mission is chosen). Guest memory dumps on the area list and the map (3 each, a temporary
  ctl "dump" command; local/diag/map_mouse/dump_and_help_id_diag.patch): one word differs
  consistently, 0x1de024c in EBOOT.elf's data: the id of the help line at the bottom of the screen
  (Workshop items 0x384/0x387/0x38d, Sortie 0x3b03, area list 0x3b09, map 0x3b1b, also with the
  mission's box over the map; Hardcore 0x5eb1/0x5e92). Same address in two runs.
- e910925, [mouse] map_move (on by default): on 0x3b1b the movement moves the map's cursor as
  before. Headless (local/diag/map_mouse/split_test.ps1): Workshop does not follow the movement,
  the wheel steps it, the area list does not follow, the map's cursor goes onto mission 06-5.


## 2026-12-27: weaker PCs imitated on m3200 (v0.1.7 build, local/diag/perf_tools/sim_run.ps1)
- Game's CPU affinity limited (P-cores 0-7 with HT, E-cores 8-11 of the Core 5 210H) and Windows'
  maximum processor state (PROCTHROTTLEMAX, restored to 100 after each run); one run each, fight from
  25 s after the sortie starts, mean / lowest 5 s: all 12 threads 28.2 / 23.2 and 27.0 / 22.9;
  6c6t 26.7 / 20.6; 6c10t 24.6 / 16.8; 8c8t 19.5 (background 37 %, not usable); 70 % clock 25.7 / 13.1;
  4c8t 10.8 / 7.3; 4c4t 14.9 / 11.0; 4c8t + 70 % 15.7 / 11.9; 4c4t + 70 % 14.3 / 10.8.
- Busiest threads in the fight (all cores): K0 99 %, CellSpursKernel0 70 %, four job workers ~60 %,
  rsx-fifo ~50 %, DrawThread and main ~33 %: ~6 cores busy. With 4 cores K0 stays at 92 % and the job
  workers drop to 23-31 %: probably the waiting threads (K0, the kernels) take the cores the workers need.
  Not fixed for 0.1.7 (a follow-up: let the waiting kernels sleep instead of spin).
- The open-loop m3200 route missed the mission in 3 of ~12 runs at full speed (not the game);
  sim_run.ps1 retries up to 3 times.

## 2026-12-27: the first start of a new install stopped at "Could not detect system storage"
- Found on the newcomer path (release launcher 0.1.7 in an empty folder, clean Set up 38.5 min, then
  a first session with an empty profile; local/diag/launcher_test/newbie_setup.ps1, newbie_first.ps1).
- The game copies dvdbnd5_layer0.bhd / dvdbnd_layer0.bdt to /dev_hdd0/game/BLUS31194_INSTALL/USRDIR/bind
  at its first start and writes install.dat. cellGameDataCheck answered CELL_GAME_RET_NONE for the
  missing folder: the game then shows "Could not detect system storage". With the folder present
  the copy failed anyway: stat of USRDIR/bind/ succeeds through the vfs fallback to the disc, so the
  game makes no folder and its O_CREAT open fails ("An error occurred while saving game data").
- The author's install had the copy since 2026-11-15 (install.dat holds a 2013 stamp the game writes),
  so this never showed on the development PC.
- Fix: cellGameDataCheck makes /dev_hdd0/game/<dir>/USRDIR for a missing *_INSTALL and returns OK;
  vfs open with O_CREAT under /dev_hdd0/game/*_INSTALL/USRDIR/ makes the missing parent folders.
  After: the game's install notice, its progress bar, 5.5 GB copied in 25 s, install.dat written,
  sign-in notices, offline start, ACV save import ("not found"), Welcome, the pilot Setup screen;
  sound without dropouts, 0 new SPU records.

