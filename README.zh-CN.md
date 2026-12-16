# ZweiNX

[English](README.md)

**双星物语2：伊尔巴德起义（Zwei: The Ilvard Insurrection）** Nintendo Switch 1 代静态重编译与原生移植工程（基线：2018 GOG 无 DRM 版 `ZWEI2PDX9.exe`）。

## 工程范围

- **目标平台**：Nintendo Switch 1 代（Tegra X1 / AArch64 / Horizon OS 全内存模式 `.nsp` 与 `.nro`）。
- **核心架构**：x86-32 离线静态重编译、32 位客体连续地址空间（`0x00400000`–`0x08000000`）、Win32/D3D9 HLE 兼容层、薄 RHI 双后端（桌面 OpenGL / Switch `deko3d` + `uam`）、`SDL2`、`libjpeg-turbo`、`ffmpeg`。
- **资产合规**：用户自备合法拥有的 GOG 游戏本体；本仓库零版权资产、零游戏二进制、零主机密钥。

## 目录结构

- `assets/`：Switch `256×256` Baseline JPEG 主界面图标（`icon.jpg`）与 `1024×1024` 原图（`icon_1024.jpg`）。
- `src/packs/`：`Bin/Packs.dll` 的原生 C++20 跨平台实现（`ExecUnpack`、`BMPLoad`、`MMV3`）。
- `src/runtime/`：32 位 `GuestArena` PE32 加载器、大小写无关 `Vfs` 与 `Zwei2.def` 解析器。
- `src/rhi/`：面向桌面 OpenGL 与 Switch `deko3d` 的精简图形后端接口。
- `src/main_switch.cpp`：Nintendo Switch（`libnx`）阶段一可启动入口与手柄死区输入原型。
- `tools/`：`ZWEI2PDX9.exe` 元数据提取器、73 段 DX9 汇编→GLSL 4.50 转译器、x86-32 静态提升原型。
- `nx/`：全内存 `.nsp` 打包用 NPDM 元数据清单（`ZweiNX.json`）。
- `scripts/build-switch.sh`：Apple `container`（`docker.io/devkitpro/devkita64:latest`）一键 Switch 编译与 `.dksh` 着色器编译脚本。

## 编译与验收

### macOS / Linux 桌面集成测试

```bash
cmake -S . -B build -G Ninja
cmake --build build
./build/zwei_phase1_tests "/path/to/Zwei - The Ilvard Insurrection"
```

### Nintendo Switch 1 容器构建

```bash
./scripts/build-switch.sh
```

构建产物位于 `build-nx/`：`ZweiNX.nro`、`exefs/main`（NSO）、`exefs/main.npdm`、`control.nacp` 与 `uam` 编译生成的 Maxwell `.dksh` 着色器。

## 作者

轩楝（Steve Shi）
