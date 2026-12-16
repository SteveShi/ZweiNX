#include "hle/d3d9_hle.hpp"
#include "hle/win32_hle.hpp"
#include "rhi/rhi_deko3d.hpp"
#include "runtime/guest_arena.hpp"
#include "runtime/guest_cpu.hpp"
#include "runtime/vfs.hpp"

#ifdef ZWEINX_HAS_RECOMP
#include "recomp_funcs.hpp"
#endif

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <switch.h>

namespace {

constexpr uint32_t kZweiDiagModule = 0x199u; // Displays as 2409-xxxx on Atmosphere
std::atomic<uint32_t> g_boot_stage{0};
std::atomic<bool> g_clean_exit{false};
std::atomic<bool> g_in_abort_hook{false};

void write_boot_log_line(const char* line, bool truncate = false) {
    ::mkdir("sdmc:/switch", 0755);
    ::mkdir("sdmc:/switch/ZweiNX", 0755);
    std::FILE* fp = std::fopen("sdmc:/switch/ZweiNX/boot.log", truncate ? "w" : "a");
    if (fp) {
        std::fputs(line, fp);
        std::fputc('\n', fp);
        std::fflush(fp);
        std::fclose(fp);
    }
    std::printf("%s\n", line);
    std::fflush(stdout);
}

void trace_stage(uint32_t stage, const char* fmt, ...) {
    g_boot_stage.store(stage, std::memory_order_relaxed);
    char body[384];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    char line[448];
    std::snprintf(line, sizeof(line), "[ZweiNX S%02u] %s", stage, body);
    write_boot_log_line(line, stage == 1u);
}

void on_terminate() {
    if (g_in_abort_hook.exchange(true)) {
        diagAbortWithResult(MAKERESULT(kZweiDiagModule, g_boot_stage.load() | 0x200u));
    }
    const char* what_str = "unknown exception";
    if (auto ep = std::current_exception()) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            what_str = e.what();
        } catch (...) {
            what_str = "non-std::exception";
        }
    }
    char line[448];
    std::snprintf(line, sizeof(line), "[ZweiNX TERMINATE S%02u] %s",
                  g_boot_stage.load(), what_str);
    write_boot_log_line(line);
    diagAbortWithResult(MAKERESULT(kZweiDiagModule, g_boot_stage.load() | 0x200u));
}

