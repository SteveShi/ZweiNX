# ZweiNX

[简体中文](README.zh-CN.md)

Static recompilation and native Nintendo Switch (Gen 1) port project for **Zwei: The Ilvard Insurrection** (2018 GOG DRM-free `ZWEI2PDX9.exe` baseline).

## Scope

- Target hardware: Nintendo Switch (Tegra X1, AArch64, Horizon OS full-RAM title mode via `.nsp` / `.nro`).
- Architecture: Offline x86-32 to C static recompilation, 32-bit guest linear arena (`0x00400000`–`0x08000000`), Win32/D3D9 HLE shims, thin RHI (desktop OpenGL / Switch `deko3d` + `uam`), `SDL2`, `libjpeg-turbo`, and `ffmpeg`.
- Assets: Users supply their own legal GOG copy of *Zwei: The Ilvard Insurrection*. This repository contains zero copyrighted game assets, binaries, or console keys.

## Repository Layout

- `assets/`: Switch `256x256` baseline JPEG icon (`icon.jpg`) and `1024x1024` master (`icon_1024.jpg`).
- `src/packs/`: Portable C++20 implementation of `Bin/Packs.dll` (`ExecUnpack`, `BMPLoad`, `MMV3`).
- `src/runtime/`: 32-bit `GuestArena` PE32 loader and case-insensitive `Vfs` + `Zwei2.def` parser.
- `src/rhi/`: Minimal RHI contract shared by desktop OpenGL and Switch `deko3d`.
- `src/main_switch.cpp`: Nintendo Switch (`libnx`) Phase 1 bring-up entry with Joy-Con/Pro radial deadzone handling.
- `tools/`: PE metadata extractor, 73-shader DX9 ASM to GLSL 4.50 translator, and x86-32 static lifter prototype.
- `nx/`: NPDM title metadata (`ZweiNX.json`) for full-RAM `.nsp` packaging.
- `scripts/build-switch.sh`: Apple `container` (`docker.io/devkitpro/devkita64:latest`) build and shader compilation pipeline.

## Build & Verify

### macOS / Linux Host Tests

```bash
cmake -S . -B build -G Ninja
cmake --build build
./build/zwei_phase1_tests "/path/to/Zwei - The Ilvard Insurrection"
```

### Nintendo Switch 1 Build (via Apple `container`)

```bash
./scripts/build-switch.sh
```

Produces `build-nx/ZweiNX.nro`, `build-nx/exefs/main` (NSO), `build-nx/exefs/main.npdm`, `build-nx/control.nacp`, and compiled Maxwell `.dksh` shaders (when GLSL outputs exist under `extracted/shaders/glsl/`).

## Author

Steve Shi
