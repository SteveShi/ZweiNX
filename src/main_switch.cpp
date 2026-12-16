#include "hle/d3d9_hle.hpp"
#include "hle/win32_hle.hpp"
#include "rhi/rhi_deko3d.hpp"
#include "runtime/guest_arena.hpp"
#include "runtime/guest_cpu.hpp"
#include "runtime/vfs.hpp"

#ifdef ZWEINX_HAS_RECOMP
#include "recomp_funcs.hpp"
#endif

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <switch.h>

namespace {

void log_sd(const char* msg) {
    ::mkdir("sdmc:/switch", 0755);
    ::mkdir("sdmc:/switch/ZweiNX", 0755);
    std::FILE* fp = std::fopen("sdmc:/switch/ZweiNX/boot.log", "a");
    if (fp) {
        std::fputs(msg, fp);
        std::fputc('\n', fp);
        std::fclose(fp);
    }
}

struct StickOutput {
    float x = 0.0f;
    float y = 0.0f;
};

StickOutput apply_radial_deadzone(int32_t raw_x, int32_t raw_y, float deadzone = 0.14f) {
    const float nx = static_cast<float>(raw_x) / 32767.0f;
    const float ny = static_cast<float>(raw_y) / 32767.0f;
    const float mag = std::sqrt(nx * nx + ny * ny);
    if (mag < deadzone) return {0.0f, 0.0f};
    const float scaled = std::fmin(1.0f, (mag - deadzone) / (1.0f - deadzone));
    return {(nx / mag) * scaled, (ny / mag) * scaled};
}

void poll_switch_pad(PadState& pad, zweinx::hle::InputSnapshot& snap) {
    if (!appletMainLoop()) {
        snap.quit_requested = true;
        return;
    }
    padUpdate(&pad);
    const u64 held = padGetButtons(&pad);
    const HidAnalogStickState ls = padGetStickPos(&pad, 0);
    const StickOutput stick = apply_radial_deadzone(ls.x, ls.y);

    snap.stick_x = stick.x;
    snap.stick_y = -stick.y; // Invert Y to match DirectInput top-negative axis.
    snap.buttons = 0;
    if (held & HidNpadButton_A) snap.buttons |= (1u << 0);
    if (held & HidNpadButton_B) snap.buttons |= (1u << 1);
    if (held & HidNpadButton_X) snap.buttons |= (1u << 2);
    if (held & HidNpadButton_Y) snap.buttons |= (1u << 3);
    if (held & HidNpadButton_L) snap.buttons |= (1u << 4);
    if (held & HidNpadButton_R) snap.buttons |= (1u << 5);
    if (held & HidNpadButton_ZL) snap.buttons |= (1u << 6);
    if (held & HidNpadButton_ZR) snap.buttons |= (1u << 7);
    if (held & HidNpadButton_Plus) snap.buttons |= (1u << 8);
    if (held & HidNpadButton_Minus) snap.buttons |= (1u << 9);

    std::memset(snap.key_down, 0, sizeof(snap.key_down));
    // DirectInput DIK_* scancodes for keyboard-driven menus and combat fallback.
    if ((held & HidNpadButton_Up) || stick.y > 0.45f) snap.key_down[0xC8] = true;    // DIK_UP
    if ((held & HidNpadButton_Down) || stick.y < -0.45f) snap.key_down[0xD0] = true; // DIK_DOWN
    if ((held & HidNpadButton_Left) || stick.x < -0.45f) snap.key_down[0xCB] = true; // DIK_LEFT
    if ((held & HidNpadButton_Right) || stick.x > 0.45f) snap.key_down[0xCD] = true; // DIK_RIGHT
    if (held & HidNpadButton_A) { snap.key_down[0x1C] = true; snap.key_down[0x2C] = true; } // RETURN / Z
    if (held & HidNpadButton_B) { snap.key_down[0x2D] = true; } // X
    if (held & HidNpadButton_X) { snap.key_down[0x2E] = true; } // C
    if (held & HidNpadButton_Y) { snap.key_down[0x2F] = true; } // V
    if (held & HidNpadButton_Plus) { snap.key_down[0x01] = true; } // ESCAPE
    if ((held & HidNpadButton_Plus) && (held & HidNpadButton_Minus)) {
        snap.quit_requested = true;
    }
}

void show_error_console(const char* msg) {
    PrintConsole* con = consoleInit(nullptr);
    if (con) {
        std::printf("ZweiNX (Nintendo Switch AArch64)\n");
        std::printf("================================\n\n%s\n\nPress + to exit.\n", msg);
        consoleUpdate(nullptr);
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        if (con) consoleUpdate(nullptr);
    }
    if (con) consoleExit(nullptr);
}

} // namespace