void on_atexit() {
    if (g_clean_exit.load() || g_in_abort_hook.exchange(true)) return;
    char line[160];
    std::snprintf(line, sizeof(line), "[ZweiNX UNEXPECTED_EXIT S%02u]", g_boot_stage.load());
    write_boot_log_line(line);
    diagAbortWithResult(MAKERESULT(kZweiDiagModule, g_boot_stage.load() | 0x300u));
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
    if ((held & HidNpadButton_Up) || stick.y > 0.45f) snap.key_down[0xC8] = true;
    if ((held & HidNpadButton_Down) || stick.y < -0.45f) snap.key_down[0xD0] = true;
    if ((held & HidNpadButton_Left) || stick.x < -0.45f) snap.key_down[0xCB] = true;
    if ((held & HidNpadButton_Right) || stick.x > 0.45f) snap.key_down[0xCD] = true;
    if (held & HidNpadButton_A) { snap.key_down[0x1C] = true; snap.key_down[0x2C] = true; }
    if (held & HidNpadButton_B) { snap.key_down[0x2D] = true; }
    if (held & HidNpadButton_X) { snap.key_down[0x2E] = true; }
    if (held & HidNpadButton_Y) { snap.key_down[0x2F] = true; }
    if (held & HidNpadButton_Plus) { snap.key_down[0x01] = true; }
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

extern "C" void __wrap_abort(void) {
    if (!g_in_abort_hook.exchange(true)) {
        char line[160];
        std::snprintf(line, sizeof(line), "[ZweiNX ABORT S%02u] abort() invoked", g_boot_stage.load());
        write_boot_log_line(line);
    }
    diagAbortWithResult(MAKERESULT(kZweiDiagModule, g_boot_stage.load() | 0x100u));
}

int main(int, char**) {
    std::set_terminate(on_terminate);
    std::atexit(on_atexit);

    const Result sock_rc = socketInitializeDefault();
    int nxlink_fd = -1;
    if (R_SUCCEEDED(sock_rc)) {
        nxlink_fd = nxlinkStdio();
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    u64 total_mem = 0;
    u64 used_mem = 0;
    svcGetInfo(&total_mem, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used_mem, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    const AppletType atype = appletGetAppletType();

    trace_stage(1, "Boot start | appletType=%d | totalMem=%llu MiB | usedMem=%llu MiB | nxlink=%d",
                static_cast<int>(atype),
                static_cast<unsigned long long>(total_mem / (1024ull * 1024ull)),
                static_cast<unsigned long long>(used_mem / (1024ull * 1024ull)),
                nxlink_fd);

    const Result romfs_rc = romfsInit();
    trace_stage(2, "romfsInit rc=0x%08X", static_cast<unsigned int>(romfs_rc));

    if (total_mem > 0 && total_mem < 768ull * 1024ull * 1024ull) {
        char msg[320];
        std::snprintf(msg, sizeof(msg),
                      "Insufficient RAM (%llu MiB, appletType=%d).\n"
                      "Launch hbmenu in Title Takeover mode (hold R while opening a game).",
                      static_cast<unsigned long long>(total_mem / (1024ull * 1024ull)),
                      static_cast<int>(atype));
        write_boot_log_line(msg);
        show_error_console(msg);
        if (R_SUCCEEDED(romfs_rc)) romfsExit();
        if (R_SUCCEEDED(sock_rc)) socketExit();
        g_clean_exit.store(true);
        return 0;
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    try {
        zweinx::runtime::Vfs vfs;
        const char* mounted_root = nullptr;
        if (R_SUCCEEDED(romfs_rc) && vfs.mount_directory("romfs:/") && vfs.resolve("ZWEI2PDX9.exe").has_value()) {
            mounted_root = "romfs:/";
        } else if (vfs.mount_directory("sdmc:/switch/ZweiNX") && vfs.resolve("ZWEI2PDX9.exe").has_value()) {
            mounted_root = "sdmc:/switch/ZweiNX";
        }
        trace_stage(3, "VFS mount=%s | files=%zu",
                    mounted_root ? mounted_root : "FAILED", vfs.indexed_file_count());

        if (!mounted_root) {
            char buf[320];
            std::snprintf(buf, sizeof(buf),
                          "Game data missing at romfs:/ or sdmc:/switch/ZweiNX.\n"
                          "Expected ZWEI2PDX9.exe + data/ + bgm/ + wav/ + bin/.\n"
                          "romfsInit rc = 0x%08X | files=%zu",
                          static_cast<unsigned int>(romfs_rc), vfs.indexed_file_count());
            write_boot_log_line(buf);
            show_error_console(buf);
            if (R_SUCCEEDED(romfs_rc)) romfsExit();
            if (R_SUCCEEDED(sock_rc)) socketExit();
            g_clean_exit.store(true);
            return 0;
        }

        auto exe_path = vfs.resolve("ZWEI2PDX9.exe");
        trace_stage(4, "Resolved exe=%s", exe_path ? exe_path->c_str() : "NONE");

        trace_stage(5, "Allocating 512 MiB GuestArena...");
        auto arena = std::make_unique<zweinx::runtime::GuestArena>();

        std::string err;
        if (!arena->load_pe32(*exe_path, err)) {
            trace_stage(6, "PE32 load failed: %s", err.c_str());
            show_error_console(("PE32 load error: " + err).c_str());
            if (R_SUCCEEDED(romfs_rc)) romfsExit();
            if (R_SUCCEEDED(sock_rc)) socketExit();
            g_clean_exit.store(true);
            return 0;
        }
        trace_stage(6, "PE32 loaded EP=0x%08X sections=%zu imports=%zu",
                    arena->entry_point_va(), arena->sections().size(), arena->imports().size());

#ifdef ZWEINX_HAS_RECOMP
        trace_stage(7, "Initializing Deko3dBackend, D3D9Hle, Win32Hle...");
        auto deko = std::make_unique<zweinx::rhi::Deko3dBackend>();
        auto d3d9 = std::make_unique<zweinx::hle::D3D9Hle>(*arena, deko.get());
        auto win32 = std::make_unique<zweinx::hle::Win32Hle>(*arena, vfs, *d3d9);
        win32->bind_imports_from_arena();
        win32->set_force_chinese_lang(true);
        win32->set_save_dir("sdmc:/switch/ZweiNX/save");
        win32->set_input_poll_callback([&pad](zweinx::hle::InputSnapshot& snap) {
            poll_switch_pad(pad, snap);
        });

        trace_stage(8, "Registering static recompiled functions...");
        zweinx::recomp::register_all_functions(*win32);
        trace_stage(8, "Registered %zu functions | %zu IAT bindings",
                    win32->registered_function_count(), win32->bound_import_count());

        zweinx::runtime::GuestCtx ctx{};
        ctx.esp = zweinx::runtime::GuestArena::kStackTop;
        ctx.ebp = ctx.esp;
        ctx.fs_base = zweinx::runtime::GuestArena::kTebBase;

        uint8_t* mem = arena->ptr(zweinx::runtime::GuestArena::kArenaBase);
        zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x00u, 0xffffffffu);
        zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x04u, zweinx::runtime::GuestArena::kStackTop);
        zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x08u, zweinx::runtime::GuestArena::kHeapLimit);
        zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x18u, ctx.fs_base);
        zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x24u, 1u);

        zweinx::runtime::push32(&ctx, mem, 0xdeadbeefu);
        trace_stage(9, "Entering ZWEI2PDX9 EP=0x%08X", arena->entry_point_va());
        win32->dispatch_indirect(ctx, arena->entry_point_va());

        const bool shaders_ok = deko->default_shaders_loaded();
        const uint32_t tex_used_mb = deko->tex_pool_used_bytes() / (1024u * 1024u);
        trace_stage(11, "Returned from EP | halted=%d exit=0x%X presents=%u draws=%u tex=%u shaders=%d",
                    ctx.halted ? 1 : 0, ctx.exit_code,
                    d3d9->present_count(), d3d9->draw_call_count(), d3d9->created_textures(),
                    shaders_ok ? 1 : 0);

        deko->shutdown();
        trace_stage(12, "Deko3dBackend shutdown complete");

        char summary[512];
        std::snprintf(summary, sizeof(summary),
                      "ZWEI2PDX9 exited.\n"
                      "Halted=%d exit=0x%X | VFS=%zu | ShadersOK=%d | TexPool=%u MiB\n"
                      "IAT=%llu | Presents=%u | Draws=%u | Textures=%u\n"
                      "UnhandledIAT=%zu | MissedIndirect=%zu | UnhandledD3D9=%zu",
                      ctx.halted ? 1 : 0, ctx.exit_code, vfs.indexed_file_count(),
                      shaders_ok ? 1 : 0, tex_used_mb,
                      static_cast<unsigned long long>(win32->import_call_count()),
                      d3d9->present_count(), d3d9->draw_call_count(), d3d9->created_textures(),
                      win32->unhandled_imports().size(),
                      win32->missed_indirect_targets().size(),
                      d3d9->unhandled_device_slots().size());
        write_boot_log_line(summary);
        if (appletMainLoop() && (d3d9->present_count() == 0 || ctx.exit_code != 0)) {
            show_error_console(summary);
        }
#else
        show_error_console("Built without extracted/recomp chunks. Run tools/x86_lifter.py first.");
#endif
    } catch (const std::exception& e) {
        char buf[384];
        std::snprintf(buf, sizeof(buf), "C++ exception at stage %u:\n%s", g_boot_stage.load(), e.what());
        write_boot_log_line(buf);
        show_error_console(buf);
    } catch (...) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "Unknown C++ exception at stage %u.", g_boot_stage.load());
        write_boot_log_line(buf);
        show_error_console(buf);
    }

    if (R_SUCCEEDED(romfs_rc)) romfsExit();
    if (R_SUCCEEDED(sock_rc)) socketExit();
    g_clean_exit.store(true);
    return 0;
}
