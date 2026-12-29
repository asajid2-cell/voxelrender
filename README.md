# VENPOD — DirectX 12 sparse voxel engine

**A from-scratch C++ and DirectX 12 voxel engine that streams an infinite, editable terrain world across 16³ sparse bricks, a mid-range LOD clipmap, and a far sparse-voxel octree.**

Page and stills: [ahmedsajid.ca/venpod](https://ahmedsajid.ca/venpod/)

![VENPOD live 1080p DirectX 12 capture showing foreground terraced hills, mid-range LOD clipmap valleys, and distant cliffs with live engine telemetry](docs/media/venpod-horizon.jpg)
*Live 1080p DirectX 12 seam-check capture (current build, performance under active remediation; quality preset, vsync off): 79 FPS (12.7 ms avg), 3.87M rasterized triangles, 36.4M resident near-exact voxels, and 13,071 mid-clipmap bricks.*

## Run it

Requires Windows 10/11, a DirectX 12 GPU, Visual Studio 2022 (C++ desktop workload), CMake 3.20+, Ninja, and vcpkg.

```powershell
cd VENPOD
.\setup.ps1     # one-time: vcpkg dependencies + CMake/Ninja configure + build
.\rebrun.ps1    # rebuild and launch the sandbox
```

`rebrun.ps1` writes `VENPOD\build\bin\VENPOD.exe`. Pass `-Clean` for a fresh build, or `-RuntimeLog` to turn per-frame file logging back on.

---

## Views from the engine

| Aerial streaming density | Crater basin and far horizon | Overhead canyon boundary |
| --- | --- | --- |
| ![High aerial view over sculpted voxel basins with 93.6M resident voxels and 6.68M raster triangles at 83 FPS](docs/media/venpod-aerial-streaming.jpg) | ![Low ridge and ring-crater terrain looking across to distant mountain spires at 70 FPS](docs/media/venpod-basin-cliffs.jpg) | ![Overhead view of sculpted voxel valleys and tile corners at 125 FPS](docs/media/venpod-overhead-terrain.jpg) |
| *83 FPS (12.1 ms avg), 6.68M triangles, 93.6M near-exact voxels, 1.00/1.00 coverage.* | *70 FPS (14.2 ms avg), 3.61M triangles, 16,384 resident mid-clipmap bricks.* | *125 FPS (8.0 ms avg), 5.57M triangles, 69.5M resident near-exact voxels.* |

## Why it is hard

Keeping an editable, multi-kilometer voxel world interactive on a single GPU requires splitting near detail, mid-range coverage, and far horizon rendering into separate data structures that stay aligned as the camera moves. Near the camera, VENPOD packs 16×16×16 voxel bricks into a 512 MB GPU brick pool indexed by a 131,072-entry hash page table, streaming dirty surfaces through a 16 MB upload ring. From 256 to 9,000 units, a height-and-voxel clipmap generates bricks on GPU compute shaders (`CS_GenerateMidVoxelBricks.hlsl`) and extracts surface geometry without stalling the swap chain. Beyond the clipmap, a sparse-voxel octree and screen-space raymarch pass (`PS_Raymarch.hlsl`) fill the horizon, while an in-process localhost JSON-lines bridge lets automated scripts teleport the camera, inject fixed-dt flight paths, and read per-frame CPU/GPU timings directly from the engine's telemetry ring.

## What you can do in it

- Explore and fly across continuous procedural voxel terrain spanning `-332` to `+664` vertical units, with first-person and third-person camera modes.
- Paint and erase voxels live across multiple materials with adjustable brush radii (up to 32 units), backed by a sparse edit store that survives brick streaming.
- Inspect live GPU pool residency, upload ring usage, raster triangle counts, and frame timings in the ImGui overlay.
- Drive scripted camera runs and collect per-frame CPU/GPU/ownership telemetry over TCP (`VENPOD_AGENT_BRIDGE=1`, port `47820`) or the stdio MCP wrapper (`VENPOD/tools/venpod_mcp/venpod_mcp.py`).

## Where to look in the code

| Area | Path |
| --- | --- |
| DX12 RHI & DXC shader cache | `VENPOD/src/Graphics/RHI/` |
| Renderer, far SVO & mid-mesh pipeline | `VENPOD/src/Graphics/Renderer.cpp`, `FarVoxelOctree.cpp` |
| Compute & raymarch HLSL shaders | `VENPOD/assets/shaders/Compute/`, `Graphics/PS_Raymarch.hlsl` |
| Sparse brick pool, paging & streaming | `VENPOD/src/Simulation/SparseVoxelWorld.cpp`, `SparsePageTable.cpp` |
| Mid-range LOD clipmap & surface extraction | `VENPOD/src/Simulation/SparseClipmap.cpp`, `SparseSurfaceExtractor.cpp` |
| Brush input & persistent sparse edits | `VENPOD/src/Input/BrushController.cpp`, `Simulation/SparseEditStore.cpp` |
| Localhost control bridge & MCP wrapper | `VENPOD/src/Tools/AgentBridge.cpp`, `VENPOD/tools/venpod_mcp/venpod_mcp.py` |

## Controls

| Input | Action |
| --- | --- |
| `WASD` / Mouse | Move and look |
| `Space` / double-tap `Space` | Jump / toggle flight mode (`Space` up, `Shift` down) |
| `V` | First-person / third-person camera |
| Left / Right click | Paint / erase voxels |
| `Q` / `E`, `[` / `]` | Cycle material, adjust brush radius |
| `Tab` / `Esc` | Toggle mouse capture / pause menu |

## Measured baseline and known limits

Measured on fresh-process 1080p `quality` runs (preset ON, vsync off, runtime log off, fixed `16.6667 ms` dt, settle `180`, 3 repeats):

- Static spawn holds `12.47 ms` p50 / `15.71 ms` p95, and GPU frame time stays `10.9–12.4 ms` (`6.1–7.5 ms` raymarch) across both static and moving scenarios.
- High-speed flight and rapid yaw remain CPU-bound at `15.3–31.7 ms` p50 (`26.8–61.1 ms` p95) due to surface extraction, staging, and clipmap repair work; structural LOD parent/child handoff and moving-frame 60 fps stabilization are in progress on `venpod-60fps-epic`.
- HLSL compiles at runtime via DXC into `VENPOD/build/bin/.venpod_shader_cache/`. Warm starts reach the world in `6–14 s`; a cold compile of `PS_Raymarch.hlsl` (324 KB at `-O3`) takes ~5 minutes on one core while a progress window stays responsive.
- Launching with `VENPOD_AGENT_BRIDGE=1` (via `rebrun_env.ps1 -Env VENPOD_AGENT_BRIDGE=1 -Env VENPOD_VSYNC=0`) gives the bridge exclusive control and suppresses physical mouse/keyboard capture until disconnect.

## License

MIT. See [LICENSE](LICENSE).
