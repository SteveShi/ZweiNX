# ZweiNX

[简体中文](README.zh-CN.md)

Static recompilation and native Nintendo Switch (Gen 1) port project for **Zwei: The Ilvard Insurrection** (2018 GOG DRM-free `ZWEI2PDX9.exe` baseline).

## Scope

- Target hardware: Nintendo Switch (Tegra X1, AArch64, Horizon OS full-RAM title mode via `.nsp` / `.nro`).
- Architecture: Offline x86-32 to C++20 static recompilation (3,363 functions, 99.99% coverage), 512 MiB 32-bit guest linear arena (`0x00400000`–`0x20400000`), Win32/D3D9/DInput8/DSound HLE shims, thin RHI (desktop OpenGL 3.3 Core / Switch `deko3d` + `uam`), `SDL2`, and `libjpeg-turbo`.
- Assets: Users supply their own legal GOG copy of *Zwei: The Ilvard Insurrection*. This repository contains zero copyrighted game assets, binaries, or console keys.

## Repository Layout

- `assets/`: Switch `256x256` baseline JPEG icon (`icon.jpg`) and `1024x1024` master (`icon_1024.jpg`).
- `src/packs/`: Portable C++20 implementation of `Bin/Packs.dll` (`ExecUnpack`, `BMPLoad`, `MMV3`).
- `src/runtime/`: 32-bit `GuestArena` PE32 loader and case-insensitive `Vfs` + `Zwei2.def` parser.
- `src/hle/`: Win32 (172/172 PE32 imports), D3D9 COM, DirectInput8, DirectSound, and `Packs.dll` HLE layers.
- `src/rhi/`: Minimal RHI contract shared by desktop OpenGL 3.3 Core (`rhi_gl.cpp`) and Switch `deko3d` (`rhi_deko3d.cpp`).
- `shaders/`: Default GLSL 4.50 UI/2D shaders compiled into `.dksh` via `uam`.
- `src/main_desktop.cpp`: Desktop runner linking static recompilation chunks with OpenGL 3.3 Core and headless frame dump.
- `src/main_switch.cpp`: Nintendo Switch (`libnx`) AArch64 entry with `deko3d` backend, static recompilation boot, and Joy-Con/Pro radial deadzone input.
- `tools/`: PE metadata extractor, 73-shader DX9 ASM to GLSL 4.50 translator, and x86-32 to C++20 static lifter (`x86_lifter.py`).
- `nx/`: NPDM title metadata (`ZweiNX.json`) for full-RAM `.nsp` packaging.
- `scripts/build-switch.sh`: Apple `container` (`docker.io/devkitpro/devkita64:latest`) build and shader compilation pipeline.
- `scripts/run-nxlink.sh`: Fast NRO build and TCP log streaming launcher via `nxlink`.
- `scripts/package-nsp.sh`: Personal-use `.nsp` packager via `hacBrewPack` (mounts local game assets and external `prod.keys` read-only).

## Build & Verify

### macOS / Linux Host Tests & Desktop Boot

```bash
python3 tools/extract_zwei2.py "/path/to/Zwei - The Ilvard Insurrection" extracted
python3 tools/x86_lifter.py "/path/to/Zwei - The Ilvard Insurrection/ZWEI2PDX9.exe" extracted/recomp
cmake -S . -B build -G Ninja
cmake --build build
./build/zwei_phase1_tests "/path/to/Zwei - The Ilvard Insurrection"
./build/zwei_phase2_tests "/path/to/Zwei - The Ilvard Insurrection"
./build/zwei_desktop "/path/to/Zwei - The Ilvard Insurrection" --headless --max-frames 900 --dump-ppm /tmp/title.ppm
```

### Nintendo Switch 1 Build (via Apple `container`)

```bash
./scripts/build-switch.sh
```

Produces `build-nx/ZweiNX.nro` (with embedded `.dksh` shaders), `build-nx/exefs/main` (NSO), `build-nx/exefs/main.npdm`, `build-nx/control.nacp`, and compiled Maxwell `.dksh` shaders.

### Fast NRO Iteration via `nxlink`

Copy `ZWEI2PDX9.exe`, `data/`, `bgm/`, `wav/`, and `bin/` into `sdmc:/switch/ZweiNX/`. Open Homebrew Menu via Title Takeover (hold `R` while launching a title), press `Y` for NetLoader, and run:

```bash
./scripts/run-nxlink.sh <switch_ip>
```

### Personal `.nsp` Packaging

```bash
./scripts/package-nsp.sh "/path/to/Zwei - The Ilvard Insurrection" "/path/to/prod.keys"
```

Produces `dist/ZweiNX_01005a5745492000.nsp` with embedded `exefs`, `control` (`icon.jpg` + `control.nacp`), `romfs` (owned game assets + compiled `.dksh` shaders), and `hactool` integrity verification.

## Author

Steve Shi
