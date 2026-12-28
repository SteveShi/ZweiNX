#include "hle/d3d9_hle.hpp"
#include "hle/win32_hle.hpp"
#include "rhi/rhi_deko3d.hpp"
#include "rhi/rhi_threaded.hpp"
#include "runtime/guest_arena.hpp"
#include "runtime/guest_cpu.hpp"
#include "runtime/recomp_fast_draw.hpp"
#include "runtime/recomp_profiler.hpp"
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
#include <dirent.h>
#include <exception>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <switch.h>
#include <thread>

namespace {

constexpr uint32_t kZweiDiagModule = 0x199u; // Displays as 2409-xxxx on Atmosphere
std::atomic<uint32_t> g_boot_stage{0};
std::atomic<bool> g_clean_exit{false};
std::atomic<bool> g_in_abort_hook{false};

void write_boot_log_line(const char* line, bool truncate = false) {
#ifdef ZWEINX_ENABLE_DEBUG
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
#else
    (void)line;
    (void)truncate;
#endif
}

void trace_stage(uint32_t stage, const char* fmt, ...) {
    g_boot_stage.store(stage, std::memory_order_relaxed);
#ifdef ZWEINX_ENABLE_DEBUG
    char body[384];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    char line[448];
    std::snprintf(line, sizeof(line), "[ZweiNX S%02u] %s", stage, body);
    write_boot_log_line(line, stage == 1u);
#else
    (void)fmt;
#endif
}

void on_terminate() {
    if (g_in_abort_hook.exchange(true)) {
        diagAbortWithResult(MAKERESULT(kZweiDiagModule, g_boot_stage.load() | 0x200u));
    }
#ifdef ZWEINX_ENABLE_DEBUG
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
#endif
    diagAbortWithResult(MAKERESULT(kZweiDiagModule, g_boot_stage.load() | 0x200u));
}

void on_atexit() {
    if (g_clean_exit.load() || g_in_abort_hook.exchange(true)) return;
#ifdef ZWEINX_ENABLE_DEBUG
    char line[160];
    std::snprintf(line, sizeof(line), "[ZweiNX UNEXPECTED_EXIT S%02u]", g_boot_stage.load());
    write_boot_log_line(line);
#endif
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

void autofill_keyboard_gadgets(zweinx::runtime::GuestArena& arena) {
    if (!arena.in_bounds(0x035d9575u, 0x036263b0u - 0x035d9575u)) return;
    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);

    // Mirror sub_0052c2ce / sub_00531bc4 active gameplay gates so dialogue/menus never mutate gadget buffers.
    if (zweinx::runtime::mem_r8(mem, 0x036263a0u) != 0u ||
        zweinx::runtime::mem_r32(mem, 0x036261bcu) != 0u ||
        zweinx::runtime::mem_r32(mem, 0x036261c4u) != 0u ||
        zweinx::runtime::mem_r32(mem, 0x03626370u) != 0u) {
        return;
    }

    if (static_cast<int8_t>(zweinx::runtime::mem_r8(mem, 0x035d9575u)) > 0) {
        const uint8_t target_ch = zweinx::runtime::mem_r8(mem, 0x03626298u);
        if (target_ch >= static_cast<uint8_t>('A') && target_ch <= static_cast<uint8_t>('Z')) {
            zweinx::runtime::mem_w8(mem, 0x035d9b00u, target_ch);
            zweinx::runtime::mem_w8(mem, 0x035d9b01u, 0u);
            zweinx::runtime::mem_w32(mem, 0x03626374u, 1u);
        }
    }

    if (static_cast<int8_t>(zweinx::runtime::mem_r8(mem, 0x035d9576u)) > 0) {
        const uint32_t ans = zweinx::runtime::mem_r32(mem, 0x03626290u);
        if (ans >= 1u && ans < 999u) {
            char digits[8]{};
            const int len = std::snprintf(digits, sizeof(digits), "%u", ans);
            if (len > 0 && len <= 3) {
                for (int i = 0; i <= len; ++i) {
                    zweinx::runtime::mem_w8(mem, 0x035d9a80u + static_cast<uint32_t>(i),
                                            static_cast<uint8_t>(digits[i]));
                }
                zweinx::runtime::mem_w32(mem, 0x0362636cu, static_cast<uint32_t>(len));
            }
        }
    }
}

void poll_switch_pad(PadState& pad, zweinx::hle::InputSnapshot& snap, zweinx::runtime::GuestArena* arena) {
    if (!appletMainLoop()) {
        snap.quit_requested = true;
        return;
    }
    padUpdate(&pad);
    const u64 held = padGetButtons(&pad);
    const u64 down = padGetButtonsDown(&pad);
    const HidAnalogStickState ls = padGetStickPos(&pad, 0);
    const HidAnalogStickState rs = padGetStickPos(&pad, 1);
    const StickOutput stick = apply_radial_deadzone(ls.x, ls.y);
    const StickOutput rstick = apply_radial_deadzone(rs.x, rs.y, 0.20f);

    snap.stick_x = stick.x;
    snap.stick_y = -stick.y; // Invert Y to match WinMM/DirectInput top-negative axis.
    const bool d_up = (held & HidNpadButton_Up) != 0;
    const bool d_down = (held & HidNpadButton_Down) != 0;
    const bool d_left = (held & HidNpadButton_Left) != 0;
    const bool d_right = (held & HidNpadButton_Right) != 0;
    if (d_left) snap.stick_x = -1.0f;
    else if (d_right) snap.stick_x = 1.0f;
    if (d_up) snap.stick_y = -1.0f;
    else if (d_down) snap.stick_y = 1.0f;

    snap.pov = 0xFFFFu;
    if (d_up && d_right) snap.pov = 4500u;
    else if (d_down && d_right) snap.pov = 13500u;
    else if (d_down && d_left) snap.pov = 22500u;
    else if (d_up && d_left) snap.pov = 31500u;
    else if (d_up) snap.pov = 0u;
    else if (d_right) snap.pov = 9000u;
    else if (d_down) snap.pov = 18000u;
    else if (d_left) snap.pov = 27000u;

    snap.buttons = 0;
    if (held & HidNpadButton_A) snap.buttons |= (1u << 0);    // PAD04=9  (X): Confirm / Ragna Melee / Interact
    if (held & HidNpadButton_B) snap.buttons |= (1u << 1);    // PAD09=10 (Z): Cancel / Jump & Dodge
    if (held & HidNpadButton_X) snap.buttons |= (1u << 2);    // PAD14=11 (V): Ougi / Special
    if (held & HidNpadButton_Y) snap.buttons |= (1u << 3);    // PAD01=12 (C): Alwen Magic / Swap
    if (held & HidNpadButton_L) snap.buttons |= (1u << 4);    // PAD15=13 (A): Hold Quick Gear/Magic / Menu Prev Tab
    if (held & HidNpadButton_R) snap.buttons |= (1u << 5);    // PAD10=14 (S): Tap Food / Hold Quick Item / Menu Next Tab
    if (held & HidNpadButton_Plus) snap.buttons |= (1u << 7); // PAD06=16 (ESC): Main Menu / Pause

    static zweinx::runtime::SwitchCameraStickLatch s_cam_latch{};
    snap.buttons |= s_cam_latch.update(
        (down & HidNpadButton_StickR) != 0,
        (held & HidNpadButton_StickR) != 0,
        rstick.x);

    if ((down & HidNpadButton_ZL) && arena != nullptr) {
        autofill_keyboard_gadgets(*arena);
    }

    std::memset(snap.key_down, 0, sizeof(snap.key_down));
    std::memset(snap.vk_down, 0, sizeof(snap.vk_down));
    if (held & HidNpadButton_ZR) {
        snap.key_down[0x1D] = true; // DIK_LCONTROL: Fast-forward dialogue/cutscene
        snap.vk_down[0x11] = true;  // VK_CONTROL
    }
    if ((held & HidNpadButton_L) && (held & HidNpadButton_R) &&
        (held & HidNpadButton_Plus) && (held & HidNpadButton_Minus)) {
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

bool dir_has_entries(const char* dir_path) {
    DIR* d = ::opendir(dir_path);
    if (!d) return false;
    bool found = false;
    while (struct dirent* ent = ::readdir(d)) {
        if (std::strcmp(ent->d_name, ".") != 0 && std::strcmp(ent->d_name, "..") != 0) {
            found = true;
            break;
        }
    }
    ::closedir(d);
    return found;
}

void copy_dir_recursive(const std::string& src_dir, const std::string& dst_dir) {
    DIR* d = ::opendir(src_dir.c_str());
    if (!d) return;
    while (struct dirent* ent = ::readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        const std::string s = (src_dir.back() == '/') ? (src_dir + ent->d_name) : (src_dir + "/" + ent->d_name);
        const std::string t = (dst_dir.back() == '/') ? (dst_dir + ent->d_name) : (dst_dir + "/" + ent->d_name);
        struct stat st{};
        if (::stat(s.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            ::mkdir(t.c_str(), 0755);
            copy_dir_recursive(s, t);
        } else if (S_ISREG(st.st_mode)) {
            std::FILE* in = std::fopen(s.c_str(), "rb");
            std::FILE* out = in ? std::fopen(t.c_str(), "wb") : nullptr;
            if (in && out) {
                uint8_t buf[16384];
                size_t n = 0;
                while ((n = std::fread(buf, 1, sizeof(buf), in)) > 0) {
                    std::fwrite(buf, 1, n, out);
                }
            }
            if (out) std::fclose(out);
            if (in) std::fclose(in);
        }
    }
    ::closedir(d);
}

} // namespace

int main(int argc, char* argv[]);

extern "C" {
alignas(16) __attribute__((used, externally_visible)) u8 __nx_exception_stack[0x8000];
__attribute__((used, externally_visible)) u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

__attribute__((used, externally_visible)) void __libnx_exception_handler(ThreadExceptionDump* ctx) {
#ifdef ZWEINX_ENABLE_DEBUG
    const u64 main_va = reinterpret_cast<u64>(&main);
    const s64 pc_rel = static_cast<s64>(ctx->pc.x - main_va);
    const s64 lr_rel = static_cast<s64>(ctx->lr.x - main_va);
    uint32_t prof_id = 0xFFFFu;
    uint32_t prof_va = 0u;
#ifdef ZWEINX_PROFILE_RECOMP
    prof_id = zweinx::runtime::prof::g_cur_id;
    if (prof_id < zweinx::runtime::prof::kMaxSlots) {
        prof_va = zweinx::runtime::prof::g_slots[prof_id].va;
    }
#endif
    char msg[512];
    std::snprintf(msg, sizeof(msg),
                  "[ZweiNX EXC] desc=0x%X esr=0x%X pc=0x%llX(main%+lld) lr=0x%llX(main%+lld) sp=0x%llX far=0x%llX prof_id=%u(sub_%08x)",
                  ctx->error_desc, ctx->esr,
                  static_cast<unsigned long long>(ctx->pc.x), static_cast<long long>(pc_rel),
                  static_cast<unsigned long long>(ctx->lr.x), static_cast<long long>(lr_rel),
                  static_cast<unsigned long long>(ctx->sp.x),
                  static_cast<unsigned long long>(ctx->far.x),
                  prof_id, prof_va);
    write_boot_log_line(msg);
#endif
    diagAbortWithResult(MAKERESULT(kZweiDiagModule, 0x400u | (ctx->error_desc & 0xffu)));
}
}

extern "C" __attribute__((used, externally_visible)) void __wrap_abort(void) {
    if (!g_in_abort_hook.exchange(true)) {
#ifdef ZWEINX_ENABLE_DEBUG
        char line[160];
        std::snprintf(line, sizeof(line), "[ZweiNX ABORT S%02u] abort() invoked", g_boot_stage.load());
        write_boot_log_line(line);
#endif
    }
    diagAbortWithResult(MAKERESULT(kZweiDiagModule, g_boot_stage.load() | 0x100u));
}

int main(int, char**) {
    std::set_terminate(on_terminate);
    std::atexit(on_atexit);

    int nxlink_fd = -1;
#ifdef ZWEINX_ENABLE_DEBUG
    const Result sock_rc = socketInitializeDefault();
    if (R_SUCCEEDED(sock_rc)) {
        nxlink_fd = nxlinkStdio();
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
#endif

    u64 total_mem = 0;
    u64 used_mem = 0;
    svcGetInfo(&total_mem, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used_mem, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    const AppletType atype = appletGetAppletType();
    const AppletOperationMode op_mode = appletGetOperationMode();
    const bool is_docked = (op_mode == AppletOperationMode_Console);
    const uint32_t out_w = is_docked ? 1920u : 1280u;
    const uint32_t out_h = is_docked ? 1080u : 720u;

    trace_stage(1, "Boot start | appletType=%d | opMode=%d (logical=1920x1080 out=%ux%u) | totalMem=%llu MiB | usedMem=%llu MiB | nxlink=%d",
                static_cast<int>(atype),
                static_cast<int>(op_mode), out_w, out_h,
                static_cast<unsigned long long>(total_mem / (1024ull * 1024ull)),
                static_cast<unsigned long long>(used_mem / (1024ull * 1024ull)),
                nxlink_fd);
    static constexpr u32 kTargetCpuHz = 1224000000u;
    static constexpr u32 kTargetGpuHandheldHz = 460800000u;
    static constexpr u32 kTargetEmcHz = 1600000000u;
    static constexpr u32 kApmCfgHandheldBoost = 0x92220007u; // Cpu1020MhzGpu460MhzEmc1600Mhz
    struct SystemClockGuard {
        bool initialized = false;
        bool apm_changed = false;
        bool cpu_clk_changed = false;
        bool gpu_clk_changed = false;
        bool emc_clk_changed = false;
        u32 orig_pcfg_norm = 0;
        u32 orig_cpu_hz = 1020000000u;
        u32 orig_gpu_hz = 307200000u;
        u32 orig_emc_hz = 1331200000u;
        AppletHookCookie hook_cookie{};
        bool hook_registered = false;
        std::atomic<bool> reapply_requested{false};
        std::atomic<bool> op_mode_changed{false};

        static void on_applet_hook(AppletHookType hook, void* param) {
            auto* self = static_cast<SystemClockGuard*>(param);
            if (!self) return;
            if (hook == AppletHookType_OnOperationMode) {
                self->op_mode_changed.store(true, std::memory_order_release);
            }
            if (hook == AppletHookType_OnFocusState ||
                hook == AppletHookType_OnResume ||
                hook == AppletHookType_OnOperationMode) {
                self->reapply_requested.store(true, std::memory_order_release);
            }
        }

        void register_hook() {
            if (!hook_registered) {
                appletHook(&hook_cookie, &SystemClockGuard::on_applet_hook, this);
                hook_registered = true;
            }
        }

        void apply_target_clocks(const char* reason) {
            ApmPerformanceMode pm = ApmPerformanceMode_Invalid;
            u32 pcfg_norm = 0, pcfg_boost = 0;
            u32 cpu_hz = 0, cpu_hz_after = 0, gpu_hz = 0, gpu_hz_after = 0, emc_hz = 0, emc_hz_after = 0;
            Result rc_apm = 0, rc_cpu = 0, rc_gpu = 0, rc_emc = 0;

            // Apply APM profile before clkrst so APM does not clobber CPU back down to 1020 MHz.
            if (R_SUCCEEDED(apmInitialize())) {
                apmGetPerformanceMode(&pm);
                apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &pcfg_norm);
                apmGetPerformanceConfiguration(ApmPerformanceMode_Boost, &pcfg_boost);
                if (!initialized) {
                    orig_pcfg_norm = pcfg_norm;
                }
                if (pm == ApmPerformanceMode_Normal && pcfg_norm != kApmCfgHandheldBoost) {
                    rc_apm = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, kApmCfgHandheldBoost);
                    if (R_SUCCEEDED(rc_apm)) apm_changed = true;
                }
                apmExit();
            }

            if (R_SUCCEEDED(clkrstInitialize())) {
                ClkrstSession s_cpu{}, s_gpu{}, s_emc{};
                if (R_SUCCEEDED(clkrstOpenSession(&s_cpu, PcvModuleId_CpuBus, 3))) {
                    clkrstGetClockRate(&s_cpu, &cpu_hz);
                    if (!initialized && cpu_hz > 0u && cpu_hz <= 1020000000u) {
                        orig_cpu_hz = cpu_hz;
                    }
                    if (cpu_hz > 0u && cpu_hz < kTargetCpuHz) {
                        rc_cpu = clkrstSetClockRate(&s_cpu, kTargetCpuHz);
                        if (R_SUCCEEDED(rc_cpu)) cpu_clk_changed = true;
                    }
                    clkrstGetClockRate(&s_cpu, &cpu_hz_after);
                    clkrstCloseSession(&s_cpu);
                }
                if (R_SUCCEEDED(clkrstOpenSession(&s_gpu, PcvModuleId_GPU, 3))) {
                    clkrstGetClockRate(&s_gpu, &gpu_hz);
                    if (!initialized && gpu_hz > 0u && gpu_hz <= 384000000u) {
                        orig_gpu_hz = gpu_hz;
                    }
                    if (pm == ApmPerformanceMode_Normal && gpu_hz > 0u && gpu_hz < kTargetGpuHandheldHz) {
                        rc_gpu = clkrstSetClockRate(&s_gpu, kTargetGpuHandheldHz);
                        if (R_SUCCEEDED(rc_gpu)) gpu_clk_changed = true;
                    }
                    clkrstGetClockRate(&s_gpu, &gpu_hz_after);
                    clkrstCloseSession(&s_gpu);
                }
                if (R_SUCCEEDED(clkrstOpenSession(&s_emc, PcvModuleId_EMC, 3))) {
                    clkrstGetClockRate(&s_emc, &emc_hz);
                    if (!initialized && emc_hz > 0u && emc_hz <= 1331200000u) {
                        orig_emc_hz = emc_hz;
                    }
                    if (emc_hz > 0u && emc_hz < kTargetEmcHz) {
                        rc_emc = clkrstSetClockRate(&s_emc, kTargetEmcHz);
                        if (R_SUCCEEDED(rc_emc)) emc_clk_changed = true;
                    }
                    clkrstGetClockRate(&s_emc, &emc_hz_after);
                    clkrstCloseSession(&s_emc);
                }
                clkrstExit();
            }
            initialized = true;
            trace_stage(10, "Clocks[%s] | pm=%d cfgNorm=0x%08X(apmRc=0x%X) cfgBoost=0x%08X cpu=%.1f->%.1fMHz(rc=0x%X) gpu=%.1f->%.1fMHz(rc=0x%X) emc=%.1f->%.1fMHz(rc=0x%X)",
                        reason, static_cast<int>(pm), pcfg_norm, static_cast<unsigned int>(rc_apm),
                        pcfg_boost,
                        static_cast<double>(cpu_hz) * 1e-6, static_cast<double>(cpu_hz_after) * 1e-6,
                        static_cast<unsigned int>(rc_cpu),
                        static_cast<double>(gpu_hz) * 1e-6, static_cast<double>(gpu_hz_after) * 1e-6,
                        static_cast<unsigned int>(rc_gpu),
                        static_cast<double>(emc_hz) * 1e-6, static_cast<double>(emc_hz_after) * 1e-6,
                        static_cast<unsigned int>(rc_emc));
        }

        ~SystemClockGuard() {
            if (hook_registered) {
                appletUnhook(&hook_cookie);
                hook_registered = false;
            }
            if ((cpu_clk_changed || gpu_clk_changed || emc_clk_changed) && R_SUCCEEDED(clkrstInitialize())) {
                if (cpu_clk_changed && orig_cpu_hz > 0u) {
                    ClkrstSession s_cpu{};
                    if (R_SUCCEEDED(clkrstOpenSession(&s_cpu, PcvModuleId_CpuBus, 3))) {
                        clkrstSetClockRate(&s_cpu, orig_cpu_hz);
                        clkrstCloseSession(&s_cpu);
                    }
                }
                if (gpu_clk_changed && orig_gpu_hz > 0u) {
                    ClkrstSession s_gpu{};
                    if (R_SUCCEEDED(clkrstOpenSession(&s_gpu, PcvModuleId_GPU, 3))) {
                        clkrstSetClockRate(&s_gpu, orig_gpu_hz);
                        clkrstCloseSession(&s_gpu);
                    }
                }
                if (emc_clk_changed && orig_emc_hz > 0u) {
                    ClkrstSession s_emc{};
                    if (R_SUCCEEDED(clkrstOpenSession(&s_emc, PcvModuleId_EMC, 3))) {
                        clkrstSetClockRate(&s_emc, orig_emc_hz);
                        clkrstCloseSession(&s_emc);
                    }
                }
                clkrstExit();
            }
            if (apm_changed && R_SUCCEEDED(apmInitialize())) {
                apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, orig_pcfg_norm);
                apmExit();
            }
        }
    } clock_guard;
    clock_guard.register_hook();
    clock_guard.apply_target_clocks("boot");

    const Result romfs_rc = romfsInit();
    trace_stage(2, "romfsInit rc=0x%08X", static_cast<unsigned int>(romfs_rc));

    if (total_mem > 0 && total_mem < 1536ull * 1024ull * 1024ull) {
        char msg[320];
        std::snprintf(msg, sizeof(msg),
                      "Insufficient RAM (%llu MiB, appletType=%d).\n"
                      "Launch hbmenu in Title Takeover mode (hold R while opening a game).",
                      static_cast<unsigned long long>(total_mem / (1024ull * 1024ull)),
                      static_cast<int>(atype));
        write_boot_log_line(msg);
        show_error_console(msg);
        if (R_SUCCEEDED(romfs_rc)) romfsExit();
#ifdef ZWEINX_ENABLE_DEBUG
        if (R_SUCCEEDED(sock_rc)) socketExit();
#endif
        g_clean_exit.store(true);
        return 0;
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    try {
        zweinx::runtime::Vfs vfs;
        const char* mounted_root = nullptr;
        if (R_SUCCEEDED(romfs_rc) && vfs.mount_directory_lazy("romfs:/") && vfs.resolve("ZWEI2PDX9.exe").has_value()) {
            mounted_root = "romfs:/";
        } else if (vfs.mount_directory_lazy("sdmc:/switch/ZweiNX") && vfs.resolve("ZWEI2PDX9.exe").has_value()) {
            mounted_root = "sdmc:/switch/ZweiNX";
        }
        trace_stage(3, "VFS lazy mount=%s", mounted_root ? mounted_root : "FAILED");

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
#ifdef ZWEINX_ENABLE_DEBUG
            if (R_SUCCEEDED(sock_rc)) socketExit();
#endif
            g_clean_exit.store(true);
            return 0;
        }

        auto exe_path = vfs.resolve("ZWEI2PDX9.exe");
        trace_stage(4, "Resolved exe=%s", exe_path ? exe_path->c_str() : "NONE");

        trace_stage(5, "Allocating %u MiB GuestArena...",
                    zweinx::runtime::GuestArena::kArenaSize / (1024u * 1024u));
        auto arena = std::make_unique<zweinx::runtime::GuestArena>();

        std::string err;
        if (!arena->load_pe32(*exe_path, err)) {
            trace_stage(6, "PE32 load failed: %s", err.c_str());
            show_error_console(("PE32 load error: " + err).c_str());
            if (R_SUCCEEDED(romfs_rc)) romfsExit();
#ifdef ZWEINX_ENABLE_DEBUG
            if (R_SUCCEEDED(sock_rc)) socketExit();
#endif
            g_clean_exit.store(true);
            return 0;
        }
        trace_stage(6, "PE32 loaded EP=0x%08X sections=%zu imports=%zu",
                    arena->entry_point_va(), arena->sections().size(), arena->imports().size());

#ifdef ZWEINX_HAS_RECOMP
        trace_stage(7, "Initializing Deko3dBackend, D3D9Hle, Win32Hle...");
        struct SaveMountGuard {
            bool mounted = false;
            ~SaveMountGuard() {
                if (mounted) {
                    fsdevCommitDevice("save");
                    fsdevUnmountDevice("save");
                }
            }
        } save_guard;

        auto deko_inner = std::make_unique<zweinx::rhi::Deko3dBackend>();
        deko_inner->set_output_resolution(out_w, out_h);
        auto* deko_raw = deko_inner.get();
        auto rhi_threaded = std::make_unique<zweinx::rhi::ThreadedRhiBackend>(std::move(deko_inner), /*worker_core_id=*/1);
        auto d3d9 = std::make_unique<zweinx::hle::D3D9Hle>(*arena, rhi_threaded.get());
        auto win32 = std::make_unique<zweinx::hle::Win32Hle>(*arena, vfs, *d3d9);
        win32->bind_imports_from_arena();
        win32->set_display_resolution(1920u, 1080u);
        win32->set_force_chinese_lang(true);
        std::string active_save_dir = "sdmc:/switch/ZweiNX/save";
        {
            auto try_fetch_uid = [](AccountServiceType svc_type, AccountUid& out_uid, Result& out_acc_rc, Result& out_uid_rc) -> bool {
                out_acc_rc = accountInitialize(svc_type);
                if (R_FAILED(out_acc_rc)) return false;
                out_uid_rc = accountGetPreselectedUser(&out_uid);
                if (R_FAILED(out_uid_rc) || !accountUidIsValid(&out_uid)) {
                    out_uid_rc = accountGetLastOpenedUser(&out_uid);
                }
                if (R_FAILED(out_uid_rc) || !accountUidIsValid(&out_uid)) {
                    s32 total = 0;
                    out_uid_rc = accountListAllUsers(&out_uid, 1, &total);
                }
                accountExit();
                return R_SUCCEEDED(out_uid_rc) && accountUidIsValid(&out_uid);
            };
            AccountUid uid{};
            Result acc_rc = 0;
            Result uid_rc = 0;
            bool has_uid = try_fetch_uid(AccountServiceType_Application, uid, acc_rc, uid_rc);
            if (!has_uid) {
                Result sys_acc_rc = 0;
                Result sys_uid_rc = 0;
                if (try_fetch_uid(AccountServiceType_System, uid, sys_acc_rc, sys_uid_rc)) {
                    has_uid = true;
                    acc_rc = sys_acc_rc;
                    uid_rc = sys_uid_rc;
                }
            }
            if (has_uid) {
                const Result sm_rc = fsdevMountSaveData("save", 0x01005a5745492000ull, uid);
                if (R_SUCCEEDED(sm_rc)) {
                    save_guard.mounted = true;
                    active_save_dir = "save:/";
                    if (!dir_has_entries("save:/") && dir_has_entries("sdmc:/switch/ZweiNX/save")) {
                        copy_dir_recursive("sdmc:/switch/ZweiNX/save", "save:/");
                        fsdevCommitDevice("save");
                        trace_stage(7, "Migrated legacy saves from sdmc:/switch/ZweiNX/save -> save:/");
                    }
                    trace_stage(7, "Mounted Switch standard user save: save:/ (nso=%d uid=%016llx%016llx)",
                                envIsNso() ? 1 : 0,
                                static_cast<unsigned long long>(uid.uid[1]),
                                static_cast<unsigned long long>(uid.uid[0]));
                } else {
                    trace_stage(7, "fsdevMountSaveData failed rc=0x%08X (nso=%d), fallback to sdmc",
                                static_cast<unsigned int>(sm_rc), envIsNso() ? 1 : 0);
                }
            } else {
                trace_stage(7, "AccountUid unavailable (accRc=0x%08X uidRc=0x%08X nso=%d), fallback to sdmc",
                            static_cast<unsigned int>(acc_rc), static_cast<unsigned int>(uid_rc), envIsNso() ? 1 : 0);
            }
        }
        win32->set_save_dir(active_save_dir);
        if (save_guard.mounted) {
            win32->set_save_commit_callback([]() {
                fsdevCommitDevice("save");
            });
        }
        const u64 clock_boot_tick = armGetSystemTick();
        const u64 tick_freq = armGetSystemTickFreq();
        int clock_settle_stage = 0;
        win32->set_input_poll_callback([&pad, &clock_guard, rhi_ptr = rhi_threaded.get(), arena_ptr = arena.get(), clock_boot_tick, tick_freq, &clock_settle_stage](zweinx::hle::InputSnapshot& snap) {
            poll_switch_pad(pad, snap, arena_ptr);
            if (clock_guard.op_mode_changed.exchange(false, std::memory_order_acq_rel)) {
                const bool docked_now = (appletGetOperationMode() == AppletOperationMode_Console);
                const uint32_t nw = docked_now ? 1920u : 1280u;
                const uint32_t nh = docked_now ? 1080u : 720u;
                rhi_ptr->enqueue_custom([nw, nh](zweinx::rhi::Backend& b) {
                    static_cast<zweinx::rhi::Deko3dBackend&>(b).set_output_resolution(nw, nh);
                });
                trace_stage(10, "OperationMode changed -> docked=%d out=%ux%u", docked_now ? 1 : 0, nw, nh);
            }
            if (clock_guard.reapply_requested.exchange(false, std::memory_order_acq_rel)) {
                clock_guard.apply_target_clocks("applet_hook");
            } else if (clock_settle_stage < 2 && tick_freq > 0u) {
                const u64 elapsed = armGetSystemTick() - clock_boot_tick;
                if (clock_settle_stage == 0 && elapsed >= tick_freq * 2ull) {
                    clock_settle_stage = 1;
                    clock_guard.apply_target_clocks("settle_2s");
                } else if (clock_settle_stage == 1 && elapsed >= tick_freq * 6ull) {
                    clock_settle_stage = 2;
                    clock_guard.apply_target_clocks("settle_6s");
                }
            }
        });

        trace_stage(8, "Registering static recompiled functions...");
        zweinx::recomp::register_all_functions(*win32);
        trace_stage(8, "Registered %zu functions | %zu IAT bindings",
                    win32->registered_function_count(), win32->bound_import_count());

        constexpr uint32_t kAudioFrames = 1024;
        constexpr uint32_t kAudioDataBytes = kAudioFrames * 4u;
        constexpr uint32_t kAudioBufBytes = 0x1000u; // libnx requires 0x1000-aligned audio buffers
        std::atomic<bool> audio_running{false};
        Thread audio_nx_thread{};
        bool audio_nx_thread_started = false;
        void* audio_raw[2] = {nullptr, nullptr};
        AudioOutBuffer audio_bufs[2]{};
        bool audio_started = false;
        struct AudioThreadArgs {
            std::atomic<bool>* running;
            AudioOutBuffer* bufs;
            zweinx::runtime::DirectSoundMixer* mixer;
        } audio_args{&audio_running, audio_bufs, &win32->audio_mixer()};
        const Result aud_rc = audoutInitialize();
        if (R_SUCCEEDED(aud_rc)) {
            audio_raw[0] = std::aligned_alloc(0x1000u, kAudioBufBytes);
            audio_raw[1] = std::aligned_alloc(0x1000u, kAudioBufBytes);
            if (audio_raw[0] && audio_raw[1] && R_SUCCEEDED(audoutStartAudioOut())) {
                audio_started = true;
                std::memset(audio_raw[0], 0, kAudioBufBytes);
                std::memset(audio_raw[1], 0, kAudioBufBytes);
                audio_bufs[0].buffer = audio_raw[0];
                audio_bufs[0].buffer_size = kAudioBufBytes;
                audio_bufs[0].data_size = kAudioDataBytes;
                audio_bufs[1].buffer = audio_raw[1];
                audio_bufs[1].buffer_size = kAudioBufBytes;
                audio_bufs[1].data_size = kAudioDataBytes;
                audio_running.store(true, std::memory_order_release);
                const Result athr_rc = threadCreate(
                    &audio_nx_thread,
                    [](void* arg) {
                        auto* a = static_cast<AudioThreadArgs*>(arg);
                        a->mixer->mix_interleaved_s16(static_cast<int16_t*>(a->bufs[0].buffer), kAudioFrames, 48000u);
                        a->mixer->mix_interleaved_s16(static_cast<int16_t*>(a->bufs[1].buffer), kAudioFrames, 48000u);
                        audoutAppendAudioOutBuffer(&a->bufs[0]);
                        audoutAppendAudioOutBuffer(&a->bufs[1]);
                        while (a->running->load(std::memory_order_acquire)) {
                            AudioOutBuffer* released = nullptr;
                            u32 released_count = 0;
                            if (R_SUCCEEDED(audoutWaitPlayFinish(&released, &released_count, 50000000ull)) && released) {
                                if (!a->running->load(std::memory_order_acquire)) break;
                                a->mixer->mix_interleaved_s16(static_cast<int16_t*>(released->buffer), kAudioFrames, 48000u);
                                audoutAppendAudioOutBuffer(released);
                            }
                        }
                    },
                    &audio_args, nullptr, 0x40000u, 0x2Au, /*core_id=*/2);
                if (R_SUCCEEDED(athr_rc)) {
                    threadStart(&audio_nx_thread);
                    audio_nx_thread_started = true;
                    trace_stage(8, "audout 48kHz stereo thread pinned to Core 2");
                } else {
                    audio_running.store(false, std::memory_order_release);
                    trace_stage(8, "audout threadCreate(Core 2) failed rc=0x%08X", static_cast<unsigned int>(athr_rc));
                }
            } else {
                std::free(audio_raw[0]);
                std::free(audio_raw[1]);
                audio_raw[0] = audio_raw[1] = nullptr;
                trace_stage(8, "audout start skipped rc=0x%08X", static_cast<unsigned int>(aud_rc));
            }
        } else {
            trace_stage(8, "audout init skipped rc=0x%08X", static_cast<unsigned int>(aud_rc));
        }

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
        clock_guard.apply_target_clocks("pre_ep");
        trace_stage(9, "Entering ZWEI2PDX9 EP=0x%08X (Core 0 game | Core 1 Deko3D | Core 2 audio)", arena->entry_point_va());
        struct EpThreadArgs {
            zweinx::hle::Win32Hle* win32;
            zweinx::runtime::GuestCtx* ctx;
            uint32_t ep_va;
        } ep_args{win32.get(), &ctx, arena->entry_point_va()};
        Thread ep_thread{};
        const Result thr_rc = threadCreate(
            &ep_thread,
            [](void* arg) {
                auto* a = static_cast<EpThreadArgs*>(arg);
                a->win32->dispatch_indirect(*a->ctx, a->ep_va);
            },
            &ep_args, nullptr, 0x400000u, 0x2Cu, /*core_id=*/0);
        if (R_SUCCEEDED(thr_rc)) {
            threadStart(&ep_thread);
            threadWaitForExit(&ep_thread);
            threadClose(&ep_thread);
        } else {
            trace_stage(9, "threadCreate(4MiB) failed rc=0x%08X, running on main thread", static_cast<unsigned int>(thr_rc));
            win32->dispatch_indirect(ctx, arena->entry_point_va());
        }

        rhi_threaded->flush();
        const bool shaders_ok = deko_raw->default_shaders_loaded();
        const uint32_t tex_used_mb = deko_raw->tex_pool_used_bytes() / (1024u * 1024u);
        trace_stage(11, "Returned from EP | halted=%d exit=0x%X presents=%u draws=%u tex=%u shaders=%d",
                    ctx.halted ? 1 : 0, ctx.exit_code,
                    d3d9->present_count(), d3d9->draw_call_count(), d3d9->created_textures(),
                    shaders_ok ? 1 : 0);

        audio_running.store(false, std::memory_order_release);
        if (audio_started) {
            audoutStopAudioOut();
        }
        if (audio_nx_thread_started) {
            threadWaitForExit(&audio_nx_thread);
            threadClose(&audio_nx_thread);
        }
        std::free(audio_raw[0]);
        std::free(audio_raw[1]);
        if (R_SUCCEEDED(aud_rc)) {
            audoutExit();
        }
        rhi_threaded->shutdown();
        trace_stage(12, "Deko3dBackend shutdown complete");

        const uint32_t heap_used_mb = arena->heap_used_bytes() / (1024u * 1024u);
        char summary[512];
        std::snprintf(summary, sizeof(summary),
                      "ZWEI2PDX9 exited.\n"
                      "Halted=%d exit=0x%X | VFS=%zu | ShadersOK=%d | Heap=%u MiB | TexPool=%u MiB\n"
                      "IAT=%llu | Presents=%u | Draws=%u | Textures=%u\n"
                      "UnhandledIAT=%zu | MissedIndirect=%zu | UnhandledD3D9=%zu",
                      ctx.halted ? 1 : 0, ctx.exit_code, vfs.indexed_file_count(),
                      shaders_ok ? 1 : 0, heap_used_mb, tex_used_mb,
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
#ifdef ZWEINX_ENABLE_DEBUG
    if (R_SUCCEEDED(sock_rc)) socketExit();
#endif
    g_clean_exit.store(true);
    return 0;
}
