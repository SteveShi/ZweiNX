#include "hle/d3d9_hle.hpp"
#include "hle/win32_hle.hpp"
#include "packs/packs.hpp"
#include "rhi/rhi_gl.hpp"
#include "runtime/guest_arena.hpp"
#include "runtime/guest_cpu.hpp"
#include "runtime/vfs.hpp"

#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

uint32_t write_guest_cstr(zweinx::runtime::GuestArena& arena, const std::string& s) {
    const uint32_t va = arena.guest_heap_alloc(static_cast<uint32_t>(s.size() + 1), 4);
    std::memcpy(arena.ptr(va), s.c_str(), s.size() + 1);
    return va;
}

void call_com(zweinx::runtime::GuestArena& arena, zweinx::runtime::GuestCtx& ctx,
              zweinx::hle::Win32Hle& hle, uint32_t obj_va, uint32_t slot,
              const std::vector<uint32_t>& extra_args) {
    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
    for (auto it = extra_args.rbegin(); it != extra_args.rend(); ++it) {
        zweinx::runtime::push32(&ctx, mem, *it);
    }
    zweinx::runtime::push32(&ctx, mem, obj_va);
    zweinx::runtime::push32(&ctx, mem, 0x00401000u); // return address
    const uint32_t vt_va = zweinx::runtime::mem_r32(mem, obj_va);
    const uint32_t fn_va = zweinx::runtime::mem_r32(mem, vt_va + slot * 4u);
    hle.dispatch_indirect(ctx, fn_va);
}

