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
    uint32_t max_frames = 0;
    uint64_t max_iat = 0;
    std::string dump_ppm;

    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--headless") == 0) headless = true;
        else if (std::strcmp(argv[i], "--trace-iat") == 0) trace_iat = true;
        else if (std::strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc) max_frames = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--max-iat") == 0 && i + 1 < argc) max_iat = std::strtoull(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--dump-ppm") == 0 && i + 1 < argc) dump_ppm = argv[++i];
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

    win32.set_input_poll_callback([](zweinx::hle::InputSnapshot& snap) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) snap.quit_requested = true;
            if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_ESCAPE) snap.quit_requested = true;
        }
    });

    std::printf("[ZweiNX Desktop] Loaded PE32 EP=0x%08X | %zu functions | %zu IAT bindings | VFS=%zu files\n",
                arena.entry_point_va(), win32.registered_function_count(),
                win32.bound_import_count(), vfs.indexed_file_count());

    zweinx::runtime::GuestCtx ctx{};
    ctx.esp = zweinx::runtime::GuestArena::kStackTop;
    ctx.ebp = ctx.esp;
    ctx.fs_base = zweinx::runtime::GuestArena::kTebBase;

    // Initialize minimal Win32 TEB at fs_base (SEH sentinel + self-pointer + TID).
    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x00u, 0xffffffffu);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x04u, zweinx::runtime::GuestArena::kStackTop);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x08u, zweinx::runtime::GuestArena::kHeapLimit);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x18u, ctx.fs_base);
    zweinx::runtime::mem_w32(mem, ctx.fs_base + 0x24u, 1u);

    zweinx::runtime::push32(&ctx, mem, 0xdeadbeefu);
    win32.dispatch_indirect(ctx, arena.entry_point_va());

    std::printf("[ZweiNX Desktop] Halted=%d exit_code=0x%X | IAT calls=%llu | Presents=%u | Draws=%u | Textures=%u\n",
                ctx.halted ? 1 : 0, ctx.exit_code,
                static_cast<unsigned long long>(win32.import_call_count()),
                d3d9.present_count(), d3d9.draw_call_count(), d3d9.created_textures());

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

    if (!dump_ppm.empty() && d3d9.present_count() > 0) {
        if (gl.save_framebuffer_ppm(dump_ppm)) {
            std::printf("Saved framebuffer to %s\n", dump_ppm.c_str());
        }
    }
    return 0;
}
