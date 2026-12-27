# VENPOD

A from-scratch DirectX 12 voxel engine: sparse brick streaming, GPU compute terrain generation, a mid-range LOD surface mesh, a far sparse-voxel octree, sparse local physics, and an ImGui overlay.

## Requirements

- Windows 10/11, DirectX 12 GPU
- Visual Studio 2022 with the C++ desktop workload
- CMake 3.20+, Ninja, vcpkg, Git, PowerShell

## Build and run

```powershell
cd VENPOD
.\setup.ps1     # one-time: vcpkg deps + configure + build
.\rebrun.ps1    # rebuild and launch the sandbox
```

`.\rebrun.ps1` takes build/run switches (see the `param()` block at the top of the script). Use `-Clean` for a clean rebuild. `rebrun.ps1` writes output to `VENPOD\build\bin\VENPOD.exe`.

## Shaders and startup

C++ is compiled by CMake/Ninja (`setup.ps1`, `build.ps1`, `rebrun.ps1`).
HLSL shaders are compiled at runtime by DXC (`dxcompiler.dll` next to the
exe) the first time a shader variant is needed:

- Compiled bytecode is cached in `VENPOD/build/bin/.venpod_shader_cache/`.
- The cache key hashes the shader source, every `#include`d file, the entry
  point, target profile, defines and optimization flags.
- A cache hit loads the `.cso` almost instantly. A cache miss invokes DXC:
  `PS_Raymarch.hlsl` (324 KB at `-O3`) takes roughly 5 minutes on one core
  and produces a ~7 MB blob; shaders that `#include PS_Raymarch.hlsl` pay the
  same cost. Editing a shader or any of its includes invalidates its cache.
- A small startup progress window is shown while the engine initializes and
  names the shader currently compiling with a live elapsed clock. Compilation
  runs on a worker thread so the window stays responsive and message-pumped.
  The runtime log (`build/bin/venpod_runtime.log`) is flushed line by line
  during startup, then returns to the normal flush policy at the main loop.
- Startup order: DX12 device -> window + swap chain -> renderer init (shader
  compilation happens here, before the first frame) -> terrain systems ->
  voxel world -> physics -> UI -> main loop. A failed init step shows a modal
  error dialog instead of exiting silently.

## Controls

| Input | Action |
| --- | --- |
| `WASD` | Move |
| Mouse | Look |
| `Space` | Jump |
| Double-tap `Space` | Toggle flight mode |
| `Space` / `Shift` in flight | Fly up / down |
| `V` | First-person / third-person camera |
| Left mouse | Paint voxels |
| Right mouse | Erase voxels |
| `Q` / `E` | Previous / next material |
| `[` / `]` | Brush radius |
| `Tab` | Toggle mouse capture |
| `Esc` | Pause menu |

## Layout

```text
VENPOD/
  assets/shaders/    HLSL compute + graphics shaders
  src/Core/          window, timing, app infrastructure
  src/Graphics/      renderer, DX12 RHI, far SVO, mid-mesh extraction
  src/Input/         keyboard, mouse, brush input
  src/Simulation/    voxel world, sparse clipmap, streaming, physics
  src/UI/            ImGui panels
  vendor/imgui/      vendored Dear ImGui
  test/              sparse core test
```

## License

MIT. See `LICENSE`.