int main(int, char**) {
    const Result romfs_rc = romfsInit();
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    zweinx::runtime::Vfs vfs;
    const bool mounted = (R_SUCCEEDED(romfs_rc) && vfs.mount_directory("romfs:/")) ||
                         vfs.mount_directory("sdmc:/switch/ZweiNX");
    if (!mounted) {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "Game data missing at romfs:/ or sdmc:/switch/ZweiNX.\nromfsInit rc = 0x%08X",
                      static_cast<unsigned int>(romfs_rc));
        show_error_console(buf);
        if (R_SUCCEEDED(romfs_rc)) romfsExit();
        return 0;
    }

    auto exe_path = vfs.resolve("ZWEI2PDX9.exe");
    if (!exe_path) {
        show_error_console("ZWEI2PDX9.exe missing from mounted game directory.");
        romfsExit();
        return 0;
    }

    zweinx::runtime::GuestArena arena;
    std::string err;
    if (!arena.load_pe32(*exe_path, err)) {
        show_error_console(("PE32 load error: " + err).c_str());
        romfsExit();
        return 0;
    }

#ifdef ZWEINX_HAS_RECOMP
    zweinx::rhi::Deko3dBackend deko;
    zweinx::hle::D3D9Hle d3d9(arena, &deko);
    zweinx::hle::Win32Hle win32(arena, vfs, d3d9);
    win32.bind_imports_from_arena();
    win32.set_force_chinese_lang(true);
    win32.set_save_dir("sdmc:/switch/ZweiNX/save");
    win32.set_input_poll_callback([&pad](zweinx::hle::InputSnapshot& snap) {
        poll_switch_pad(pad, snap);
    });
    zweinx::recomp::register_all_functions(win32);

    zweinx::runtime::GuestCtx ctx{};
    ctx.esp = zweinx::runtime::GuestArena::kStackTop;
    ctx.ebp = ctx.esp;
    ctx.fs_base = zweinx::runtime::GuestArena::kTebBase;

    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x00u, 0xffffffffu);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x04u, zweinx::runtime::GuestArena::kStackTop);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x08u, zweinx::runtime::GuestArena::kHeapLimit);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x18u, ctx.fs_base);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x24u, 1u);

    zweinx::runtime::push32(&ctx, mem, 0xdeadbeefu);
    log_sd("Enter ZWEI2PDX9 entry point");
    win32.dispatch_indirect(ctx, arena.entry_point_va());
    const bool shaders_ok = deko.default_shaders_loaded();
    const uint32_t tex_used_mb = deko.tex_pool_used_bytes() / (1024u * 1024u);
    deko.shutdown();

    char summary[512];
    std::snprintf(summary, sizeof(summary),
                  "ZWEI2PDX9 exited.\n"
                  "Halted=%d exit=0x%X | VFS=%zu | ShadersOK=%d | TexPool=%u MiB\n"
                  "IAT=%llu | Presents=%u | Draws=%u | Textures=%u\n"
                  "UnhandledIAT=%zu | MissedIndirect=%zu | UnhandledD3D9=%zu",
                  ctx.halted ? 1 : 0, ctx.exit_code, vfs.indexed_file_count(),
                  shaders_ok ? 1 : 0, tex_used_mb,
                  static_cast<unsigned long long>(win32.import_call_count()),
                  d3d9.present_count(), d3d9.draw_call_count(), d3d9.created_textures(),
                  win32.unhandled_imports().size(),
                  win32.missed_indirect_targets().size(),
                  d3d9.unhandled_device_slots().size());
    log_sd(summary);
    if (appletMainLoop() && (d3d9.present_count() == 0 || ctx.exit_code != 0)) {
        show_error_console(summary);
    }
#else
    show_error_console("Built without extracted/recomp chunks. Run tools/x86_lifter.py first.");
#endif

    romfsExit();
    return 0;
}
