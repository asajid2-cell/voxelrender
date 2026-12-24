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
