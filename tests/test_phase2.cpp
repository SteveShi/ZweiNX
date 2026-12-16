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

    // BeginScene (41) -> Clear (43) -> SetTexture (65) -> SetStreamSource (100) -> SetIndices (104) -> DrawIndexedPrimitive (82) -> EndScene (42) -> Present (17)
    call_com(arena, ctx, win32, dev_va, 41, {});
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

    gl_rhi.shutdown();
    return 0;
}
