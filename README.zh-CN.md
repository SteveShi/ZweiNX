# ZweiNX

[English](README.md)

**双星物语2：伊尔巴德起义（Zwei: The Ilvard Insurrection）** Nintendo Switch 1 代静态重编译与原生移植工程（基线：2018 GOG 无 DRM 版 `ZWEI2PDX9.exe`）。

## 工程范围

- **目标平台**：Nintendo Switch 1 代（Tegra X1 / AArch64 / Horizon OS 全内存模式 `.nsp` 与 `.nro`）。
- **核心架构**：x86-32 离线静态重编译为 C++20（3,363 函数，100.0% 指令覆盖）、1024 MiB 32 位客体连续地址空间（`0x00400000`–`0x40400000`）、Win32/D3D9/DInput8/DSound/DShow HLE 兼容层、Switch 三核异步 RHI（`ThreadedRhiBackend` + `deko3d` + `uam` / 桌面 OpenGL 3.3 Core）、离线 ASTC 4×4 贴图管线（`iti2astc`）、`SDL2`、`FFmpeg`、`libjpeg-turbo`。
- **资产合规**：用户自备合法拥有的 GOG 游戏本体（个人打包 `.nsp`/`.nro` 如需图标请自行在本地放置 `256×256` Baseline JPEG 至 `assets/icon.jpg`）；本仓库零版权资产、零游戏二进制、零版权图标、零主机密钥。

## 目录结构

- `assets/`：原创 `1024×1024` 图标源图（`icon_1024.jpg`；本地打包 `.nsp`/`.nro` 时请自行放置 `256×256` Baseline JPEG 至 `assets/icon.jpg`）。
- `src/packs/`：`Bin/Packs.dll` 的原生 C++20 跨平台实现（`ExecUnpack`、`BMPLoad`、ZAST ASTC 容器、`MMV3`）。
- `src/runtime/`：32 位 `GuestArena` PE32 加载器、大小写无关 `Vfs` 与 `Zwei2.def` 解析器。
- `src/hle/`：Win32（172/172 PE32 导入）、D3D9 COM、DirectInput8、DirectSound 与 `Packs.dll` 兼容层。
- `src/rhi/`：桌面 OpenGL 3.3 Core（`rhi_gl.cpp`）与 Switch `deko3d`（`rhi_deko3d.cpp`）共用图形后端。
- `shaders/`：`uam` 编译为 `.dksh` 的默认 GLSL 4.50 UI/2D 着色器。
- `src/main_desktop.cpp`：链接静态重编译块与 OpenGL 3.3 Core 的桌面启动器（支持无头帧导出）。
- `src/main_switch.cpp`：Nintendo Switch（`libnx`）AArch64 启动入口，集成 `deko3d`、静态重编译与手柄死区输入映射。
- `tools/`：`ZWEI2PDX9.exe` 元数据提取器、73 段 DX9 汇编→GLSL 4.50 转译器、x86-32→C++20 静态重编译器（`x86_lifter.py`）。
- `nx/`：全内存 `.nsp` 打包用 NPDM 元数据清单（`ZweiNX.json`）。
- `VERSION`：版本单一事实源，供 CMake、NACP 元数据与 NSP 打包脚本共用。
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

构建不可变的基础 `.nsp`（`01005a5745492000`，打包前请自备 `256×256` Baseline JPEG 图标放置于 `assets/icon.jpg` 或通过 `ZWEINX_ICON_PATH` 指定）：

```bash
./scripts/package-nsp.sh "/path/to/Zwei - The Ilvard Insurrection" "/path/to/prod.keys"
```

打包输出 `dist/ZweiNX_01005a5745492000_v<version>.nsp`，整合 `exefs`、`control`（本地自定义图标与 `control.nacp`）、`romfs`（本机游戏资产与 `.dksh` 着色器），通过 `hactool` 校验完整性，并将版本基线（`ZweiNX.elf`、`exefs/`、`control/`、`base_program.header`、`base_meta.cnmt`、`manifest.json`）归档至 `build-nx/releases/v<version>/`。

后续发布代码更新无需重打完整 RomFS，保留基础 `.nsp` 即可生成约 21 MB 的 BKTR 更新/补丁 `.nsp`（`01005a5745492800`）：

```bash
./scripts/package-update-nsp.sh <new_version> dist/ZweiNX_01005a5745492000_v<base_version>.nsp "/path/to/prod.keys" --content-version 65536
```

若后续更新同时修改了 `.dksh` 着色器，追加 `--game-dir "/path/to/Zwei - The Ilvard Insurrection"` 即可生成文件级增量 BKTR 补丁包，复用基础 `.nsp` 中所有未变游戏资产。

## 开源许可证与免责声明

- **许可证**：本仓库采用 **GNU General Public License v3.0（GPL-3.0）** 开源，详见 [LICENSE](LICENSE)。
- **免责声明**：ZweiNX 为独立开发的静态重编译与引擎兼容层工程，与日本 Falcom、XSEED Games、Marvelous USA 或 Nintendo 无任何官方关联或授权。本仓库不包含也不分发任何受版权保护的游戏代码、美术/图标、音频或主机密钥；用户须自行使用合法购买的正版《双星物语2：伊尔巴德起义》在本地构建。

## 作者

轩楝（Steve Shi）
