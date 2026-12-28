# VENPOD 60 fps + correctness epic — slice plan (2026-12-28)

Single epic branch `venpod-60fps-epic`, one draft PR to `main`. Base head: `07d6235`
("perf: stop forced runtime log and debug mid-mesh stitch"). Shaders are frozen for the
whole epic (cold `PS_Raymarch.hlsl` compile is ~4.5 min; build-time compile is a later slice).

Planning inputs: `CAMPAIGN_BRIEF.md`, `REPORT.md` sections 8-9, `PLANNER_SYNTHESIS_2026-12-28.md`.

## Slices (each lands as its own verified commit(s) on this branch)

Gate order update (planner P2 addendum, 2026-12-28): verify the forced quality-preset stack by
single-knob OFF-arm ablations against the quality control BEFORE hardening any knob. Priority
ablation order: PARALLEL_VISIBLE_PUMP=0 (+ PERSISTENT_WORKERS=0), STREAMING_V2=0,
STRICT_TIME_BUDGET=0, GPU_GENERATION=0 (bundle with the grown mid-clipmap defaults),
EXACT/MID async generation=0, MID_INTEREST_INTERVAL=1 vs 2 (and 4), then the repair probe /
parent-held knobs. Every OFF arm passes explicit `-Env NAME=0` (the preset forces many knobs
whose code defaults are 0). An arm is void if the in-engine effective flag table does not differ
from the control.

- **Slice 0 — instrumentation + ruler.**
  Fresh-process baseline harness at `07d6235` (one fresh process per scenario/repeat, logging
  off, quality preset, vsync off, 1080p, fixed dt, speed ladder 50/100/200; record warm/settle
  frames and worst-frame detail). Frame-id-aligned telemetry; untruncated worst frames;
  decompose `sparse_clipmap_prep_ms` and `post_render_gap`; startup log + `state` field of the
  resolved effective env/flag table (preset defaults overridden by env) and a harness
  fail-if-override-missed assertion; CPU phase breakdown spike traces for >33 ms frames in
  B_yaw/C100; shader-file hash guard; clean-exit check; 2 s stall watchdog (68 s
  present/fence stall unresolved); visual seam check of the skirt fallback (neighbor-stitch
  debug off).
- **Slice 1 — hot module seams.**
  Narrow module/API extraction only where a slice needs it (async surface queue, clipmap
  budget, ownership publication). No big refactor of `main_launcher.cpp`.
- **Slice 2 — ownership / publication contract.**
  Explicit lifecycle requested -> CPU-ready -> GPU-uploaded -> render-ready -> published/retired;
  per-quadrant atomic handoff with parent fallback staying drawn; guaranteed coarse ancestor
  before clearing startup held/ready; stale completions dropped; miss-triggered, time-sliced
  repair; retire neighbor-stitch diagnostic path; validate skirt depth/normals.
- **Slice 3 — async surface extraction harden + promote.**
  Bounded queue/backpressure, epoch/generation tags, coalesce superseded requests, deterministic
  worker join/shutdown, bounded worker concurrency. Sync path only as debug force.
- **Slice 4 — clipmap / repair probe.**
  Fix `VIEW_COVERAGE_REPAIR` `notKnown`/48-request false positive; make repair miss-triggered
  and time-sliced (<=0.5 ms/frame); throttle parent-held CPU march (every 3-4 frames or
  temporal interleave); add voxel pump wall-clock hard budget (1-1.5 ms, min forward progress);
  keep value sort; shelve parallel voxel pump; trial `VENPOD_STREAMING_V2` separately only
  after the coarse-fallback invariant is proven.
- **Slice 5 — surface staging + post_render_gap.**
  `StageDirtyPayloadSnapshot`: worker-packed dirty payloads, budgeted upload ring, O(dirty)
  copy records, bounded bytes/jobs, never publish partial data. Decompose/cut `post_render_gap`.
- **Slice 6 — visual polish + soak.**
  LOD transition/dissolve polish after hard handoff; 10-min soak; legacy Sand Simulator smoke;
  retire obsolete knobs.

## Measurement / gates

- Reference: quality preset via `rebrun_env.ps1`, `VENPOD_VSYNC=0`, `VENPOD_LOG_FILE=0`,
  bridge `VENPOD_AGENT_BRIDGE=1` (port 47820), 1920x1080, fixed dt 16.6667 ms, speed ladder
  50/100/200. Never judge perf against a logging-on baseline; fresh process per scenario.
- Slice gates: moving p50 <= 16.7 ms; interim p95 <= 20 ms (final <= 16.7), p99 <= 33.3; no
  unexplained >100 ms stalls; static/yaw/GPU no regression (GPU <= 14 ms); zero unexpected
  owner holes; convergence after stop; screenshot filmstrips; 10-min soak + Sand Simulator
  smoke before final.
- Merge requires dual-provider review (Anthropic + AGY) and the gauntlet; this draft PR is
  never merged by the campaign itself.
