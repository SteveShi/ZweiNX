#include "hle/d3d9_hle.hpp"
#include "hle/win32_hle.hpp"
#include "recomp_funcs.hpp"
#include "rhi/rhi_gl.hpp"
#include "runtime/guest_arena.hpp"
#include "runtime/guest_cpu.hpp"
#include "runtime/vfs.hpp"

#include <SDL.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <game_dir> [--headless] [--max-frames N] [--dump-ppm out.ppm] [--trace-iat]\n", argv[0]);
        return 1;
    }

    const std::string game_dir = argv[1];
    bool headless = false;
    bool trace_iat = false;
    bool sim_input = false;
    uint32_t max_frames = 0;
    uint64_t max_iat = 0;
    std::string dump_ppm;
    std::string dump_seq_dir;
    uint32_t dump_seq_start = 0;
    uint32_t dump_seq_count = 0;

    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--headless") == 0) headless = true;
        else if (std::strcmp(argv[i], "--trace-iat") == 0) trace_iat = true;
        else if (std::strcmp(argv[i], "--sim-input") == 0) sim_input = true;
        else if (std::strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc) max_frames = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--max-iat") == 0 && i + 1 < argc) max_iat = std::strtoull(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--dump-ppm") == 0 && i + 1 < argc) dump_ppm = argv[++i];
        else if (std::strcmp(argv[i], "--dump-seq") == 0 && i + 3 < argc) {
            dump_seq_dir = argv[++i];
            dump_seq_start = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
            dump_seq_count = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
    }

    zweinx::runtime::Vfs vfs;
    if (!vfs.mount_directory(game_dir)) {
        std::fprintf(stderr, "Failed to mount VFS: %s\n", game_dir.c_str());
        return 1;
    }
    auto exe_path = vfs.resolve("ZWEI2PDX9.exe");
    if (!exe_path) {
        std::fprintf(stderr, "ZWEI2PDX9.exe not found in %s\n", game_dir.c_str());
        return 1;
    }

    zweinx::runtime::GuestArena arena;
    std::string err;
    if (!arena.load_pe32(*exe_path, err)) {
        std::fprintf(stderr, "PE32 load failed: %s\n", err.c_str());
        return 1;
    }

    zweinx::rhi::GlBackend gl(headless);
    zweinx::hle::D3D9Hle d3d9(arena, &gl);
    zweinx::hle::Win32Hle win32(arena, vfs, d3d9);
    win32.bind_imports_from_arena();
    win32.set_force_chinese_lang(true);
    win32.set_max_present_frames(max_frames);
    win32.set_virtual_frame_clock(headless);
    win32.set_max_iat_calls(max_iat);
    win32.set_trace_imports(trace_iat);
    zweinx::recomp::register_all_functions(win32);

    zweinx::runtime::GuestCtx ctx{};
    ctx.esp = zweinx::runtime::GuestArena::kStackTop;
    ctx.ebp = ctx.esp;
    ctx.fs_base = zweinx::runtime::GuestArena::kTebBase;

    SDL_AudioDeviceID audio_dev = 0;
    if (!headless && SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
        SDL_AudioSpec want{}, have{};
        want.freq = 44100;
        want.format = AUDIO_S16LSB;
        want.channels = 2;
        want.samples = 1024;
        want.userdata = &win32.audio_mixer();
        want.callback = [](void* ud, Uint8* stream, int len) {
            auto* mixer = static_cast<zweinx::runtime::DirectSoundMixer*>(ud);
            mixer->mix_interleaved_s16(reinterpret_cast<int16_t*>(stream),
                                       static_cast<uint32_t>(len) / 4u, 44100u);
        };
        audio_dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (audio_dev != 0) SDL_PauseAudioDevice(audio_dev, 0);
    }

    int32_t audio_peak = 0;
    uint64_t audio_nonzero_frames = 0;
    uint64_t audio_total_frames = 0;

    win32.set_input_poll_callback([&d3d9, &gl, &arena, &ctx, &win32, sim_input, headless,
                                   &dump_seq_dir, dump_seq_start, dump_seq_count,
                                   &audio_peak, &audio_nonzero_frames, &audio_total_frames](zweinx::hle::InputSnapshot& snap) {
        if (headless) {
            int16_t mix_buf[735 * 2];
            win32.audio_mixer().mix_interleaved_s16(mix_buf, 735u, 44100u);
            bool any_nz = false;
            for (int16_t s : mix_buf) {
                const int32_t v = s < 0 ? -static_cast<int32_t>(s) : static_cast<int32_t>(s);
                if (v > audio_peak) audio_peak = v;
                if (v > 8) any_nz = true;
            }
            ++audio_total_frames;
            if (any_nz) ++audio_nonzero_frames;
        }
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) snap.quit_requested = true;
            if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_ESCAPE) snap.quit_requested = true;
        }
        if (sim_input) {
            snap.stick_x = 0.0f;
            snap.stick_y = 0.0f;
            snap.pov = 0xFFFFu;
            snap.buttons = 0;
            std::memset(snap.key_down, 0, sizeof(snap.key_down));
            std::memset(snap.vk_down, 0, sizeof(snap.vk_down));
            const uint32_t f = d3d9.present_count();
            static uint32_t last_dumped_f = 999999u;
            if (!dump_seq_dir.empty() && f >= dump_seq_start && f < dump_seq_start + dump_seq_count && f != last_dumped_f) {
                last_dumped_f = f;
                uint8_t* m = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
                const std::string p = dump_seq_dir + "/seq_f" + std::to_string(f) + ".ppm";
                gl.save_framebuffer_ppm(p);
                std::printf("[SEQ f=%u] tickA=%u/%u tickB=%u/%u draws=%u cam=(%.2f,%.2f,%.2f) look=(%.2f,%.2f,%.2f) act0=(%.2f,%.2f,%.2f)\n",
                            f,
                            zweinx::runtime::mem_r32(m, 0x2d8b734u), zweinx::runtime::mem_r32(m, 0x36261a0u),
                            zweinx::runtime::mem_r32(m, 0x2d8b738u), zweinx::runtime::mem_r32(m, 0x36261a4u),
                            d3d9.draw_call_count(),
                            zweinx::runtime::mem_rf32(m, 0x2d036b8u), zweinx::runtime::mem_rf32(m, 0x2d036bcu), zweinx::runtime::mem_rf32(m, 0x2d036c0u),
                            zweinx::runtime::mem_rf32(m, 0x2d036c8u), zweinx::runtime::mem_rf32(m, 0x2d036ccu), zweinx::runtime::mem_rf32(m, 0x2d036d0u),
                            zweinx::runtime::mem_rf32(m, 0x34a24dcu), zweinx::runtime::mem_rf32(m, 0x34a24e0u), zweinx::runtime::mem_rf32(m, 0x34a24e4u));
                std::fflush(stdout);
            }
            static uint32_t last_cam_f = 999999u;
            static float prev_cx = 0.0f, prev_cy = 0.0f, prev_cz = 0.0f;
            if (!dump_seq_dir.empty() && f != last_cam_f && f >= 5180 && f <= 5450) {
                last_cam_f = f;
                uint8_t* m = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
                const float cx = zweinx::runtime::mem_rf32(m, 0x2d036b8u);
                const float cy = zweinx::runtime::mem_rf32(m, 0x2d036bcu);
                const float cz = zweinx::runtime::mem_rf32(m, 0x2d036c0u);
                const float tx = zweinx::runtime::mem_rf32(m, 0x678c20u);
                const float ty = zweinx::runtime::mem_rf32(m, 0x678c24u);
                const float tz = zweinx::runtime::mem_rf32(m, 0x678c28u);
                const float lx = zweinx::runtime::mem_rf32(m, 0x2d036c8u);
                const float ly = zweinx::runtime::mem_rf32(m, 0x2d036ccu);
                const float lz = zweinx::runtime::mem_rf32(m, 0x2d036d0u);
                const float dc = std::abs(cx - prev_cx) + std::abs(cy - prev_cy) + std::abs(cz - prev_cz);
                if (dc > 5.0f || (f >= 5205 && f <= 5235) || (f >= 5400 && f <= 5430)) {
                    std::printf("[CAM f=%u] dc=%.1f cam=(%.1f,%.1f,%.1f) tgt=(%.1f,%.1f,%.1f) look=(%.1f,%.1f,%.1f) tA=%u\n",
                                f, dc, cx, cy, cz, tx, ty, tz, lx, ly, lz,
                                zweinx::runtime::mem_r32(m, 0x2d8b734u));
                }
                prev_cx = cx; prev_cy = cy; prev_cz = cz;
            }
            if (f >= 910 && f <= 916) {
                snap.stick_y = -1.0f;
                snap.pov = 0u;
            }
            if ((f >= 935 && f <= 941) || (f >= 1350 && f <= 1355) || (f >= 1550 && f <= 1555) ||
                (f >= 1750 && f <= 1755) || (f >= 1950 && f <= 1955) ||
                (f >= 2200 && f < 6800 && (f % 150u) >= 10u && (f % 150u) <= 15u)) {
                snap.buttons = 1u; // Button 0 = Confirm
            }
            static uint32_t last_log_f = 999999u;
            if ((f == 1 || f == 100 || f == 500 || f == 900 || f == 913 || f == 938 || (f >= 1000 && (f % 500u) == 0u)) && f != last_log_f) {
                last_log_f = f;
                uint8_t* m = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
                std::printf("[SIM f=%u] esp=0x%08X padMask=0x%X cur=(%d,%d) draws=%u tex=%u heap=%.2f MiB noavi=%u\n",
                            f, ctx.esp,
                            zweinx::runtime::mem_r32(m, 0x2db1900u),
                            static_cast<int32_t>(zweinx::runtime::mem_r32(m, 0x2db182cu)),
                            static_cast<int32_t>(zweinx::runtime::mem_r32(m, 0x2db1830u)),
                            d3d9.draw_call_count(), d3d9.created_textures(),
                            static_cast<double>(arena.heap_used_bytes()) / (1024.0 * 1024.0),
                            zweinx::runtime::mem_r32(m, 0x36260dcu));
                std::fflush(stdout);
            }
        }
    });

    std::printf("[ZweiNX Desktop] Loaded PE32 EP=0x%08X | %zu functions | %zu IAT bindings | VFS=%zu files\n",
                arena.entry_point_va(), win32.registered_function_count(),
                win32.bound_import_count(), vfs.indexed_file_count());

    // Initialize minimal Win32 TEB at fs_base (SEH sentinel + self-pointer + TID).
    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x00u, 0xffffffffu);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x04u, zweinx::runtime::GuestArena::kStackTop);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x08u, zweinx::runtime::GuestArena::kHeapLimit);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x18u, ctx.fs_base);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x24u, 1u);

    // Quick math check: test lifted CRT trig functions (float & double) across [-20, 20].
    if (!dump_seq_dir.empty()) {
        auto run_f = [&](uint32_t va, float x) -> float {
            zweinx::runtime::GuestCtx tc = ctx;
            tc.esp = zweinx::runtime::GuestArena::kStackTop - 0x4000u;
            tc.xmm[0] = {};
            tc.xmm[0].f32[0] = x;
            zweinx::runtime::push32(&tc, mem, 0xdeadbeefu);
            win32.dispatch_indirect(tc, va);
            return tc.xmm[0].f32[0];
        };
        auto run_d = [&](uint32_t va, double x) -> double {
            zweinx::runtime::GuestCtx tc = ctx;
            tc.esp = zweinx::runtime::GuestArena::kStackTop - 0x4000u;
            tc.xmm[0] = {};
            tc.xmm[0].f64[0] = x;
            zweinx::runtime::push32(&tc, mem, 0xdeadbeefu);
            win32.dispatch_indirect(tc, va);
            return tc.xmm[0].f64[0];
        };
        double max_sinf = 0, max_cosf = 0, max_tanf = 0, max_acosf = 0, max_atanf = 0, max_cosd = 0, max_sind = 0;
        double max_sc_sin = 0, max_sc_cos = 0, max_scf_sin = 0, max_scf_cos = 0, max_atan2f = 0;
        for (int i = -2000; i <= 2000; ++i) {
            const float x = static_cast<float>(i) * 0.01f;
            const double xd = static_cast<double>(i) * 0.01;
            max_sinf = std::max(max_sinf, std::fabs(double(run_f(0x0055ce80u, x)) - std::sin(double(x))));
            max_cosf = std::max(max_cosf, std::fabs(double(run_f(0x0055d040u, x)) - std::cos(double(x))));
            if (std::fabs(std::cos(double(x))) > 0.1)
                max_tanf = std::max(max_tanf, std::fabs(double(run_f(0x0055d200u, x)) - std::tan(double(x))));
            max_atanf = std::max(max_atanf, std::fabs(double(run_f(0x0055d6f0u, x)) - std::atan(double(x))));
            if (i >= -99 && i <= 99)
                max_acosf = std::max(max_acosf, std::fabs(double(run_f(0x0055d4c0u, x)) - std::acos(double(x))));
            max_cosd = std::max(max_cosd, std::fabs(run_d(0x0055d910u, xd) - std::cos(xd)));
            max_sind = std::max(max_sind, std::fabs(run_d(0x0055dae0u, xd) - std::sin(xd)));
            {
                zweinx::runtime::GuestCtx tc = ctx;
                tc.esp = zweinx::runtime::GuestArena::kStackTop - 0x4000u;
                tc.xmm[0] = {}; tc.xmm[0].f64[0] = xd;
                zweinx::runtime::push32(&tc, mem, 0xdeadbeefu);
                win32.dispatch_indirect(tc, 0x0055cac0u);
                max_sc_sin = std::max(max_sc_sin, std::fabs(tc.xmm[0].f64[0] - std::sin(xd)));
                max_sc_cos = std::max(max_sc_cos, std::fabs(tc.xmm[1].f64[0] - std::cos(xd)));
            }
            {
                zweinx::runtime::GuestCtx tc = ctx;
                tc.esp = zweinx::runtime::GuestArena::kStackTop - 0x4000u;
                tc.xmm[0] = {}; tc.xmm[0].f32[0] = x;
                zweinx::runtime::push32(&tc, mem, 0xdeadbeefu);
                win32.dispatch_indirect(tc, 0x0055ccb0u);
                max_scf_sin = std::max(max_scf_sin, std::fabs(double(tc.xmm[0].f32[0]) - std::sin(double(x))));
                max_scf_cos = std::max(max_scf_cos, std::fabs(double(tc.xmm[1].f32[0]) - std::cos(double(x))));
            }
            if (i % 10 == 0 && i != 0) {
                zweinx::runtime::GuestCtx tc = ctx;
                tc.esp = zweinx::runtime::GuestArena::kStackTop - 0x4000u;
                tc.xmm[0] = {}; tc.xmm[0].f32[0] = x;
                tc.xmm[1] = {}; tc.xmm[1].f32[0] = -1.73f;
                zweinx::runtime::push32(&tc, mem, 0xdeadbeefu);
                win32.dispatch_indirect(tc, 0x0055bea0u);
                max_atan2f = std::max(max_atan2f, std::fabs(double(tc.xmm[0].f32[0]) - std::atan2(double(x), -1.73)));
            }
        }
        std::printf("[MATH CHECK] sinf=%.3g cosf=%.3g tanf=%.3g acosf=%.3g atanf=%.3g atan2f=%.3g | cosd=%.3g sind=%.3g | sincos=(%.3g,%.3g) sincosf=(%.3g,%.3g)\n",
                    max_sinf, max_cosf, max_tanf, max_acosf, max_atanf, max_atan2f,
                    max_cosd, max_sind, max_sc_sin, max_sc_cos, max_scf_sin, max_scf_cos);
        std::fflush(stdout);
    }

    zweinx::runtime::push32(&ctx, mem, 0xdeadbeefu);
    win32.dispatch_indirect(ctx, arena.entry_point_va());

    std::printf("[ZweiNX Desktop] Halted=%d exit_code=0x%X | IAT calls=%llu | Presents=%u | Draws=%u | Textures=%u\n",
                ctx.halted ? 1 : 0, ctx.exit_code,
                static_cast<unsigned long long>(win32.import_call_count()),
                d3d9.present_count(), d3d9.draw_call_count(), d3d9.created_textures());
    if (headless) {
        std::printf("[ZweiNX Audio] Peak=%d/32767 | NonZeroFrames=%llu/%llu\n",
                    audio_peak,
                    static_cast<unsigned long long>(audio_nonzero_frames),
                    static_cast<unsigned long long>(audio_total_frames));
    }

    if (!win32.unhandled_imports().empty()) {
        std::printf("Unhandled imports (%zu):", win32.unhandled_imports().size());
        for (const auto& s : win32.unhandled_imports()) std::printf(" %s", s.c_str());
        std::printf("\n");
    }
    if (!win32.missed_indirect_targets().empty()) {
        std::printf("Missed indirect targets (%zu):", win32.missed_indirect_targets().size());
        size_t shown = 0;
        for (uint32_t va : win32.missed_indirect_targets()) {
            std::printf(" 0x%08X", va);
            if (++shown >= 20) break;
        }
        std::printf("\n");
    }
    if (!d3d9.unhandled_device_slots().empty()) {
        std::printf("Unhandled D3D9 Device slots (%zu):", d3d9.unhandled_device_slots().size());
        for (uint32_t sl : d3d9.unhandled_device_slots()) std::printf(" %u", sl);
        std::printf("\n");
    }

    if (audio_dev != 0) SDL_CloseAudioDevice(audio_dev);

    if (!dump_ppm.empty() && d3d9.present_count() > 0) {
        if (gl.save_framebuffer_ppm(dump_ppm)) {
            std::printf("Saved framebuffer to %s\n", dump_ppm.c_str());
        }
    }
    return 0;
}
