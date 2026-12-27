# ZweiNX

[English](README.md)

**双星物语2：伊尔巴德起义（Zwei: The Ilvard Insurrection）** Nintendo Switch 1 代静态重编译与原生移植工程（基线：2018 GOG 无 DRM 版 `ZWEI2PDX9.exe`）。

## 工程范围

- **目标平台**：Nintendo Switch 1 代（Tegra X1 / AArch64 / Horizon OS 全内存模式 `.nsp` 与 `.nro`）。
- **核心架构**：x86-32 离线静态重编译为 C++20（3,363 函数，99.99% 指令覆盖）、1024 MiB 32 位客体连续地址空间（`0x00400000`–`0x40400000`）、Win32/D3D9/DInput8/DSound HLE 兼容层、薄 RHI 双后端（桌面 OpenGL 3.3 Core / Switch `deko3d` + `uam`）、`SDL2`、`libjpeg-turbo`。
- **资产合规**：用户自备合法拥有的 GOG 游戏本体；本仓库零版权资产、零游戏二进制、零主机密钥。

## 目录结构

- `assets/`：Switch `256×256` Baseline JPEG 主界面图标（`icon.jpg`）与 `1024×1024` 原图（`icon_1024.jpg`）。
- `src/packs/`：`Bin/Packs.dll` 的原生 C++20 跨平台实现（`ExecUnpack`、`BMPLoad`、`MMV3`）。
- `src/runtime/`：32 位 `GuestArena` PE32 加载器、大小写无关 `Vfs` 与 `Zwei2.def` 解析器。
- `src/hle/`：Win32（172/172 PE32 导入）、D3D9 COM、DirectInput8、DirectSound 与 `Packs.dll` 兼容层。
- `src/rhi/`：桌面 OpenGL 3.3 Core（`rhi_gl.cpp`）与 Switch `deko3d`（`rhi_deko3d.cpp`）共用图形后端。
- `shaders/`：`uam` 编译为 `.dksh` 的默认 GLSL 4.50 UI/2D 着色器。
- `src/main_desktop.cpp`：链接静态重编译块与 OpenGL 3.3 Core 的桌面启动器（支持无头帧导出）。
- `src/main_switch.cpp`：Nintendo Switch（`libnx`）AArch64 启动入口，集成 `deko3d`、静态重编译与手柄死区输入映射。
- `tools/`：`ZWEI2PDX9.exe` 元数据提取器、73 段 DX9 汇编→GLSL 4.50 转译器、x86-32→C++20 静态重编译器（`x86_lifter.py`）。
- `nx/`：全内存 `.nsp` 打包用 NPDM 元数据清单（`ZweiNX.json`）。
- `VERSION`：版本单一事实源（`1.0.1`），供 CMake、NACP 元数据与 NSP 打包脚本共用。
- `scripts/build-switch.sh`：Apple `container`（`docker.io/devkitpro/devkita64:latest`）一键 Switch 编译与 `.dksh` 着色器编译脚本。
- `scripts/run-nxlink.sh`：NRO 增量编译与 `nxlink` TCP 实时日志推送脚本。
- `scripts/package-nsp.sh`：个人自用基础 `.nsp`（`01005a5745492000`）打包脚本，调用 `hacBrewPack` 只读挂载本机游戏目录与外部 `prod.keys`，并自动归档版本基线至 `build-nx/releases/v<version>/`。
- `scripts/package-update-nsp.sh`：个人自用轻量级 Switch 更新/补丁 `.nsp`（`01005a5745492800`）打包脚本，基于 BKTR RomFS 重定向（`tools/build_update_nsp.py` + `tools/hacpack-bktr.patch`）。

## 编译与验收

### macOS / Linux 桌面测试与启动

```bash
python3 tools/extract_zwei2.py "/path/to/Zwei - The Ilvard Insurrection" extracted
python3 tools/x86_lifter.py "/path/to/Zwei - The Ilvard Insurrection/ZWEI2PDX9.exe" extracted/recomp
cmake -S . -B build -G Ninja
cmake --build build
./build/zwei_phase1_tests "/path/to/Zwei - The Ilvard Insurrection"
./build/zwei_phase2_tests "/path/to/Zwei - The Ilvard Insurrection"
./build/zwei_desktop "/path/to/Zwei - The Ilvard Insurrection" --headless --max-frames 900 --dump-ppm /tmp/title.ppm
```

### Nintendo Switch 1 容器构建

```bash
./scripts/build-switch.sh
```

构建产物位于 `build-nx/`：`ZweiNX.nro`（内嵌 `.dksh` 着色器）、`exefs/main`（NSO）、`exefs/main.npdm`、`control.nacp` 与 `uam` 编译生成的 Maxwell `.dksh` 着色器。

### NRO 与 `nxlink` 快速迭代

拷贝 `ZWEI2PDX9.exe`、`data/`、`bgm/`、`wav/`、`bin/` 至 `sdmc:/switch/ZweiNX/`。按住 `R` 启动任意游戏进入全内存 Homebrew Menu，按 `Y` 开启 NetLoader，执行：

```bash
./scripts/run-nxlink.sh <Switch_IP>
```

### 个人自用 `.nsp` 打包（基础包与后续更新补丁）

构建不可变的基础 `.nsp`（`01005a5745492000`，例如 `v1.0.1`）：

```bash
./scripts/package-nsp.sh "/path/to/Zwei - The Ilvard Insurrection" "/path/to/prod.keys"
```

打包输出 `dist/ZweiNX_01005a5745492000_v1.0.1.nsp`，整合 `exefs`、`control`（自定义图标与 `control.nacp`）、`romfs`（本机游戏资产与 `.dksh` 着色器），通过 `hactool` 校验完整性，并将版本基线（`ZweiNX.elf`、`exefs/`、`control/`、`base_program.header`、`base_meta.cnmt`、`manifest.json`）归档至 `build-nx/releases/v1.0.1/`。

后续发布代码更新（如 `1.0.2`、`1.0.3`）无需重打 2+ GB RomFS，保留 `v1.0.1` 基础 `.nsp` 即可生成约 21 MB 的 BKTR 更新/补丁 `.nsp`（`01005a5745492800`）：

```bash
./scripts/package-update-nsp.sh 1.0.2 dist/ZweiNX_01005a5745492000_v1.0.1.nsp "/path/to/prod.keys"
```

若后续更新同时修改了 `.dksh` 着色器，追加 `--game-dir "/path/to/Zwei - The Ilvard Insurrection"` 即可生成文件级增量 BKTR 补丁包，复用基础 `.nsp` 中所有未变游戏资产。

## 作者

轩楝（Steve Shi）
