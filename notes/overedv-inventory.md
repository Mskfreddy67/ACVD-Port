# OveredV inventory: performance and audio (2026-12-13)

OveredV (github.com/shameless-vibecoder/OveredV, v0.3.4-beta 2cebdd5, MIT) is the Armored Core V
port on the same engine (FMOD Ex, Dantelion2, Edge, SPURS). Sources read: CHANGELOG.md,
docs/archive/07-resume.md, patches/0001-0088, port/acv_spu_hooks.c, port/acv_jq_native.c,
port/acv_edge_hooks.c, scripts/spu_table.json. Code taken from it is credited in THIRD_PARTY.md.

Order: cheap and most useful first. "Ours": yes / no / n.a. (does not apply to this port).

| # | What (kind) | OveredV source | Ours | Gain for us | Risk | Effort |
|---|---|---|---|---|---|---|
| 1 | FMOD "bus throttle" spin: 17,500 x `rdch SPU_RdDec` when FMOD's accumulated mix time > 1 ms, skipped (native hook) | acv_spu_hooks.c `acv_hook_fmod_throttle`, ACV LS 0xF97C | written and measured (VD LS 0x110a4, 4.4 Gc / 5 s of channel time gone), not kept | -1.7 ms per combat block; alone it did not stop the gaps | low (OveredV ships it; registers end as after the loop) | done, re-apply |
| 2 | FMOD 8x8 output mix matrix as SIMD (native block) | `acv_hook_fmod_mix8`, ACV LS 0x5160-0x51E8 | no; VD's loop is the hot chunk 0x04938 (15-34% of FMOD's SPU time) | large for audio (a scalar 64-FMA loop per sample) | medium: needs a bit-exact check (same fma order, RZ, DAZ) | small-medium |
| 3 | Audio thread priorities: cellAudio mixer TIME_CRITICAL, FMOD's SPURS taskset thread ABOVE_NORMAL, high guest-priority PPU threads (FMOD libAudio event receive, prio 0) raised, compute pool lowered | patches 0028, 0052 | no (only kernel 0 is HIGHEST) | small-medium in bursts | medium for FPS (measure in the arena) | small |
| 4 | Audio lag of 2 blocks (FMOD gets 16 ms instead of ~10.7) + larger host buffer | patch 0028, run.sh `AUDIO_LAG_BLOCKS=2` | no: we wait <= 3 ms past the period | hides short overloads, not a sustained one | low (+5 ms latency) | small-medium |
| 5 | Every FMOD SPU overlay compiled ahead of time from a table (codec_raw, msmp3, DSP compressor/distortion/echo/flange/highpass/lowpass_s/parameq/sfxreverb) | scripts/spu_table.json, patch 0038 | partly: compiled from play collection; the ACV table's hashes are not in VD's EBOOT (FMOD Ex 4.40.05) | coverage in other missions (no interpreter stalls) | low | medium (scan VD's EBOOT for the overlays) |
| 6 | SPURS idle JobQueue backoff (~7x fewer empty polls) | patch 0084 | unknown: our idle SPU threads park on events | FPS, small | low | check first |
| 7 | Native Edge geometry job runner on host threads (the JobQueue jobs leave SPURS) | port/acv_jq_native.c, acv_hook_jq_push / trysync | no (roadmap step 7) | largest FPS item: +30% (Linux), +48-59% (Windows) in their measurements | high (ordering, output ring, sync) | large |
| 8 | Native ring consumer loop (fetch/post blocks, deferred PUT, GET skip) | acv_hook_ring_fetch / ring_post | assessed: kernel 0's loop removes no frame time (13a8c1d) | small | medium | medium |
| - | Native Edge functions | port/acv_edge_hooks.c | yes (step 6, +76.8%) | | | |
| - | Read-only wait before TrySync | patches 0031/0045 | yes (step 2) | | | |
| - | ZPASS label deferral | patches 0042/0045 | yes (step 1) | | | |
| - | BGM playback status | patch 0029 | yes | | | |
| - | DAZ/FTZ, SIMD float ops | patches 0033/0041 | yes (step 4 slow path dropped) | | | |
| - | Interpreter speed-ups, lifter call-return relift of the master mixer (`extra_funcs`) | patches 0020/0026/0028, relift_fmod_master.sh | n.a.: we run compiled code; the relift fixed their lifter's nesting leak | | | |
| - | D3D12 async render pipeline, PSO prebuild, SRV cache, FSR | patches 0043/0044/0083/0085/0087 | n.a.: our renderer is D3D11 and not the limit in combat | | | |
| - | Linux nice / PipeWire / SDL fixes | patches 0049/0052/0088 | n.a. | | | |