uint32_t find_import_va(const zweinx::runtime::GuestArena& arena, const std::string& func) {
    for (const auto& imp : arena.imports()) {
        if (imp.func_name == func) {
            return imp.iat_va;
        }
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <path-to-Zwei-The-Ilvard-Insurrection> [out.ppm]\n";
        return 1;
    }
    const std::string game_dir = argv[1];
    const std::string out_ppm = argc >= 3 ? argv[2] : "/tmp/zweinx_phase2_render.ppm";

    zweinx::runtime::Vfs vfs;
    assert(vfs.mount_directory(game_dir));

    zweinx::runtime::GuestArena arena;
    std::string err;
    assert(arena.load_pe32(*vfs.resolve("ZWEI2PDX9.exe"), err));

    zweinx::rhi::GlBackend gl_rhi(/*hidden_window=*/true);
    zweinx::hle::D3D9Hle d3d9(arena, &gl_rhi);
    zweinx::hle::Win32Hle win32(arena, vfs, d3d9);
    win32.bind_imports_from_arena();
    win32.set_force_chinese_lang(true);
    assert(win32.bound_import_count() >= 30);

    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
    zweinx::runtime::GuestCtx ctx{};
    ctx.esp = arena.guest_heap_alloc(64u * 1024u, 16) + 60u * 1024u;

    // 1. Test Win32Hle GetPrivateProfileIntA -> GAMELANG=1 override & GetACP -> 936
    {
        const uint32_t iat = find_import_va(arena, "GetPrivateProfileIntA");
        assert(iat != 0);
        const uint32_t s_sec = write_guest_cstr(arena, "CONFIG");
        const uint32_t s_key = write_guest_cstr(arena, "GAMELANG");
        const uint32_t s_file = write_guest_cstr(arena, "bin\\Zwei2.def");
        zweinx::runtime::push32(&ctx, mem, s_file);
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, s_key);
        zweinx::runtime::push32(&ctx, mem, s_sec);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, iat);
        assert(ctx.eax == 1);
        std::cout << "[PASS] Win32Hle GetPrivateProfileIntA(GAMELANG) = " << ctx.eax << " (Simplified Chinese)\n";
    }

    // 2. Test Win32Hle CreateFileA / GetFileSize / ReadFile / CloseHandle on real ddfont8s.dat
    {
        const uint32_t s_font = write_guest_cstr(arena, "SYS\\ddfont8s.dat");
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, 0x80);
        zweinx::runtime::push32(&ctx, mem, 3);
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, 1);
        zweinx::runtime::push32(&ctx, mem, 0x80000000u);
        zweinx::runtime::push32(&ctx, mem, s_font);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "CreateFileA"));
        const uint32_t hfile = ctx.eax;
        assert(hfile != 0xffffffffu);

        // ZWEI2PDX9.exe uses SetFilePointer(FILE_END) + SetFilePointer(FILE_BEGIN) to query file size.
        zweinx::runtime::push32(&ctx, mem, 2); // FILE_END
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, hfile);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "SetFilePointer"));
        const uint32_t fsz = ctx.eax;
        assert(fsz == 2167056u);

        zweinx::runtime::push32(&ctx, mem, 0); // FILE_BEGIN
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, hfile);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "SetFilePointer"));
        assert(ctx.eax == 0);

        const uint32_t dst_va = arena.guest_heap_alloc(256, 16);
        const uint32_t out_n_va = arena.guest_heap_alloc(4, 4);
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, out_n_va);
        zweinx::runtime::push32(&ctx, mem, 256);
        zweinx::runtime::push32(&ctx, mem, dst_va);
        zweinx::runtime::push32(&ctx, mem, hfile);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "ReadFile"));
        assert(ctx.eax == 1 && zweinx::runtime::mem_r32(mem, out_n_va) == 256);

        zweinx::runtime::push32(&ctx, mem, hfile);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "CloseHandle"));
        std::cout << "[PASS] Win32Hle VFS file I/O verified on ddfont8s.dat (" << fsz << " bytes)\n";
    }

    // 3. Test Win32Hle LoadLibraryA("packs.dll") + GetProcAddress("ExecUnpack")
    {
        const uint32_t s_dll = write_guest_cstr(arena, "./bin/packs.dll");
        zweinx::runtime::push32(&ctx, mem, s_dll);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "LoadLibraryA"));
        const uint32_t hmod = ctx.eax;
        assert(hmod != 0);

        const uint32_t s_fn = write_guest_cstr(arena, "ExecUnpack");
        zweinx::runtime::push32(&ctx, mem, s_fn);
        zweinx::runtime::push32(&ctx, mem, hmod);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "GetProcAddress"));
        assert(ctx.eax >= zweinx::hle::Win32Hle::kPacksStubBase);
        std::cout << "[PASS] Win32Hle resolved packs.dll!ExecUnpack -> 0x" << std::hex << ctx.eax << std::dec << "\n";
    }

    // 4. Full Guest COM D3D9 -> OpenGL 3.3 render pipeline using real decoded obx0300.iti texture!
    zweinx::packs::ItiImage iti;
    assert(zweinx::packs::bmp_load_iti(*vfs.resolve("chr\\obx0300.iti"), iti, false));
    assert(iti.width == 256 && iti.height == 256);

    // Direct3DCreate9(32)
    zweinx::runtime::push32(&ctx, mem, 32);
    zweinx::runtime::push32(&ctx, mem, 0x00401000u);
    win32.dispatch_import(ctx, find_import_va(arena, "Direct3DCreate9"));
    const uint32_t d3d9_va = ctx.eax;
    assert(d3d9_va != 0);

    // IDirect3D9::CreateDevice (slot 16) at 512x512
    const uint32_t pp_va = arena.guest_heap_alloc(64, 16);
    zweinx::runtime::mem_w32(mem, pp_va + 0, 512);
    zweinx::runtime::mem_w32(mem, pp_va + 4, 512);
    const uint32_t dev_ptr_va = arena.guest_heap_alloc(4, 4);
    call_com(arena, ctx, win32, d3d9_va, 16, {0, 1, 0, 0x40, pp_va, dev_ptr_va});
    assert(ctx.eax == 0);
    const uint32_t dev_va = zweinx::runtime::mem_r32(mem, dev_ptr_va);
    assert(dev_va != 0);

    // CreateTexture(256, 256) (slot 23) + LockRect (19) + upload real obx0300.iti RGBA + UnlockRect (20)
    const uint32_t tex_ptr_va = arena.guest_heap_alloc(4, 4);
    call_com(arena, ctx, win32, dev_va, 23, {256, 256, 1, 0, 21, 1, tex_ptr_va, 0});
    const uint32_t tex_va = zweinx::runtime::mem_r32(mem, tex_ptr_va);
    assert(tex_va != 0);

    const uint32_t locked_va = arena.guest_heap_alloc(8, 4);
    call_com(arena, ctx, win32, tex_va, 19, {0, locked_va, 0, 0});
    const uint32_t tex_bits_va = zweinx::runtime::mem_r32(mem, locked_va + 4);
    uint8_t* dst_rgba = arena.ptr(tex_bits_va);
    for (size_t i = 0; i < 256u * 256u; ++i) {
        dst_rgba[i * 4 + 0] = iti.rgb[i * 3 + 0];
        dst_rgba[i * 4 + 1] = iti.rgb[i * 3 + 1];
        dst_rgba[i * 4 + 2] = iti.rgb[i * 3 + 2];
        dst_rgba[i * 4 + 3] = 255;
    }
    call_com(arena, ctx, win32, tex_va, 20, {0});

    // CreateVertexBuffer (slot 26) & CreateIndexBuffer (slot 27) for fullscreen textured quad
    const uint32_t vb_ptr_va = arena.guest_heap_alloc(4, 4);
    call_com(arena, ctx, win32, dev_va, 26, {4 * 20, 0, 0, 1, vb_ptr_va, 0});
    const uint32_t vb_va = zweinx::runtime::mem_r32(mem, vb_ptr_va);

    const uint32_t ppb_va = arena.guest_heap_alloc(4, 4);
    call_com(arena, ctx, win32, vb_va, 11, {0, 0, ppb_va, 0});
    const float quad_verts[20] = {
        -0.85f, -0.85f, 0.0f, 0.0f, 1.0f,
         0.85f, -0.85f, 0.0f, 1.0f, 1.0f,
         0.85f,  0.85f, 0.0f, 1.0f, 0.0f,
        -0.85f,  0.85f, 0.0f, 0.0f, 0.0f,
    };
    std::memcpy(arena.ptr(zweinx::runtime::mem_r32(mem, ppb_va)), quad_verts, sizeof(quad_verts));
    call_com(arena, ctx, win32, vb_va, 12, {});

    const uint32_t ib_ptr_va = arena.guest_heap_alloc(4, 4);
    call_com(arena, ctx, win32, dev_va, 27, {6 * 2, 0, 101, 1, ib_ptr_va, 0});
    const uint32_t ib_va = zweinx::runtime::mem_r32(mem, ib_ptr_va);
    call_com(arena, ctx, win32, ib_va, 11, {0, 0, ppb_va, 0});
    const uint16_t quad_idx[6] = {0, 1, 2, 0, 2, 3};
    std::memcpy(arena.ptr(zweinx::runtime::mem_r32(mem, ppb_va)), quad_idx, sizeof(quad_idx));
    call_com(arena, ctx, win32, ib_va, 12, {});

    // BeginScene (41) -> Clear (43) -> SetRenderState(CULLMODE=NONE) -> SetTexture (65) -> SetStreamSource (100) -> SetIndices (104) -> DrawIndexedPrimitive (82) -> EndScene (42) -> Present (17)
    call_com(arena, ctx, win32, dev_va, 41, {});
    call_com(arena, ctx, win32, dev_va, 57, {22, 1}); // D3DRS_CULLMODE = D3DCULL_NONE
    call_com(arena, ctx, win32, dev_va, 43, {0, 0, 3, 0xFF1A2844u, 0x3f800000u, 0});
    call_com(arena, ctx, win32, dev_va, 65, {0, tex_va});
    call_com(arena, ctx, win32, dev_va, 100, {0, vb_va, 0, 20});
    call_com(arena, ctx, win32, dev_va, 104, {ib_va});
    call_com(arena, ctx, win32, dev_va, 82, {4, 0, 0, 4, 0, 2});
    call_com(arena, ctx, win32, dev_va, 42, {});
    call_com(arena, ctx, win32, dev_va, 17, {0, 0, 0, 0});

    assert(d3d9.created_textures() == 1);
    assert(d3d9.draw_call_count() == 1);
    assert(d3d9.present_count() == 1);
    assert(gl_rhi.save_framebuffer_ppm(out_ppm));
    std::cout << "[PASS] Guest COM D3D9 -> OpenGL 3.3 rendered real obx0300.iti frame -> " << out_ppm << "\n";

    // 5. Test GuestArena coalescing free-list allocator
    {
        const uint32_t before = arena.heap_used_bytes();
        const uint32_t a = arena.guest_heap_alloc(4u * 1024u * 1024u, 16);
        const uint32_t b = arena.guest_heap_alloc(4u * 1024u * 1024u, 16);
        assert(a != 0 && b != 0 && b > a);
        arena.guest_heap_free(a);
        arena.guest_heap_free(b);
        assert(arena.heap_used_bytes() == before);
        const uint32_t c = arena.guest_heap_alloc(7u * 1024u * 1024u, 16);
        assert(c == a); // Proves adjacent freed blocks coalesced
        arena.guest_heap_free(c);
        assert(arena.heap_used_bytes() == before);
        std::cout << "[PASS] GuestArena coalescing allocator reused freed 8 MiB region cleanly\n";
    }

    // 6. Test DirectShow COM HLE + FFmpeg VideoPlayer end-to-end on real op.mpg (AVI/XviD) & event_01.mpg (MPEG-1)
    {
        win32.set_virtual_frame_clock(true);
        auto run_dshow_video = [&](const char* guest_rel, int advance_frames, const std::string& dump_cg_ppm) {
            const uint32_t clsid_va = arena.guest_heap_alloc(16, 4);
            const uint32_t iid_va = arena.guest_heap_alloc(16, 4);
            const uint32_t mspid_v = arena.guest_heap_alloc(16, 4);
            const uint32_t iid_ddms = arena.guest_heap_alloc(16, 4);
            zweinx::runtime::mem_w32(mem, clsid_va, 0x49c47ce5u); // CLSID_AMMultiMediaStream
            zweinx::runtime::mem_w32(mem, mspid_v, 0xa35ff56au);  // MSPID_PrimaryVideo
            zweinx::runtime::mem_w32(mem, iid_ddms, 0xf4104fceu); // IID_IDirectDrawMediaStream

            const uint32_t pp_mm = arena.guest_heap_alloc(4, 4);
            zweinx::runtime::push32(&ctx, mem, pp_mm);
            zweinx::runtime::push32(&ctx, mem, iid_va);
            zweinx::runtime::push32(&ctx, mem, 3);
            zweinx::runtime::push32(&ctx, mem, 0);
            zweinx::runtime::push32(&ctx, mem, clsid_va);
            zweinx::runtime::push32(&ctx, mem, 0x00401000u);
            win32.dispatch_import(ctx, find_import_va(arena, "CoCreateInstance"));
            assert(ctx.eax == 0);
            const uint32_t mm_va = zweinx::runtime::mem_r32(mem, pp_mm);
            assert(mm_va != 0);

            call_com(arena, ctx, win32, mm_va, 12, {0, 0, 0}); // Initialize
            assert(ctx.eax == 0);
            call_com(arena, ctx, win32, mm_va, 15, {0, mspid_v, 0, 0}); // AddMediaStream
            assert(ctx.eax == 0);

            const std::string s(guest_rel);
            const uint32_t wpath_va = arena.guest_heap_alloc(static_cast<uint32_t>((s.size() + 1) * 2), 4);
            for (size_t i = 0; i <= s.size(); ++i) {
                zweinx::runtime::mem_w16(mem, wpath_va + static_cast<uint32_t>(i * 2),
                                         i < s.size() ? static_cast<uint16_t>(static_cast<uint8_t>(s[i])) : 0u);
            }
            call_com(arena, ctx, win32, mm_va, 16, {wpath_va, 0}); // OpenFile
            assert(ctx.eax == 0);

            const uint32_t pp_ms = arena.guest_heap_alloc(4, 4);
            call_com(arena, ctx, win32, mm_va, 4, {mspid_v, pp_ms}); // GetMediaStream
            assert(ctx.eax == 0);
            const uint32_t ms_va = zweinx::runtime::mem_r32(mem, pp_ms);

            const uint32_t pp_ddms = arena.guest_heap_alloc(4, 4);
            call_com(arena, ctx, win32, ms_va, 0, {iid_ddms, pp_ddms}); // QI -> IDirectDrawMediaStream
            assert(ctx.eax == 0);
            const uint32_t ddms_va = zweinx::runtime::mem_r32(mem, pp_ddms);

            const uint32_t ddsd_va = arena.guest_heap_alloc(0x6c, 4);
            call_com(arena, ctx, win32, ddms_va, 9, {ddsd_va, 0, 0, 0}); // GetFormat
            assert(ctx.eax == 0);
            const uint32_t vh = zweinx::runtime::mem_r32(mem, ddsd_va + 0x08);
            const uint32_t vw = zweinx::runtime::mem_r32(mem, ddsd_va + 0x0c);
            assert(vw == 640 && vh == 320);

            const uint32_t pp_dd = arena.guest_heap_alloc(4, 4);
            call_com(arena, ctx, win32, ddms_va, 11, {pp_dd}); // GetDirectDraw
            const uint32_t dd_va = zweinx::runtime::mem_r32(mem, pp_dd);
            const uint32_t pp_surf = arena.guest_heap_alloc(4, 4);
            call_com(arena, ctx, win32, dd_va, 6, {ddsd_va, pp_surf, 0}); // CreateSurface
            const uint32_t surf_va = zweinx::runtime::mem_r32(mem, pp_surf);
            const uint32_t pp_smp = arena.guest_heap_alloc(4, 4);
            call_com(arena, ctx, win32, ddms_va, 13, {surf_va, 0, 0, pp_smp}); // CreateSample
            const uint32_t smp_va = zweinx::runtime::mem_r32(mem, pp_smp);

            call_com(arena, ctx, win32, mm_va, 7, {1}); // SetState(STREAMSTATE_RUN)
            assert(ctx.eax == 0);

            for (int f = 0; f < advance_frames; ++f) {
                call_com(arena, ctx, win32, dev_va, 17, {0, 0, 0, 0}); // bump virtual present_count
                call_com(arena, ctx, win32, smp_va, 6, {0, 0, 0, 0});  // Update
                assert(ctx.eax == 0);
            }
            call_com(arena, ctx, win32, surf_va, 25, {0, ddsd_va, 0x801, 0}); // Lock
            assert(ctx.eax == 0);
            const uint32_t pitch = zweinx::runtime::mem_r32(mem, ddsd_va + 0x10);
            const uint32_t bits_va = zweinx::runtime::mem_r32(mem, ddsd_va + 0x24);
            assert(pitch == vw * 2u && bits_va != 0);

            uint64_t nonzero_px = 0;
            const uint16_t* px = reinterpret_cast<const uint16_t*>(arena.ptr(bits_va));
            for (uint32_t i = 0; i < vw * vh; ++i) {
                if (px[i] != 0) ++nonzero_px;
            }
            std::cout << "[INFO] " << guest_rel << " frame=" << advance_frames
                      << " nonzero=" << nonzero_px << "/" << (vw * vh) << "\n";

            if (!dump_cg_ppm.empty()) {
                // Upload RGB565 frame into D3DFMT_R5G6B5 (23) texture and render through D3D9 -> OpenGL
                const uint32_t vtex_ptr = arena.guest_heap_alloc(4, 4);
                call_com(arena, ctx, win32, dev_va, 23, {vw, vh, 1, 0, 23, 1, vtex_ptr, 0});
                const uint32_t vtex_va = zweinx::runtime::mem_r32(mem, vtex_ptr);
                const uint32_t vlock_va = arena.guest_heap_alloc(8, 4);
                call_com(arena, ctx, win32, vtex_va, 19, {0, vlock_va, 0, 0});
                std::memcpy(arena.ptr(zweinx::runtime::mem_r32(mem, vlock_va + 4)), arena.ptr(bits_va), pitch * vh);
                call_com(arena, ctx, win32, vtex_va, 20, {0});
                call_com(arena, ctx, win32, dev_va, 41, {});
                call_com(arena, ctx, win32, dev_va, 43, {0, 0, 3, 0xFF000000u, 0x3f800000u, 0});
                call_com(arena, ctx, win32, dev_va, 65, {0, vtex_va});
                call_com(arena, ctx, win32, dev_va, 100, {0, vb_va, 0, 20});
                call_com(arena, ctx, win32, dev_va, 104, {ib_va});
                call_com(arena, ctx, win32, dev_va, 82, {4, 0, 0, 4, 0, 2});
                call_com(arena, ctx, win32, dev_va, 42, {});
                call_com(arena, ctx, win32, dev_va, 17, {0, 0, 0, 0});
                assert(gl_rhi.save_framebuffer_ppm(dump_cg_ppm));
                call_com(arena, ctx, win32, vtex_va, 2, {});
                arena.guest_heap_free(vtex_ptr);
                arena.guest_heap_free(vlock_va);
            }
            assert(nonzero_px > (vw * vh) / 4u);

            call_com(arena, ctx, win32, surf_va, 32, {0}); // Unlock
            call_com(arena, ctx, win32, smp_va, 2, {});
            call_com(arena, ctx, win32, surf_va, 2, {});
            call_com(arena, ctx, win32, dd_va, 2, {});
            call_com(arena, ctx, win32, ddms_va, 2, {});
            call_com(arena, ctx, win32, ms_va, 2, {});
            call_com(arena, ctx, win32, mm_va, 2, {});
            for (uint32_t va : {clsid_va, iid_va, mspid_v, iid_ddms, pp_mm, wpath_va, pp_ms, pp_ddms, ddsd_va, pp_dd, pp_surf, pp_smp}) {
                arena.guest_heap_free(va);
            }
            std::cout << "[PASS] DirectShow COM + FFmpeg decoded " << guest_rel << " (" << vw << "x" << vh
                      << ", nonzero=" << nonzero_px << "/" << (vw * vh) << ")\n";
        };

        const std::string cg_ppm = argc >= 4 ? argv[3] : "";
        run_dshow_video(".\\data\\SYS\\op.mpg", 900, cg_ppm);
        run_dshow_video(".\\data\\SYS\\event_01.mpg", 300, "");
    }

    // 7. Test Win32Hle save directory creation, attributes, write/flush, and read-back round-trip
    {
        const std::string tmp_save = "/tmp/zweinx_test_save_roundtrip";
        win32.set_save_dir(tmp_save);

        const uint32_t s_dir = write_guest_cstr(arena, tmp_save + "\\FALCOM\\ZWEI2P");
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, s_dir);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "CreateDirectoryA"));
        assert(ctx.eax == 1);

        zweinx::runtime::push32(&ctx, mem, s_dir);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "GetFileAttributesA"));
        assert(ctx.eax == 0x10u); // FILE_ATTRIBUTE_DIRECTORY

        const uint32_t s_file = write_guest_cstr(arena, tmp_save + "\\FALCOM\\ZWEI2P\\save000.dat");
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, 0x80);
        zweinx::runtime::push32(&ctx, mem, 2); // CREATE_ALWAYS
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, 0x40000000u); // GENERIC_WRITE
        zweinx::runtime::push32(&ctx, mem, s_file);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "CreateFileA"));
        const uint32_t hw = ctx.eax;
        assert(hw != 0xffffffffu);

        const char payload[] = "ZWEINX_SAVE_OK_1234";
        const uint32_t wbuf_va = arena.guest_heap_alloc(sizeof(payload), 4);
        const uint32_t nio_va = arena.guest_heap_alloc(4, 4);
        std::memcpy(arena.ptr(wbuf_va), payload, sizeof(payload));
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, nio_va);
        zweinx::runtime::push32(&ctx, mem, static_cast<uint32_t>(sizeof(payload)));
        zweinx::runtime::push32(&ctx, mem, wbuf_va);
        zweinx::runtime::push32(&ctx, mem, hw);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "WriteFile"));
        assert(ctx.eax == 1 && zweinx::runtime::mem_r32(mem, nio_va) == sizeof(payload));

        zweinx::runtime::push32(&ctx, mem, hw);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "FlushFileBuffers"));
        assert(ctx.eax == 1);

        zweinx::runtime::push32(&ctx, mem, hw);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "CloseHandle"));

        zweinx::runtime::push32(&ctx, mem, s_file);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "GetFileAttributesA"));
        assert(ctx.eax != 0xffffffffu && (ctx.eax & 0x10u) == 0);

        // Re-open with OPEN_EXISTING + GENERIC_READ and verify exact payload
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, 0x80);
        zweinx::runtime::push32(&ctx, mem, 3); // OPEN_EXISTING
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, 1);
        zweinx::runtime::push32(&ctx, mem, 0x80000000u); // GENERIC_READ
        zweinx::runtime::push32(&ctx, mem, s_file);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "CreateFileA"));
        const uint32_t hr = ctx.eax;
        assert(hr != 0xffffffffu);

        const uint32_t rbuf_va = arena.guest_heap_alloc(sizeof(payload), 4);
        std::memset(arena.ptr(rbuf_va), 0, sizeof(payload));
        zweinx::runtime::push32(&ctx, mem, 0);
        zweinx::runtime::push32(&ctx, mem, nio_va);
        zweinx::runtime::push32(&ctx, mem, static_cast<uint32_t>(sizeof(payload)));
        zweinx::runtime::push32(&ctx, mem, rbuf_va);
        zweinx::runtime::push32(&ctx, mem, hr);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "ReadFile"));
        assert(ctx.eax == 1 && zweinx::runtime::mem_r32(mem, nio_va) == sizeof(payload));
        assert(std::memcmp(arena.ptr(rbuf_va), payload, sizeof(payload)) == 0);

        zweinx::runtime::push32(&ctx, mem, hr);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, find_import_va(arena, "CloseHandle"));
        std::cout << "[PASS] Win32Hle save directory + write/read round-trip verified\n";
    }

    gl_rhi.shutdown();
    return 0;
}
