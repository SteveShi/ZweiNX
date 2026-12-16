#include "hle/d3d9_hle.hpp"
#include "hle/win32_hle.hpp"
#include "packs/packs.hpp"
#include "rhi/rhi_deko3d.hpp"
#include "runtime/guest_arena.hpp"
#include "runtime/vfs.hpp"

#include <cmath>
#include <cstdio>
#include <switch.h>

namespace {

struct StickOutput {
    float x = 0.0f;
    float y = 0.0f;
};

StickOutput apply_radial_deadzone(int32_t raw_x, int32_t raw_y, float deadzone = 0.14f) {
    const float nx = static_cast<float>(raw_x) / 32767.0f;
    const float ny = static_cast<float>(raw_y) / 32767.0f;
    const float mag = std::sqrt(nx * nx + ny * ny);
    if (mag < deadzone) {
        return {0.0f, 0.0f};
    }
    const float scaled = std::fmin(1.0f, (mag - deadzone) / (1.0f - deadzone));
    return {(nx / mag) * scaled, (ny / mag) * scaled};
}

} // namespace

int main(int, char**) {
    consoleInit(nullptr);
    romfsInit();

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    std::printf("ZweiNX Phase 1 Bring-Up (Nintendo Switch AArch64)\n");
    std::printf("=================================================\n");

    zweinx::runtime::Vfs vfs;
    const bool mounted_romfs = vfs.mount_directory("romfs:/");
    const bool mounted_sd = !mounted_romfs && vfs.mount_directory("sdmc:/switch/ZweiNX");

    if (mounted_romfs || mounted_sd) {
        std::printf("VFS mounted (%s): %zu files indexed\n",
                    mounted_romfs ? "romfs:/" : "sdmc:/switch/ZweiNX",
                    vfs.indexed_file_count());
        zweinx::runtime::Zwei2Config cfg;
        if (vfs.load_zwei2_def(cfg)) {
            std::printf("Config: %ux%u @ %u FPS | GAMELANG=%u HDASSETS=%u\n",
                        cfg.resolution_w, cfg.resolution_h, cfg.game_fps,
                        cfg.game_lang, cfg.hd_assets);
        }
        if (auto exe_path = vfs.resolve("ZWEI2PDX9.exe")) {
            zweinx::runtime::GuestArena arena;
            std::string err;
            if (arena.load_pe32(*exe_path, err)) {
                std::printf("GuestArena loaded ZWEI2PDX9.exe: EP=0x%08X sections=%zu imports=%zu\n",
                            arena.entry_point_va(), arena.sections().size(), arena.imports().size());
                zweinx::hle::D3D9Hle d3d9(arena, nullptr);
                zweinx::hle::Win32Hle win32(arena, vfs, d3d9);
                win32.bind_imports_from_arena();
                std::printf("Win32Hle ready: %zu IAT bindings active\n", win32.bound_import_count());
            } else {
                std::printf("GuestArena load error: %s\n", err.c_str());
            }
        }
    } else {
        std::printf("No game data found at romfs:/ or sdmc:/switch/ZweiNX\n");
    }

    std::printf("\nPress + (Start) to exit.\n");
    consoleUpdate(nullptr);

    while (appletMainLoop()) {
        padUpdate(&pad);
        const u64 kDown = padGetButtonsDown(&pad);
        if (kDown & HidNpadButton_Plus) {
            break;
        }
        const HidAnalogStickState ls = padGetStickPos(&pad, 0);
        const StickOutput stick = apply_radial_deadzone(ls.x, ls.y);
        (void)stick;
        consoleUpdate(nullptr);
    }

    romfsExit();
    consoleExit(nullptr);
    return 0;
}
