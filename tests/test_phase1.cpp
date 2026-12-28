#include "hle/d3d9_hle.hpp"
#include "hle/win32_hle.hpp"
#include "packs/packs.hpp"
#include "rhi/rhi_deko3d_policy.hpp"
#include "rhi/rhi_threaded.hpp"
#include "runtime/dsound_mixer.hpp"
#include "runtime/guest_arena.hpp"
#include "runtime/guest_cpu.hpp"
#include "runtime/recomp_fast_collision.hpp"
#include "runtime/recomp_fast_draw.hpp"
#include "runtime/recomp_fast_scene.hpp"
#include "runtime/recomp_fastmath.hpp"
#include "runtime/vfs.hpp"

#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

void test_exec_unpack_synthetic_bitexact() {
    // Construct a valid single-block ExecUnpack stream:
    // Output: "ABCDABCD" (8 bytes) + 16x 'Z' (RLE run count=2 -> 2+14=16) = 24 bytes.
    // Bit stream layout (FUN_100063c0):
    //   skip byte0=0, initial 8-bit seed byte1 (LSB-first), then 16-bit LE refills.
    //   0 -> literal 'A'
    //   0 -> literal 'B'
    //   0 -> literal 'C'
    //   0 -> literal 'D'
    //   1, 0 -> 8-bit dist=4, len=4 (0, 0, 1)  => "ABCD"
    //   1, 1 -> 5-bit hi=00000, lo=1 (dist=1 => RLE), long=0, 4-bit run=0010 (2 => 16x), fill='Z'
    //   1, 1 -> 5-bit hi=00000, lo=0 (dist=0 => end of block)
    struct BitWriter {
        std::vector<uint8_t> bytes;
        size_t ctrl_pos = 0;
        uint16_t cur = 0;
        int count = 0;
        bool first_byte = true;

        void start_block() {
            bytes.push_back(0x00); // skipped byte 0
            ctrl_pos = bytes.size();
            bytes.push_back(0x00); // 8-bit initial seed
            cur = 0;
            count = 0;
            first_byte = true;
        }

        void flush_ctrl() {
            if (first_byte) {
                bytes[ctrl_pos] = static_cast<uint8_t>(cur & 0xffu);
            } else {
                bytes[ctrl_pos] = static_cast<uint8_t>(cur & 0xffu);
                bytes[ctrl_pos + 1] = static_cast<uint8_t>((cur >> 8) & 0xffu);
            }
        }

        void write_bit(uint32_t b) {
            const int cap = first_byte ? 8 : 16;
            if (count == cap) {
                flush_ctrl();
                ctrl_pos = bytes.size();
                bytes.push_back(0x00);
                bytes.push_back(0x00);
                cur = 0;
                count = 0;
                first_byte = false;
            }
            cur |= static_cast<uint16_t>((b & 1u) << count);
            ++count;
        }

        void write_bits_msb(int n, uint32_t v) {
            for (int i = n - 1; i >= 0; --i) {
                write_bit((v >> i) & 1u);
            }
        }

        void write_byte(uint8_t b) {
            bytes.push_back(b);
        }

        void finish() {
            flush_ctrl();
        }
    };

    BitWriter bw;
    bw.start_block();
    for (char c : std::string("ABCD")) {
        bw.write_bit(0);
        bw.write_byte(static_cast<uint8_t>(c));
    }
    // LZSS match dist=4, len=4 (bits: 1, 0, byte 4, len bits 0,0,1)
    bw.write_bit(1);
    bw.write_bit(0);
    bw.write_byte(4);
    bw.write_bit(0);
    bw.write_bit(0);
    bw.write_bit(1);
    // RLE run: dist=1 (1, 1, 5b=0, byte=1), long=0, 4b=2 (count=16), fill='Z'
    bw.write_bit(1);
    bw.write_bit(1);
    bw.write_bits_msb(5, 0);
    bw.write_byte(1);
    bw.write_bit(0);
    bw.write_bits_msb(4, 2);
    bw.write_byte('Z');
    // End of block: dist=0 (1, 1, 5b=0, byte=0)
    bw.write_bit(1);
    bw.write_bit(1);
    bw.write_bits_msb(5, 0);
    bw.write_byte(0);
    bw.finish();

    std::vector<uint8_t> packet;
    const uint32_t expected_sz = 24;
    const uint32_t num_blocks = 1;
    const uint16_t blk_sz = static_cast<uint16_t>(bw.bytes.size() + 2);
    auto push32 = [&](uint32_t v) {
        for (int i = 0; i < 4; ++i) packet.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xffu));
    };
    push32(expected_sz);
    push32(num_blocks);
    packet.push_back(static_cast<uint8_t>(blk_sz & 0xffu));
    packet.push_back(static_cast<uint8_t>((blk_sz >> 8) & 0xffu));
    packet.insert(packet.end(), bw.bytes.begin(), bw.bytes.end());
    packet.push_back(0x00); // has_more = 0

    std::vector<uint8_t> unpacked;
    const uint32_t out_sz = zweinx::packs::exec_unpack(packet.data(), packet.size(), unpacked);
    assert(out_sz == expected_sz);
    const std::string expected = "ABCDABCD" + std::string(16, 'Z');
    assert(std::string(unpacked.begin(), unpacked.end()) == expected);
    std::cout << "[PASS] Packs::exec_unpack LZSS+RLE verified (" << out_sz << " bytes)\n";
}

void test_fast_sub_0040f790_entity_filter() {
    auto require = [](bool cond, const char* msg) {
        if (!cond) {
            std::cerr << "[FAIL] " << msg << "\n";
            std::abort();
        }
    };

    zweinx::runtime::GuestArena arena;
    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
    const uint32_t self_node = arena.guest_heap_alloc(0x2000u, 16u);
    const uint32_t self_ent = arena.guest_heap_alloc(0x600u, 16u);
    const uint32_t ghost_node = arena.guest_heap_alloc(0x2000u, 16u);
    const uint32_t ghost_ent = arena.guest_heap_alloc(0x600u, 16u);
    const uint32_t stair_node = arena.guest_heap_alloc(0x2000u, 16u);
    const uint32_t stair_ent = arena.guest_heap_alloc(0x600u, 16u);
    const uint32_t fake_ebp = arena.guest_heap_alloc(0x100u, 16u);
    const uint32_t fake_esp = arena.guest_heap_alloc(0x100u, 16u);

    zweinx::runtime::mem_wf32(mem, 0x0059b01cu, 0.01f);

    zweinx::runtime::mem_w32(mem, self_ent + 0x49cu, 0u);
    zweinx::runtime::mem_w32(mem, self_ent + 0x3e8u, self_node);
    zweinx::runtime::mem_wf32(mem, self_ent + 0x4a4u, 1.0f);
    zweinx::runtime::mem_wf32(mem, self_ent + 0x4a8u, 1.0f);

    auto init_target = [&](uint32_t slot, uint32_t node, uint32_t ent, uint32_t flags10, float x, float y) {
        zweinx::runtime::mem_w32(mem, 0x00671fe0u + 4u * slot, node);
        zweinx::runtime::mem_w8(mem, node + 0x1899u, 0x11u);
        zweinx::runtime::mem_w32(mem, node + 0xa8u, 1u);
        zweinx::runtime::mem_w32(mem, node + 0xb8u, ent);
        zweinx::runtime::mem_wf32(mem, node + 0x1fcu, 1.0f);
        zweinx::runtime::mem_wf32(mem, node + 0x24cu + 0x30u, x);
        zweinx::runtime::mem_wf32(mem, node + 0x24cu + 0x34u, y);
        zweinx::runtime::mem_w32(mem, ent + 0x10u, flags10);
        zweinx::runtime::mem_wf32(mem, ent + 0x18cu, 1.0f);
        zweinx::runtime::mem_wf32(mem, ent + 0x4a4u, 1.0f);
        zweinx::runtime::mem_wf32(mem, ent + 0x4a8u, 1.0f);
    };
    init_target(0u, ghost_node, ghost_ent, 0x40000u, 10.0f, 20.0f);
    init_target(1u, stair_node, stair_ent, 0x00000u, 10.5f, 20.0f);

    zweinx::runtime::GuestCtx ctx{};
    ctx.esi = self_ent;
    ctx.ebp = fake_ebp;
    ctx.esp = fake_esp;
    ctx.ebx = 0u;
    zweinx::runtime::mem_wf32(mem, ctx.esp + 0x6cu, 10.0f);
    zweinx::runtime::mem_wf32(mem, ctx.esp + 0x70u, 20.0f);
    zweinx::runtime::mem_w32(mem, ctx.ebp + 0xcu, 0x11223344u);
    zweinx::runtime::mem_w32(mem, ctx.ebp + 0x28u, 1u);

    require(zweinx::runtime::fast_sub_0040f790_find_next_entity(&ctx, mem),
            "expected collidable entity at slot 1");
    require(ctx.ebx == 1u, "expected ghost entity (0x40000) at slot 0 to be skipped and slot 1 selected");
    require(ctx.edi == 0x11223344u, "expected edi loaded from [ebp+0xc]");
    require(ctx.edx == 1u, "expected edx loaded from [ebp+0x28]");

    ctx.ebx = 2u;
    require(!zweinx::runtime::fast_sub_0040f790_find_next_entity(&ctx, mem),
            "expected no entity after slot 1");
    require(ctx.ebx == 0x100u, "expected ebx == 0x100 on scan end");
    std::cout << "[PASS] fast_sub_0040f790_find_next_entity 0x40000 no-collision bitmask\n";
}

void test_portable_tv_camera_guard() {
    auto require = [](bool cond, const char* msg) {
        if (!cond) {
            std::cerr << "[FAIL] " << msg << "\n";
            std::abort();
        }
    };

    zweinx::runtime::GuestArena arena;
    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);

    auto fill_pattern = [mem](uint32_t va, uint32_t size, uint8_t seed) {
        for (uint32_t i = 0; i < size; ++i) {
            zweinx::runtime::mem_w8(mem, va + i, static_cast<uint8_t>(seed + i));
        }
    };
    auto check_pattern = [mem, &require](uint32_t va, uint32_t size, uint8_t seed, const char* label) {
        for (uint32_t i = 0; i < size; ++i) {
            require(zweinx::runtime::mem_r8(mem, va + i) == static_cast<uint8_t>(seed + i), label);
        }
    };

    fill_pattern(0x02d8b8ecu, 16u, 0x10u); // eye
    fill_pattern(0x02d8b8fcu, 16u, 0x20u); // lookat
    fill_pattern(0x02f2ab00u, 64u, 0x30u); // world
    fill_pattern(0x02f2ab40u, 64u, 0x40u); // untouched gap
    fill_pattern(0x02f2ab80u, 64u, 0x50u); // proj
    fill_pattern(0x02f2abc0u, 64u, 0x60u); // view
    fill_pattern(0x02f2ac00u, 64u, 0x70u); // vp (managed by game)

    {
        zweinx::runtime::PortableTvCameraGuard guard(mem);
        fill_pattern(0x02d8b8ecu, 32u, 0xaau);
        fill_pattern(0x02f2ab00u, 64u, 0xbbu);
        fill_pattern(0x02f2ab40u, 64u, 0xccu);
        fill_pattern(0x02f2ab80u, 128u, 0xddu);
        fill_pattern(0x02f2ac00u, 64u, 0xeeu);
    }

    check_pattern(0x02d8b8ecu, 16u, 0x10u, "camera eye 0x02d8b8ec restored");
    check_pattern(0x02d8b8fcu, 16u, 0x20u, "camera lookat 0x02d8b8fc restored");
    check_pattern(0x02f2ab00u, 64u, 0x30u, "world matrix 0x02f2ab00 restored");
    check_pattern(0x02f2ab40u, 64u, 0xccu, "gap 0x02f2ab40 left untouched");
    check_pattern(0x02f2ab80u, 64u, 0x50u, "proj matrix 0x02f2ab80 restored");
    check_pattern(0x02f2abc0u, 64u, 0x60u, "view matrix 0x02f2abc0 restored");
    check_pattern(0x02f2ac00u, 64u, 0xeeu, "vp matrix 0x02f2ac00 left to game restore");

    std::cout << "[PASS] PortableTvCameraGuard saves/restores eye, lookat, W, P, V\n";
}

void test_guest_arena_capacity_and_d3d9_oom_safety() {
    auto require = [](bool cond, const char* msg) {
        if (!cond) {
            std::cerr << "[FAIL] " << msg << "\n";
            std::abort();
        }
    };

    struct CountingBackend final : public zweinx::rhi::Backend {
        bool fail_next_tex = false;
        uint32_t live_bufs = 0;
        uint32_t live_texs = 0;
        uint32_t next_id = 1;
        bool init(uint32_t, uint32_t) override { return true; }
        void shutdown() override {}
        void begin_frame() override {}
        void end_frame_and_present() override {}
        void set_viewport(const zweinx::rhi::Viewport&) override {}
        void clear(uint32_t, uint32_t, float, uint8_t) override {}
        zweinx::rhi::BufferHandle create_buffer(size_t, bool, bool) override { ++live_bufs; return next_id++; }
        void update_buffer(zweinx::rhi::BufferHandle, size_t, const void*, size_t) override {}
        void destroy_buffer(zweinx::rhi::BufferHandle h) override { if (h) --live_bufs; }
        zweinx::rhi::TextureHandle create_texture(uint32_t, uint32_t, zweinx::rhi::TextureFormat, bool) override {
            if (fail_next_tex) return 0;
            ++live_texs;
            return next_id++;
        }
        void update_texture(zweinx::rhi::TextureHandle, const void*, size_t) override {}
        void destroy_texture(zweinx::rhi::TextureHandle h) override { if (h) --live_texs; }
        void set_render_target(zweinx::rhi::TextureHandle, zweinx::rhi::TextureHandle) override {}
        zweinx::rhi::ShaderHandle load_shader_pair(uint32_t, uint32_t) override { return 1; }
        void bind_shaders(zweinx::rhi::ShaderHandle) override {}
        void set_vs_constants(uint32_t, const float*, uint32_t) override {}
        void set_ps_constants(uint32_t, const float*, uint32_t) override {}
        void set_blend_state(const zweinx::rhi::BlendState&) override {}
        void set_depth_state(const zweinx::rhi::DepthState&) override {}
        void set_cull_mode(uint8_t, bool) override {}
        void bind_texture(uint32_t, zweinx::rhi::TextureHandle) override {}
        void draw_indexed(zweinx::rhi::PrimitiveTopology, zweinx::rhi::BufferHandle, uint32_t,
                          zweinx::rhi::BufferHandle, uint32_t, uint32_t, int32_t,
                          zweinx::rhi::VertexLayout, bool) override {}
    };

    zweinx::runtime::GuestArena arena;

    // 1. Arena must accommodate >500 MiB contiguous guest heap (EV_3_20_LoseBoss3_4 + session cache headroom).
    const uint32_t big_va = arena.guest_heap_alloc(512u * 1024u * 1024u, 4096u);
    require(big_va != 0u && arena.in_bounds(big_va, 512u * 1024u * 1024u),
            "GuestArena must support >= 512 MiB guest heap allocation");
    require(arena.guest_heap_free(big_va), "GuestArena must free 512 MiB block cleanly");

    // 2. D3D9Hle CreateVertexBuffer / CreateIndexBuffer / CreateTexture must return error HRESULT on OOM.
    CountingBackend rhi;
    zweinx::runtime::Vfs vfs;
    zweinx::hle::D3D9Hle d3d9(arena, &rhi);
    zweinx::hle::Win32Hle win32(arena, vfs, d3d9);
    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);

    zweinx::runtime::GuestCtx ctx{};
    ctx.esp = zweinx::runtime::GuestArena::kStackTop - 0x400u;

    auto call_com = [&](uint32_t obj_va, uint32_t slot, std::initializer_list<uint32_t> args) -> uint32_t {
        const uint32_t vtbl = zweinx::runtime::mem_r32(mem, obj_va);
        const uint32_t fn_va = zweinx::runtime::mem_r32(mem, vtbl + slot * 4u);
        std::vector<uint32_t> a(args);
        for (auto it = a.rbegin(); it != a.rend(); ++it) {
            zweinx::runtime::push32(&ctx, mem, *it);
        }
        zweinx::runtime::push32(&ctx, mem, obj_va);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_indirect(ctx, fn_va);
        return ctx.eax;
    };

    const uint32_t d3d_va = d3d9.create_d3d9(32u);
    require(d3d_va != 0u, "Direct3DCreate9 failed");
    const uint32_t pp_va = arena.guest_heap_alloc(64u, 16u);
    const uint32_t out_va = arena.guest_heap_alloc(16u, 16u);
    zweinx::runtime::mem_w32(mem, pp_va + 0u, 1280u);
    zweinx::runtime::mem_w32(mem, pp_va + 4u, 720u);
    require(call_com(d3d_va, 16u, {0u, 1u, 0u, 0u, pp_va, out_va}) == 0u, "CreateDevice failed");
    const uint32_t dev_va = zweinx::runtime::mem_r32(mem, out_va);
    require(dev_va != 0u, "CreateDevice returned null device");

    const uint32_t base_bufs = rhi.live_bufs;

    // Drain GuestArena down to < 64 KiB free so 16-byte COM alloc succeeds while 256 KiB VB/IB staging fails.
    std::vector<uint32_t> drain;
    for (uint32_t chunk = 64u * 1024u * 1024u; chunk >= 64u * 1024u; chunk >>= 1) {
        while (uint32_t v = arena.guest_heap_alloc(chunk, 16u)) {
            drain.push_back(v);
        }
    }

    zweinx::runtime::mem_w32(mem, out_va, 0xdeadbeefu);
    const uint32_t vb_hr = call_com(dev_va, 26u, {256u * 1024u, 0u, 0u, 0u, out_va, 0u});
    require(vb_hr == 0x8007000Eu, "CreateVertexBuffer must return E_OUTOFMEMORY when staging_va alloc fails");
    require(zweinx::runtime::mem_r32(mem, out_va) == 0u, "CreateVertexBuffer must null out ppVertexBuffer on OOM");
    require(rhi.live_bufs == base_bufs, "CreateVertexBuffer must not leak RHI buffer on OOM");

    zweinx::runtime::mem_w32(mem, out_va, 0xdeadbeefu);
    const uint32_t ib_hr = call_com(dev_va, 27u, {256u * 1024u, 0u, 101u, 0u, out_va, 0u});
    require(ib_hr == 0x8007000Eu, "CreateIndexBuffer must return E_OUTOFMEMORY when staging_va alloc fails");
    require(zweinx::runtime::mem_r32(mem, out_va) == 0u, "CreateIndexBuffer must null out ppIndexBuffer on OOM");
    require(rhi.live_bufs == base_bufs, "CreateIndexBuffer must not leak RHI buffer on OOM");

    for (uint32_t v : drain) arena.guest_heap_free(v);

    rhi.fail_next_tex = true;
    zweinx::runtime::mem_w32(mem, out_va, 0xdeadbeefu);
    const uint32_t tex_hr = call_com(dev_va, 23u, {128u, 128u, 1u, 0u, 21u, 0u, out_va, 0u});
    require(tex_hr == 0x8876017Cu, "CreateTexture must return D3DERR_OUTOFVIDEOMEMORY when RHI texture fails");
    require(zweinx::runtime::mem_r32(mem, out_va) == 0u, "CreateTexture must null out ppTexture on RHI OOM");

    std::cout << "[PASS] GuestArena >=512 MiB capacity + D3D9Hle OOM error propagation verified\n";
}

void test_30hz_subgate_60fps_phase_lock() {
    auto require = [](bool cond, const char* msg) {
        if (!cond) {
            std::cerr << "[FAIL] " << msg << "\n";
            std::abort();
        }
    };

    zweinx::runtime::GuestArena arena;
    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);

    auto step_0052c1db = [mem]() {
        const int32_t dec = static_cast<int32_t>(zweinx::runtime::mem_r32(mem, 0x036260e0u)) - 1;
        if (dec < 0) {
            const int32_t fps = static_cast<int32_t>(zweinx::runtime::mem_r32(mem, 0x005da694u));
            zweinx::runtime::mem_w32(mem, 0x036260e0u, static_cast<uint32_t>((fps / 30) - 1));
        } else {
            zweinx::runtime::mem_w32(mem, 0x036260e0u, static_cast<uint32_t>(dec));
        }
        zweinx::runtime::normalize_30hz_subgate_0052c201(mem);
    };

    // 60 FPS with a spin frame at L_0052c188 before gameplay (the exact parity flip that deadlocked 0x36260e0)
    zweinx::runtime::mem_w32(mem, 0x005da694u, 60u);
    zweinx::runtime::mem_w32(mem, 0x036260e0u, 0u);
    step_0052c1db(); // spin frame

    int32_t boss_fade_0d4 = 1;
    int water_ticks = 0;
    for (int f = 0; f < 60; ++f) {
        const bool run_30hz = ((f & 1) == 0);
        if (run_30hz) {
            if (!(static_cast<int32_t>(zweinx::runtime::mem_r32(mem, 0x036260e0u)) > 0)) {
                if (boss_fade_0d4 < 15) ++boss_fade_0d4;
                ++water_ticks;
            }
        }
        step_0052c1db();
    }
    require(boss_fade_0d4 == 15, "60 FPS boss warning fade [0x36260d4] must ramp to 15 without phase-lock");
    require(water_ticks == 30, "60 FPS water/caustic timer [0x2d8b490] must tick 30 times in 60 frames");

    // Movie end fade-out: [0x36260d4] must drain cleanly back to 0.
    for (int f = 0; f < 40; ++f) {
        if ((f & 1) == 0 && !(static_cast<int32_t>(zweinx::runtime::mem_r32(mem, 0x036260e0u)) > 0)) {
            if (boss_fade_0d4 > 0) --boss_fade_0d4;
        }
        step_0052c1db();
    }
    require(boss_fade_0d4 == 0, "60 FPS boss warning [0x36260d4] must fade out completely to 0");

    // Positive boundary case: >60 FPS preserves reloaded sub-gate counter.
    zweinx::runtime::mem_w32(mem, 0x005da694u, 120u);
    zweinx::runtime::mem_w32(mem, 0x036260e0u, 0u);
    step_0052c1db();
    require(zweinx::runtime::mem_r32(mem, 0x036260e0u) == 3u, "120 FPS subgate counter must remain untouched");

    std::cout << "[PASS] 30 Hz sub-gate 0x36260e0 60 FPS phase-lock regression verified\n";
}

void test_deko3d_sampler_and_opaque_draw_policy() {
    auto require = [](bool cond, const char* msg) {
        if (!cond) {
            std::cerr << "[FAIL] " << msg << "\n";
            std::abort();
        }
    };

    // 1. Sampler policy: trilinear + 0.0 LOD bias + 4x anisotropy for mipmapped textures; 1x + no mip for UI/no_mip.
    const auto sp_mip = zweinx::rhi::compute_deko3d_sampler_policy(false, false);
    require(sp_mip.linear_mip && sp_mip.lod_bias == 0.0f && sp_mip.max_anisotropy == 4.0f,
            "mipmapped Deko3D sampler must use trilinear filtering, 0.0 LOD bias, and 4x anisotropy");
    const auto sp_nomip = zweinx::rhi::compute_deko3d_sampler_policy(false, true);
    require(!sp_nomip.linear_mip && sp_nomip.lod_bias == 0.0f && sp_nomip.max_anisotropy == 1.0f,
            "no-mip Deko3D sampler must disable mip filtering and use 1x anisotropy");

    // 2. Planar-clip / height-fade shaders (including vert_43) must keep alpha-test active.
    require(zweinx::rhi::is_planar_clip_vs(43u), "vert_43 height-fade shader must be flagged as planar-clip");
    require(zweinx::rhi::is_planar_clip_vs(72u), "vert_72 water-clip shader must be flagged as planar-clip");
    require(!zweinx::rhi::is_planar_clip_vs(31u), "vert_31 standard mesh shader must not be flagged as planar-clip");

    float vs_consts[97u * 4u]{};
    auto set_vc_w = [&](uint32_t reg, float w) { vs_consts[reg * 4u + 3u] = w; };
    set_vc_w(95u, 1.0f);
    set_vc_w(94u, 1.0f);
    set_vc_w(84u, 1.0f);

    // 3. Altena Town waterfall (10100 #005/#118): vs=172 (sid=72), af=5/0.0, !depth_write, additive blend (5,2,1).
    zweinx::rhi::Deko3dDrawAlphaState waterfall{};
    waterfall.vs_id = 172u;
    waterfall.afunc = 5;
    waterfall.aref = 0.0f;
    waterfall.s0_aop = 4;
    waterfall.s0_apk = 0x02; // TEX * DIFFUSE
    waterfall.s1_cop = 1;
    waterfall.depth_write = false;
    waterfall.blend_enabled = true;
    waterfall.blend_src = 5u;
    waterfall.blend_dst = 2u;
    waterfall.blend_op = 1u;
    waterfall.tex0_opaque = true;
    waterfall.v2_alpha_one = true;
    waterfall.vs_consts = vs_consts;
    require(!zweinx::rhi::classify_deko3d_opaque_draw(waterfall),
            "Altena Town waterfall vs=172 planar-clip draw must NOT disable alpha-test");

    // 4. Shadow overlay (10100): af=5/0.06 with !depth_write must NOT disable alpha-test; aref<=0.004 on non-planar VS may.
    zweinx::rhi::Deko3dDrawAlphaState shadow = waterfall;
    shadow.vs_id = 112u;
    shadow.aref = 0.06f;
    shadow.blend_dst = 6u;
    shadow.tex0_opaque = false;
    require(!zweinx::rhi::classify_deko3d_opaque_draw(shadow),
            "shadow overlay with aref=0.06 must keep alpha-test enabled to prevent low-alpha bleed");
    shadow.aref = 0.0f;
    require(zweinx::rhi::classify_deko3d_opaque_draw(shadow),
            "non-planar SRCALPHA blend with !depth_write and aref=0.0 may safely skip alpha-test");

    // 5. Moonbria Castle reflection/bloom (15010 rt=20): vs=131, tex0_opaque=true, c95.w=0.10 must keep alpha-test & blend.
    zweinx::rhi::Deko3dDrawAlphaState castle{};
    castle.vs_id = 131u;
    castle.ps_id = 0u;
    castle.afunc = 5;
    castle.aref = 0.0f;
    castle.s0_aop = 4;
    castle.s0_apk = 0x02;
    castle.s1_cop = 1;
    castle.depth_write = true;
    castle.blend_enabled = true;
    castle.blend_src = 5u;
    castle.blend_dst = 6u;
    castle.blend_op = 1u;
    castle.tex0_opaque = true;
    castle.v2_alpha_one = true;
    castle.vs_consts = vs_consts;

    set_vc_w(95u, 0.10f);
    require(!zweinx::rhi::classify_deko3d_opaque_draw(castle),
            "Moonbria Castle vs=131 with c95.w=0.10 must NOT be classified opaque");
    require(!zweinx::rhi::classify_deko3d_disable_opaque_blend(castle),
            "Moonbria Castle vs=131 with c95.w=0.10 must NOT disable alpha blend");

    // Positive case: c95.w=1.0 and v2_alpha_one=true -> opaque & blend-skippable.
    set_vc_w(95u, 1.0f);
    require(zweinx::rhi::classify_deko3d_opaque_draw(castle),
            "opaque vs=131 mesh with tex0_opaque, v2_alpha_one=true, c95.w=1.0 should allow early-Z");
    require(zweinx::rhi::classify_deko3d_disable_opaque_blend(castle),
            "opaque vs=131 mesh with tex0_opaque, v2_alpha_one=true, c95.w=1.0 should allow blend skip");

    // Vertex-alpha faded mesh (v2_alpha_one=false) must keep alpha-test & blend.
    castle.v2_alpha_one = false;
    require(!zweinx::rhi::classify_deko3d_opaque_draw(castle),
            "vertex-alpha faded vs=131 mesh (v2_alpha_one=false) must NOT be classified opaque");
    require(!zweinx::rhi::classify_deko3d_disable_opaque_blend(castle),
            "vertex-alpha faded vs=131 mesh (v2_alpha_one=false) must NOT disable blend");

    // vert_40 (u_c[84].w) and vert_29 (u_c[94].w * u_c[95].w) constant-alpha checks.
    castle.vs_id = 140u;
    set_vc_w(84u, 0.5f);
    require(!zweinx::rhi::classify_deko3d_opaque_draw(castle), "vert_40 with c84.w=0.5 must NOT be opaque");
    set_vc_w(84u, 1.0f);
    require(zweinx::rhi::classify_deko3d_opaque_draw(castle), "vert_40 with c84.w=1.0 should be opaque");

    castle.vs_id = 129u;
    set_vc_w(94u, 0.25f);
    require(!zweinx::rhi::classify_deko3d_opaque_draw(castle), "vert_29 with c94.w=0.25 must NOT be opaque");
    set_vc_w(94u, 1.0f);
    require(zweinx::rhi::classify_deko3d_opaque_draw(castle), "vert_29 with c94.w=1.0, c95.w=1.0 should be opaque");

    // 6. UiSimple (vs_id=0) opaque/blend-skip & SELECTARG1/SELECTARG2 alpha rules.
    zweinx::rhi::Deko3dDrawAlphaState ui{};
    ui.vs_id = 0u;
    ui.ps_id = 0u;
    ui.afunc = 5;
    ui.aref = 0.0f;
    ui.s0_aop = 4; // MODULATE
    ui.s0_apk = 0x02; // TEX * DIFFUSE
    ui.s1_cop = 1;
    ui.depth_write = true;
    ui.blend_enabled = true;
    ui.blend_src = 5u;
    ui.blend_dst = 6u;
    ui.blend_op = 1u;
    ui.tex0_opaque = true;
    ui.v2_alpha_one = true;
    require(zweinx::rhi::classify_deko3d_opaque_draw(ui),
            "UiSimple opaque quad with tex0_opaque and v2_alpha_one must allow early-Z");
    require(zweinx::rhi::classify_deko3d_disable_opaque_blend(ui),
            "UiSimple opaque quad with tex0_opaque and v2_alpha_one must allow blend skip");

    ui.v2_alpha_one = false;
    require(!zweinx::rhi::classify_deko3d_opaque_draw(ui),
            "UiSimple faded quad (v2_alpha_one=false) must NOT be opaque");
    require(!zweinx::rhi::classify_deko3d_disable_opaque_blend(ui),
            "UiSimple faded quad (v2_alpha_one=false) must NOT disable blend");

    // SELECTARG1 = DIFFUSE over non-opaque RT with v2_alpha_one=true -> output alpha is 1.0.
    ui.tex0_opaque = false;
    ui.v2_alpha_one = true;
    ui.s0_aop = 2; // SELECTARG1
    ui.s0_apk = 0x00; // DIFFUSE
    require(zweinx::rhi::classify_deko3d_opaque_draw(ui),
            "UiSimple SELECTARG1=DIFFUSE with v2_alpha_one=true must be opaque even over non-opaque RT");
    require(zweinx::rhi::classify_deko3d_disable_opaque_blend(ui),
            "UiSimple SELECTARG1=DIFFUSE with v2_alpha_one=true must disable redundant blend");

    // 7. libdeko3d tileH=1 vs calcLevelOffset tileH=0 workaround for <=8 block rows (32x32 ASTC/BCn, <=8px RGBA8).
    require(zweinx::rhi::should_force_deko3d_one_gob_tile(32u, true, false),
            "32x32 ASTC/BCn (8 block rows) must force DkTileSize_OneGob");
    require(zweinx::rhi::should_force_deko3d_one_gob_tile(24u, true, false),
            "24px-tall ASTC/BCn (6 block rows) must force DkTileSize_OneGob");
    require(zweinx::rhi::should_force_deko3d_one_gob_tile(28u, true, false),
            "28px-tall ASTC/BCn (7 block rows) must force DkTileSize_OneGob");
    require(!zweinx::rhi::should_force_deko3d_one_gob_tile(64u, true, false),
            "64x64 ASTC/BCn (16 block rows) should keep automatic tile size");
    require(!zweinx::rhi::should_force_deko3d_one_gob_tile(128u, true, false),
            "128x128 ASTC/BCn should keep automatic tile size");
    require(zweinx::rhi::should_force_deko3d_one_gob_tile(8u, false, false),
            "8px-tall uncompressed texture (8 rows) must force DkTileSize_OneGob");
    require(!zweinx::rhi::should_force_deko3d_one_gob_tile(32u, false, false),
            "32px-tall uncompressed texture should keep automatic tile size");
    require(!zweinx::rhi::should_force_deko3d_one_gob_tile(32u, true, true),
            "render targets must not force DkTileSize_OneGob");

    std::cout << "[PASS] Deko3D sampler + opaque-draw / planar-clip / VS-alpha policy verified\n";
}

void test_zast_astc_container_and_threaded_rhi_and_fast_scene() {
    auto require = [](bool cond, const char* msg) {
        if (!cond) {
            std::cerr << "[FAIL] " << msg << "\n";
            std::abort();
        }
    };

    // 1. ASTC 4x4 mip size calculation & ZAST container roundtrip.
    require(zweinx::rhi::calc_full_mip_levels(256u, 128u) == 9u, "256x128 full mip chain must have 9 levels");
    const uint32_t mips = zweinx::rhi::calc_full_mip_levels(8u, 8u);
    require(mips == 4u, "8x8 full mip chain must have 4 levels (8,4,2,1)");
    const size_t expected_bytes = zweinx::rhi::calc_astc4x4_mip_bytes(8u, 8u, mips);
    // 8x8 -> 4 blocks (64B), 4x4 -> 1 block (16B), 2x2 -> 1 block (16B), 1x1 -> 1 block (16B) = 112B.
    require(expected_bytes == 112u, "8x8 ASTC 4x4 full mip bytes must equal 112 bytes");

    std::vector<uint8_t> payload(expected_bytes);
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);

    zweinx::packs::ZastTexture src_zast{};
    src_zast.width = 8u;
    src_zast.height = 8u;
    src_zast.mip_levels = static_cast<uint8_t>(mips);
    src_zast.has_alpha = true;
    src_zast.all_pixels_opaque = true;
    src_zast.mip_data = payload;

    const std::string zast_path = "/tmp/zweinx_test_zast.iti";
    const std::string legacy_path = "/tmp/zweinx_test_legacy.iti";
    require(zweinx::packs::write_iti_zast(zast_path, src_zast), "write_iti_zast must succeed");

    zweinx::packs::ZastTexture decoded{};
    require(zweinx::packs::bmp_load_iti_zast(zast_path, decoded),
            "bmp_load_iti_zast must decode written ZAST container");
    require(decoded.width == 8u && decoded.height == 8u && decoded.mip_levels == mips &&
                decoded.has_alpha && decoded.all_pixels_opaque && decoded.mip_data == payload,
            "ZAST roundtrip fields and mip payload must match bit-identically");

    // Non-ZAST legacy ITI bytes must cleanly return false so caller falls back to JPEG/raw path.
    {
        std::vector<uint8_t> non_zast(64u, 0u);
        non_zast[0] = 0x78u;
        non_zast[1] = 0x03u;
        std::FILE* fp = std::fopen(legacy_path.c_str(), "wb");
        require(fp != nullptr, "failed to create legacy test file");
        std::fwrite(non_zast.data(), 1, non_zast.size(), fp);
        std::fclose(fp);
    }
    zweinx::packs::ZastTexture dummy{};
    require(!zweinx::packs::bmp_load_iti_zast(legacy_path, dummy),
            "bmp_load_iti_zast must reject legacy non-ZAST ITI data");
    std::remove(zast_path.c_str());
    std::remove(legacy_path.c_str());

    // 2. ThreadedRhiBackend FIFO execution + ASTC upload + D3D9Hle::try_create_astc_texture_00483050.
    class RecordingAstcBackend final : public zweinx::rhi::Backend {
    public:
        std::vector<std::string> log;
        uint32_t next_buf = 1;
        uint32_t next_tex = 1;
        uint32_t last_mips = 0;
        bool last_opaque = false;
        size_t last_mip_bytes = 0;
        zweinx::rhi::TextureHandle last_astc_handle = 0;
        zweinx::rhi::TextureHandle last_bound_tex = 0;
        std::vector<zweinx::rhi::TextureHandle> destroyed_textures;

        bool init(uint32_t, uint32_t) override { log.push_back("init"); return true; }
        bool supports_astc() const override { return true; }
        void shutdown() override { log.push_back("shutdown"); }
        void begin_frame() override { log.push_back("begin"); }
        void end_frame_and_present() override { log.push_back("present"); }
        void set_viewport(const zweinx::rhi::Viewport&) override {}
        void clear(uint32_t, uint32_t, float, uint8_t) override {}
        zweinx::rhi::BufferHandle create_buffer(size_t, bool, bool) override { return next_buf++; }
        void update_buffer(zweinx::rhi::BufferHandle, size_t, const void*, size_t) override { log.push_back("up_buf"); }
        void destroy_buffer(zweinx::rhi::BufferHandle) override {}
        zweinx::rhi::TextureHandle create_texture(uint32_t, uint32_t, zweinx::rhi::TextureFormat, bool) override {
            return next_tex++;
        }
        zweinx::rhi::TextureHandle create_texture_mips(uint32_t, uint32_t, uint32_t mips_in,
                                                       zweinx::rhi::TextureFormat fmt, bool opaque) override {
            if (fmt != zweinx::rhi::TextureFormat::ASTC_4x4) return 0u;
            last_mips = mips_in;
            last_opaque = opaque;
            log.push_back("create_astc");
            last_astc_handle = next_tex++;
            return last_astc_handle;
        }
        void update_texture(zweinx::rhi::TextureHandle, const void*, size_t) override {}
        void update_texture_mips(zweinx::rhi::TextureHandle, const void*, size_t sz,
                                 uint32_t mips_in, bool opaque) override {
            last_mip_bytes = sz;
            last_mips = mips_in;
            last_opaque = opaque;
            log.push_back("up_astc");
        }
        bool read_texture(zweinx::rhi::TextureHandle, uint8_t*, size_t) override { return false; }
        void destroy_texture(zweinx::rhi::TextureHandle h) override { destroyed_textures.push_back(h); }
        void set_render_target(zweinx::rhi::TextureHandle, zweinx::rhi::TextureHandle) override {}
        zweinx::rhi::ShaderHandle load_shader_pair(uint32_t, uint32_t) override { return 1u; }
        void bind_shaders(zweinx::rhi::ShaderHandle) override {}
        void set_vs_constants(uint32_t, const float*, uint32_t) override {}
        void set_ps_constants(uint32_t, const float*, uint32_t) override {}
        void set_blend_state(const zweinx::rhi::BlendState&) override {}
        void set_depth_state(const zweinx::rhi::DepthState&) override {}
        void set_cull_mode(uint8_t, bool) override {}
        void bind_texture(uint32_t, zweinx::rhi::TextureHandle h) override { last_bound_tex = h; }
        void set_sampler_wrap(uint32_t, uint8_t, uint8_t) override {}
        void set_sampler_filter(uint32_t, bool, bool) override {}
        void draw_indexed(zweinx::rhi::PrimitiveTopology, zweinx::rhi::BufferHandle, uint32_t,
                          zweinx::rhi::BufferHandle, uint32_t, uint32_t, int32_t,
                          zweinx::rhi::VertexLayout, bool) override {
            log.push_back("draw");
        }
    };

    auto rec = std::make_unique<RecordingAstcBackend>();
    auto* rec_ptr = rec.get();
    zweinx::rhi::ThreadedRhiBackend threaded(std::move(rec), 1);
    require(threaded.init(1280u, 720u), "ThreadedRhiBackend::init must succeed");
    require(threaded.supports_astc(), "ThreadedRhiBackend must forward supports_astc()");

    const auto vb = threaded.create_buffer(64u, true, false);
    const auto ib = threaded.create_buffer(12u, true, true);
    const uint8_t dummy_vb[16]{};
    threaded.begin_frame();
    threaded.update_buffer(vb, 0u, dummy_vb, sizeof(dummy_vb));
    threaded.draw_indexed(zweinx::rhi::PrimitiveTopology::TriangleList, vb, 16u, ib, 3u);
    threaded.end_frame_and_present();
    threaded.flush();

    require(rec_ptr->log.size() == 5u &&
                rec_ptr->log[0] == "init" && rec_ptr->log[1] == "begin" &&
                rec_ptr->log[2] == "up_buf" && rec_ptr->log[3] == "draw" &&
                rec_ptr->log[4] == "present",
            "ThreadedRhiBackend must execute commands in strict FIFO order");

    // Test D3D9Hle::try_create_astc_texture_00483050 end-to-end through ThreadedRhiBackend.
    zweinx::runtime::GuestArena arena;
    uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
    zweinx::runtime::Vfs vfs;
    zweinx::hle::D3D9Hle d3d9(arena, &threaded);
    zweinx::hle::Win32Hle win32(arena, vfs, d3d9);
    zweinx::runtime::GuestCtx com_ctx{};
    com_ctx.esp = zweinx::runtime::GuestArena::kStackTop - 0x400u;
    auto call_com = [&](uint32_t obj_va, uint32_t slot, std::initializer_list<uint32_t> args) -> uint32_t {
        const uint32_t vtbl = zweinx::runtime::mem_r32(mem, obj_va);
        const uint32_t fn_va = zweinx::runtime::mem_r32(mem, vtbl + slot * 4u);
        std::vector<uint32_t> a(args);
        for (auto it = a.rbegin(); it != a.rend(); ++it) {
            zweinx::runtime::push32(&com_ctx, mem, *it);
        }
        zweinx::runtime::push32(&com_ctx, mem, obj_va);
        zweinx::runtime::push32(&com_ctx, mem, 0x00401000u);
        win32.dispatch_indirect(com_ctx, fn_va);
        return com_ctx.eax;
    };
    const uint32_t d3d_va = d3d9.create_d3d9(32u);
    const uint32_t pp_va = arena.guest_heap_alloc(64u, 16u);
    const uint32_t com_out_va = arena.guest_heap_alloc(16u, 16u);
    zweinx::runtime::mem_w32(mem, pp_va + 0u, 1280u);
    zweinx::runtime::mem_w32(mem, pp_va + 4u, 720u);
    require(call_com(d3d_va, 16u, {0u, 1u, 0u, 0u, pp_va, com_out_va}) == 0u, "CreateDevice failed");
    const uint32_t dev_va = zweinx::runtime::mem_r32(mem, com_out_va);
    const uint32_t tex_obj = arena.guest_heap_alloc(64u, 16u);
    const uint32_t rgb_va = arena.guest_heap_alloc(64u, 16u);
    const uint32_t alpha_va = arena.guest_heap_alloc(64u, 16u);
    zweinx::runtime::mem_w32(mem, 0x02d8b5ccu, dev_va);
    zweinx::runtime::mem_w32(mem, 0x005d8990u, 2u);
    d3d9.register_pending_astc(rgb_va, alpha_va, std::move(decoded));
    require(d3d9.try_create_astc_texture_00483050(mem, tex_obj, 8u, 8u, rgb_va, alpha_va, 1u),
            "try_create_astc_texture_00483050 must succeed for registered ZAST texture");
    threaded.flush();
    const uint32_t astc_va = zweinx::runtime::mem_r32(mem, tex_obj + 0x00u);
    const uint32_t slot_idx = zweinx::runtime::mem_r32(mem, tex_obj + 0x14u);
    require(astc_va != 0u && slot_idx < 0x640u, "tex_obj+0x00 and slot_idx must be valid");
    require(zweinx::runtime::mem_r32(mem, 0x02d89b60u + 4u * slot_idx) == astc_va,
            "VRAM cache slot 0x02d89b60[slot] must be pre-populated with the ASTC COM texture");
    require(zweinx::runtime::mem_r32(mem, 0x02d88260u + 4u * slot_idx) == expected_bytes &&
                zweinx::runtime::mem_r32(mem, 0x02d8b820u) == expected_bytes,
            "VRAM cache byte accounting must match ASTC mip payload size");
    require(zweinx::runtime::mem_r32(mem, tex_obj + 0x08u) == 8u &&
                zweinx::runtime::mem_r32(mem, tex_obj + 0x0cu) == 8u,
            "tex_obj width/height must be populated");
    require(zweinx::runtime::mem_r32(mem, tex_obj + 0x1cu) == 212u, "tex_obj fmt_code must match sub_00483050");
    require(rec_ptr->last_mips == 4u && rec_ptr->last_opaque && rec_ptr->last_mip_bytes == expected_bytes,
            "ASTC mip chain must reach backend through ThreadedRhiBackend");
    const auto astc_rh = rec_ptr->last_astc_handle;

    // Simulate LRU eviction of 0x02d89b60[slot] (Release #1), then binder slow-path
    // CreateTexture(D3DPOOL_DEFAULT) + UpdateTexture(astc_va, dst_va) + SetTexture(0, dst_va).
    require(call_com(astc_va, 2u, {}) == 1u, "Eviction Release must drop ref_count from 2 to 1 without freeing ASTC");
    threaded.flush();
    require(rec_ptr->destroyed_textures.empty(), "ASTC RHI texture must stay alive after cache-slot eviction");

    require(call_com(dev_va, 23u, {8u, 8u, 4u, 0u, 21u, 0u, com_out_va, 0u}) == 0u,
            "Binder CreateTexture(D3DPOOL_DEFAULT) failed");
    const uint32_t dst_va = zweinx::runtime::mem_r32(mem, com_out_va);
    require(dst_va != 0u && dst_va != astc_va, "CreateTexture must allocate distinct dst COM texture");
    require(call_com(dev_va, 31u, {astc_va, dst_va}) == 0u, "UpdateTexture(ASTC -> dst) failed");
    d3d9.set_texture_fast(0u, dst_va);
    threaded.flush();
    require(rec_ptr->last_bound_tex == astc_rh,
            "UpdateTexture(ASTC -> dst) must adopt the ASTC RHI texture handle on dst");
    require(rec_ptr->destroyed_textures.size() == 1u && rec_ptr->destroyed_textures[0] != astc_rh,
            "UpdateTexture(ASTC -> dst) must destroy the discarded empty RGBA8 texture");

    // Simulate sub_00483f20 teardown: Release(dst_va) then Release(astc_va).
    require(call_com(dst_va, 2u, {}) == 0u, "Release(dst_va) must drop dst refcount to 0");
    threaded.flush();
    require(rec_ptr->destroyed_textures.size() == 1u,
            "Releasing dst_va alone must keep shared ASTC RHI texture alive while astc_va holds a ref");
    require(call_com(astc_va, 2u, {}) == 0u, "Release(astc_va) must drop final refcount to 0");
    threaded.flush();
    require(rec_ptr->destroyed_textures.size() == 2u && rec_ptr->destroyed_textures[1] == astc_rh,
            "Final Release must destroy the shared ASTC RHI texture exactly once");
    threaded.shutdown();

    // 3. Native scene helpers: fast_sub_00478850 (scale extract) & fast_sub_00474ae0 (frustum sphere test).
    zweinx::runtime::GuestCtx ctx{};
    ctx.esp = zweinx::runtime::GuestArena::kStackTop - 0x400u;
    const uint32_t mat_va = arena.guest_heap_alloc(64u, 16u);
    const uint32_t out_va = arena.guest_heap_alloc(16u, 16u);
    const float mat_scale[16] = {
        3.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 4.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 5.0f, 0.0f,
        9.0f, 8.0f, 7.0f, 1.0f,
    };
    std::memcpy(arena.ptr(mat_va), mat_scale, sizeof(mat_scale));
    ctx.ecx = mat_va;
    zweinx::runtime::push32(&ctx, mem, out_va);
    zweinx::runtime::push32(&ctx, mem, 0xdeadbeefu);
    zweinx::runtime::fast_sub_00478850(&ctx, mem);
    require(std::fabs(zweinx::runtime::mem_rf32(mem, out_va + 0u) - 3.0f) < 1e-4f &&
                std::fabs(zweinx::runtime::mem_rf32(mem, out_va + 4u) - 4.0f) < 1e-4f &&
                std::fabs(zweinx::runtime::mem_rf32(mem, out_va + 8u) - 5.0f) < 1e-4f &&
                std::fabs(zweinx::runtime::mem_rf32(mem, out_va + 12u) - 0.0f) < 1e-4f,
            "fast_sub_00478850 must extract 3-axis scale with w=0");

    const uint32_t id_va = arena.guest_heap_alloc(64u, 16u);
    const float id_mat[16] = {
        1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1
    };
    std::memcpy(arena.ptr(id_va), id_mat, sizeof(id_mat));
    const uint32_t sph_in = arena.guest_heap_alloc(16u, 16u);
    zweinx::runtime::mem_wf32(mem, sph_in + 0u, 0.0f);
    zweinx::runtime::mem_wf32(mem, sph_in + 4u, 0.0f);
    zweinx::runtime::mem_wf32(mem, sph_in + 8u, 0.5f);
    uint32_t rad_bits = 0;
    const float rad = 0.2f;
    std::memcpy(&rad_bits, &rad, 4u);
    zweinx::runtime::push32(&ctx, mem, rad_bits);
    zweinx::runtime::push32(&ctx, mem, id_va);
    zweinx::runtime::push32(&ctx, mem, sph_in);
    zweinx::runtime::push32(&ctx, mem, 0xdeadbeefu);
    zweinx::runtime::fast_sub_00474ae0(&ctx, mem);
    require(ctx.eax == 1u, "fast_sub_00474ae0 must classify inside-frustum sphere as visible");

    zweinx::runtime::mem_wf32(mem, sph_in + 0u, 5.0f);
    zweinx::runtime::push32(&ctx, mem, rad_bits);
    zweinx::runtime::push32(&ctx, mem, id_va);
    zweinx::runtime::push32(&ctx, mem, sph_in);
    zweinx::runtime::push32(&ctx, mem, 0xdeadbeefu);
    zweinx::runtime::fast_sub_00474ae0(&ctx, mem);
    require(ctx.eax == 0u, "fast_sub_00474ae0 must cull outside-frustum sphere");

    // 4. Manual camera rotation gate (0x0053031f): unlocked in active gameplay, blocked in menus/events/dialogue/gadgets/transitions.
    zweinx::runtime::mem_w32(mem, 0x036262a8u, 0u);
    zweinx::runtime::mem_w8(mem, 0x036263a0u, 0u);
    zweinx::runtime::mem_w32(mem, 0x036261bcu, 0u);
    zweinx::runtime::mem_w32(mem, 0x036261c4u, 0u);
    zweinx::runtime::mem_w32(mem, 0x03626370u, 0u);
    zweinx::runtime::mem_w32(mem, 0x0362635cu, 0u);
    require(zweinx::runtime::allow_manual_camera_0053031f(mem),
            "manual camera rotation must be allowed during normal gameplay even when dev flag 0x36262a8 == 0");
    zweinx::runtime::mem_w8(mem, 0x036263a0u, 1u);
    require(!zweinx::runtime::allow_manual_camera_0053031f(mem),
            "manual camera rotation must be blocked while menu is open (0x36263a0 != 0)");
    zweinx::runtime::mem_w8(mem, 0x036263a0u, 0u);
    zweinx::runtime::mem_w32(mem, 0x036261c4u, 1u);
    require(!zweinx::runtime::allow_manual_camera_0053031f(mem),
            "manual camera rotation must be blocked during dialogue (0x36261c4 != 0)");
    zweinx::runtime::mem_w32(mem, 0x036261c4u, 0u);
    zweinx::runtime::mem_w32(mem, 0x0362635cu, 15u);
    require(!zweinx::runtime::allow_manual_camera_0053031f(mem),
            "manual camera rotation must be blocked during camera zone transition (0x362635c != 0)");
    zweinx::runtime::mem_w32(mem, 0x0362635cu, 0u);

    std::cout << "[PASS] ZAST ASTC container + ThreadedRhiBackend FIFO + fast_scene + manual camera gate verified\n";
}

} // namespace

int main(int argc, char** argv) {
    test_exec_unpack_synthetic_bitexact();
    test_fast_sub_0040f790_entity_filter();
    test_portable_tv_camera_guard();
    test_guest_arena_capacity_and_d3d9_oom_safety();
    test_30hz_subgate_60fps_phase_lock();
    test_deko3d_sampler_and_opaque_draw_policy();
    test_zast_astc_container_and_threaded_rhi_and_fast_scene();

    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <path-to-Zwei-The-Ilvard-Insurrection>\n";
        return 1;
    }
    const std::string game_dir = argv[1];

    // 1. VFS case-insensitive mount & Zwei2.def
    zweinx::runtime::Vfs vfs;
    assert(vfs.mount_directory(game_dir));
    assert(vfs.indexed_file_count() > 9000);
    std::cout << "[PASS] Vfs indexed " << vfs.indexed_file_count() << " real game files\n";

    assert(vfs.resolve("SYS\\ddfont8s.dat").has_value());
    assert(vfs.resolve("sys\\TitleW_hd.itm").has_value());
    assert(vfs.resolve("SYS_J\\text01.itm").has_value());
    assert(vfs.resolve("chr\\obx0300.iti").has_value());
    assert(vfs.resolve("eff\\ef_4032.iti").has_value());
    assert(vfs.resolve("SYS\\cation01.mmv").has_value());

    zweinx::runtime::Zwei2Config cfg;
    assert(vfs.load_zwei2_def(cfg));
    assert(cfg.game_fps == 60);
    assert(cfg.hd_assets == 1);
    assert(cfg.hd_fonts == 1);
    std::cout << "[PASS] Zwei2.def parsed: " << cfg.resolution_w << "x" << cfg.resolution_h
              << " GAMEFPS=" << cfg.game_fps << " HDASSETS=" << cfg.hd_assets << "\n";

    // 2. GuestArena PE32 load of real ZWEI2PDX9.exe
    zweinx::runtime::GuestArena arena;
    std::string err;
    const auto exe_path = vfs.resolve("ZWEI2PDX9.exe");
    assert(exe_path.has_value());
    assert(arena.load_pe32(*exe_path, err));
    assert(arena.image_base() == 0x00400000u);
    assert(arena.sections().size() >= 7);

    bool found_d3d9 = false, found_d3dx9 = false, found_dinput = false, found_steam_delay = false;
    for (const auto& imp : arena.imports()) {
        if (imp.dll_name == "d3d9.dll" && imp.func_name == "Direct3DCreate9") found_d3d9 = true;
        if (imp.dll_name == "d3dx9_43.dll" && imp.func_name == "D3DXAssembleShader") found_d3dx9 = true;
        if (imp.dll_name == "DINPUT8.dll" && imp.func_name == "DirectInput8Create") found_dinput = true;
        if (imp.dll_name == "steam_api.dll" && imp.delay_load) found_steam_delay = true;
    }
    assert(found_d3d9 && found_d3dx9 && found_dinput && found_steam_delay);

    const uint32_t alloc_va = arena.guest_heap_alloc(4096);
    assert(alloc_va >= 0x04000000u && arena.in_bounds(alloc_va, 4096));
    std::cout << "[PASS] GuestArena loaded ZWEI2PDX9.exe: EP=0x" << std::hex << arena.entry_point_va()
              << std::dec << " sections=" << arena.sections().size()
              << " imports=" << arena.imports().size() << "\n";

    // 3. Packs::bmp_load_iti on real RGB (0x378) and RGB+Alpha (0x379) game textures
    zweinx::packs::ItiImage iti_rgb;
    assert(zweinx::packs::bmp_load_iti(*vfs.resolve("chr\\obx0300.iti"), iti_rgb, false));
    assert(!iti_rgb.has_alpha && iti_rgb.width > 0 && iti_rgb.height > 0);
    assert(iti_rgb.rgb.size() == static_cast<size_t>(iti_rgb.width) * iti_rgb.height * 3);
    std::cout << "[PASS] BMPLoad RGB .iti (obx0300.iti): " << iti_rgb.width << "x" << iti_rgb.height << "\n";

    zweinx::packs::ItiImage iti_rgba;
    assert(zweinx::packs::bmp_load_iti(*vfs.resolve("eff\\ef_4032.iti"), iti_rgba, false));
    assert(iti_rgba.has_alpha && iti_rgba.width > 0 && iti_rgba.height > 0);
    assert(iti_rgba.rgb.size() == static_cast<size_t>(iti_rgba.width) * iti_rgba.height * 3);
    assert(iti_rgba.alpha_rgb.size() == static_cast<size_t>(iti_rgba.width) * iti_rgba.height * 3);
    std::cout << "[PASS] BMPLoad RGBA .iti (ef_4032.iti): " << iti_rgba.width << "x" << iti_rgba.height << "\n";

    // 4. Verify real data/SYS/*.mmv MV headers and Packs::Mmv3Decoder with real JPEG frames
    std::vector<uint8_t> mv_bytes;
    assert(vfs.read_file("SYS\\cation01.mmv", mv_bytes) && mv_bytes.size() > 8);
    assert(mv_bytes[0] == 'M' && mv_bytes[1] == 'V');
    const uint16_t mv_w = static_cast<uint16_t>(mv_bytes[2]) | (static_cast<uint16_t>(mv_bytes[3]) << 8);
    const uint16_t mv_h = static_cast<uint16_t>(mv_bytes[4]) | (static_cast<uint16_t>(mv_bytes[5]) << 8);
    assert(mv_w == 320 && mv_h == 240);
    std::cout << "[PASS] Real MV header verified (cation01.mmv: " << mv_w << "x" << mv_h << ")\n";

    // Build a real 2-frame MMV3 container from assets/icon.jpg and decode via Mmv3Decoder
    std::FILE* jpg_fp = std::fopen("assets/icon.jpg", "rb");
    assert(jpg_fp != nullptr);
    std::fseek(jpg_fp, 0, SEEK_END);
    const long jpg_sz = std::ftell(jpg_fp);
    std::fseek(jpg_fp, 0, SEEK_SET);
    std::vector<uint8_t> jpg_data(static_cast<size_t>(jpg_sz));
    assert(std::fread(jpg_data.data(), 1, jpg_data.size(), jpg_fp) == jpg_data.size());
    std::fclose(jpg_fp);

    const std::string mmv3_tmp = "/tmp/zweinx_mmv3_test.mmv";
    std::FILE* out_fp = std::fopen(mmv3_tmp.c_str(), "wb");
    assert(out_fp != nullptr);
    auto write_u32 = [&](uint32_t v) {
        uint8_t b[4] = {
            static_cast<uint8_t>(v & 0xffu),
            static_cast<uint8_t>((v >> 8) & 0xffu),
            static_cast<uint8_t>((v >> 16) & 0xffu),
            static_cast<uint8_t>((v >> 24) & 0xffu),
        };
        std::fwrite(b, 1, 4, out_fp);
    };
    write_u32(0x33564d4du);
    write_u32(2u);
    const uint32_t next1 = 8u + 4u + static_cast<uint32_t>(jpg_data.size());
    write_u32(next1);
    std::fwrite(jpg_data.data(), 1, jpg_data.size(), out_fp);
    const uint32_t next2 = next1 + 4u + static_cast<uint32_t>(jpg_data.size());
    write_u32(next2);
    std::fwrite(jpg_data.data(), 1, jpg_data.size(), out_fp);
    write_u32(0u);
    std::fclose(out_fp);

    zweinx::packs::Mmv3Decoder mmv;
    assert(mmv.open(mmv3_tmp));
    zweinx::packs::Mmv3Frame frame;
    int decoded_frames = 0;
    while (mmv.decode_next_frame(frame)) {
        assert(frame.width == 256 && frame.height == 256);
        assert(frame.rgb565.size() == 256u * 256u);
        ++decoded_frames;
    }
    mmv.close();
    std::remove(mmv3_tmp.c_str());
    assert(decoded_frames == 2);
    std::cout << "[PASS] MMV3 decoded " << decoded_frames << " real MJPEG frames ("
              << frame.width << "x" << frame.height << " RGB565)\n";

    // 5. Real DirectSound HLE + Mixer integration test:
    //    - IEEE float32 WAV (wFormatTag=3, 32-bit, like ZSE_0141.itm)
    //    - DuplicateSoundBuffer refcounted lifetime when orig is evicted/released while dup plays
    //    - GetVolume / GetPan / GetFrequency & SetFrequency(0) restore
    {
        zweinx::hle::D3D9Hle d3d9(arena, nullptr);
        zweinx::hle::Win32Hle win32(arena, vfs, d3d9);
        win32.bind_imports_from_arena();

        uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
        zweinx::runtime::GuestCtx ctx{};
        ctx.esp = zweinx::runtime::GuestArena::kStackTop - 0x400u;

        auto call_com = [&](uint32_t obj_va, uint32_t slot, std::initializer_list<uint32_t> args) -> uint32_t {
            const uint32_t vtbl = zweinx::runtime::mem_r32(mem, obj_va);
            const uint32_t fn_va = zweinx::runtime::mem_r32(mem, vtbl + slot * 4u);
            std::vector<uint32_t> a(args);
            for (auto it = a.rbegin(); it != a.rend(); ++it) {
                zweinx::runtime::push32(&ctx, mem, *it);
            }
            zweinx::runtime::push32(&ctx, mem, obj_va);
            zweinx::runtime::push32(&ctx, mem, 0x00401000u);
            win32.dispatch_indirect(ctx, fn_va);
            return ctx.eax;
        };

        // Create IDirectSound via DSOUND.dll ordinal #1 (DirectSoundCreate)
        uint32_t dsound_iat_va = 0;
        for (const auto& imp : arena.imports()) {
            if (imp.dll_name == "DSOUND.dll" && imp.by_ordinal && imp.ordinal == 1) {
                dsound_iat_va = imp.iat_va;
                break;
            }
        }
        assert(dsound_iat_va != 0);
        const uint32_t p_ds_out = arena.guest_heap_alloc(16, 16);
        const uint32_t dsound_stub = zweinx::runtime::mem_r32(mem, dsound_iat_va);
        zweinx::runtime::push32(&ctx, mem, 0u);
        zweinx::runtime::push32(&ctx, mem, p_ds_out);
        zweinx::runtime::push32(&ctx, mem, 0u);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_indirect(ctx, dsound_stub);
        assert(ctx.eax == 0u);
        const uint32_t ds_va = zweinx::runtime::mem_r32(mem, p_ds_out);
        assert(ds_va != 0u);

        // Build DSBUFFERDESC + WAVEFORMATEX for 48kHz mono 32-bit IEEE float (wFormatTag=3)
        constexpr uint32_t kNumFrames = 256u;
        constexpr uint32_t kBufBytes = kNumFrames * 4u;
        const uint32_t wfx_va = arena.guest_heap_alloc(32, 16);
        zweinx::runtime::mem_w16(mem, wfx_va + 0u, 3u);          // WAVE_FORMAT_IEEE_FLOAT
        zweinx::runtime::mem_w16(mem, wfx_va + 2u, 1u);          // mono
        zweinx::runtime::mem_w32(mem, wfx_va + 4u, 48000u);      // 48kHz
        zweinx::runtime::mem_w32(mem, wfx_va + 8u, 48000u * 4u); // nAvgBytesPerSec
        zweinx::runtime::mem_w16(mem, wfx_va + 12u, 4u);         // nBlockAlign
        zweinx::runtime::mem_w16(mem, wfx_va + 14u, 32u);        // wBitsPerSample
        zweinx::runtime::mem_w16(mem, wfx_va + 16u, 0u);         // cbSize

        const uint32_t desc_va = arena.guest_heap_alloc(32, 16);
        zweinx::runtime::mem_w32(mem, desc_va + 0u, 20u);
        zweinx::runtime::mem_w32(mem, desc_va + 4u, 0x000000e0u); // CTRL_FREQ|PAN|VOL
        zweinx::runtime::mem_w32(mem, desc_va + 8u, kBufBytes);
        zweinx::runtime::mem_w32(mem, desc_va + 12u, 0u);
        zweinx::runtime::mem_w32(mem, desc_va + 16u, wfx_va);

        const uint32_t p_orig_out = arena.guest_heap_alloc(16, 16);
        assert(call_com(ds_va, 3, {desc_va, p_orig_out, 0u}) == 0u);
        const uint32_t orig_va = zweinx::runtime::mem_r32(mem, p_orig_out);
        assert(orig_va != 0u);

        // Lock orig and write constant +0.5f float32 PCM samples
        const uint32_t p_lock_vars = arena.guest_heap_alloc(32, 16);
        assert(call_com(orig_va, 11, {0u, kBufBytes, p_lock_vars + 0u, p_lock_vars + 4u,
                                      p_lock_vars + 8u, p_lock_vars + 12u, 0u}) == 0u);
        const uint32_t pcm_va = zweinx::runtime::mem_r32(mem, p_lock_vars + 0u);
        const uint32_t pcm_len = zweinx::runtime::mem_r32(mem, p_lock_vars + 4u);
        assert(pcm_va != 0u && pcm_len == kBufBytes);
        for (uint32_t i = 0; i < kNumFrames; ++i) {
            zweinx::runtime::mem_wf32(mem, pcm_va + i * 4u, 0.5f);
        }
        assert(call_com(orig_va, 19, {pcm_va, pcm_len, 0u, 0u}) == 0u);

        // Duplicate orig -> dup, then Release orig (LRU eviction while dup still plays!)
        const uint32_t p_dup_out = arena.guest_heap_alloc(16, 16);
        assert(call_com(ds_va, 5, {orig_va, p_dup_out}) == 0u);
        const uint32_t dup_va = zweinx::runtime::mem_r32(mem, p_dup_out);
        assert(dup_va != 0u);
        assert(call_com(orig_va, 2, {}) == 0u); // orig released

        // Allocate same-size heap block and poison it; must NOT alias dup's shared PCM buffer
        const uint32_t poison_va = arena.guest_heap_alloc(kBufBytes, 16);
        assert(poison_va != pcm_va);
        std::memset(arena.ptr(poison_va), 0x7f, kBufBytes);

        // Check GetFrequency / SetFrequency(0) restore & Play dup
        assert(call_com(dup_va, 17, {24000u}) == 0u);
        assert(call_com(dup_va, 8, {p_lock_vars + 0u}) == 0u);
        assert(zweinx::runtime::mem_r32(mem, p_lock_vars + 0u) == 24000u);
        assert(call_com(dup_va, 17, {0u}) == 0u); // DSBFREQUENCY_ORIGINAL
        assert(call_com(dup_va, 8, {p_lock_vars + 0u}) == 0u);
        assert(zweinx::runtime::mem_r32(mem, p_lock_vars + 0u) == 48000u);

        assert(call_com(dup_va, 12, {0u, 0u, 0u}) == 0u);
        std::vector<int16_t> mixed(64u * 2u, 0);
        win32.audio_mixer().mix_interleaved_s16(mixed.data(), 64u, 48000u);
        for (uint32_t i = 0; i < 64u; ++i) {
            // +0.5f -> ~16383 on both L and R; float32 misread as s16 would be 0 and +16128 alternating!
            assert(std::abs(mixed[i * 2u + 0u] - 16383) <= 2);
            assert(std::abs(mixed[i * 2u + 1u] - 16383) <= 2);
        }
        assert(call_com(dup_va, 2, {}) == 0u);
        std::cout << "[PASS] DirectSound float32 + DuplicateSoundBuffer refcount + SetFrequency(0)\n";

        // Verify VirtualAlloc(MEM_RESERVE) + VirtualAlloc(addr, MEM_COMMIT) commits in-place without leaking.
        auto require = [](bool cond, const char* msg) {
            if (!cond) {
                std::cerr << "[FAIL] " << msg << "\n";
                std::abort();
            }
        };
        uint32_t va_iat = 0, vf_iat = 0;
        for (const auto& imp : arena.imports()) {
            if (imp.func_name == "VirtualAlloc") va_iat = imp.iat_va;
            else if (imp.func_name == "VirtualFree") vf_iat = imp.iat_va;
        }
        require(va_iat != 0 && vf_iat != 0, "VirtualAlloc/VirtualFree IAT entries missing");
        const uint32_t used_before = arena.heap_used_bytes();
        zweinx::runtime::push32(&ctx, mem, 0x04u);   // PAGE_READWRITE
        zweinx::runtime::push32(&ctx, mem, 0x2000u); // MEM_RESERVE
        zweinx::runtime::push32(&ctx, mem, 0x10000u);// 64 KiB
        zweinx::runtime::push32(&ctx, mem, 0u);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, va_iat);
        const uint32_t res_va = ctx.eax;
        require(res_va != 0u, "VirtualAlloc(MEM_RESERVE) returned null");
        const uint32_t used_after_reserve = arena.heap_used_bytes();
        require(used_after_reserve >= used_before + 0x10000u, "VirtualAlloc(MEM_RESERVE) did not reserve memory");

        zweinx::runtime::push32(&ctx, mem, 0x04u);   // PAGE_READWRITE
        zweinx::runtime::push32(&ctx, mem, 0x1000u); // MEM_COMMIT
        zweinx::runtime::push32(&ctx, mem, 0x8000u); // 32 KiB
        zweinx::runtime::push32(&ctx, mem, res_va + 0x8000u);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, va_iat);
        require(ctx.eax == res_va + 0x8000u, "VirtualAlloc(MEM_COMMIT) must return requested address in-place");
        require(arena.heap_used_bytes() == used_after_reserve, "VirtualAlloc(MEM_COMMIT) must not leak a new block");

        zweinx::runtime::push32(&ctx, mem, 0x8000u); // MEM_RELEASE
        zweinx::runtime::push32(&ctx, mem, 0u);
        zweinx::runtime::push32(&ctx, mem, res_va);
        zweinx::runtime::push32(&ctx, mem, 0x00401000u);
        win32.dispatch_import(ctx, vf_iat);
        require(arena.heap_used_bytes() == used_before, "VirtualFree(MEM_RELEASE) did not release block");
        std::cout << "[PASS] VirtualAlloc MEM_RESERVE + MEM_COMMIT in-place reuse\n";
    }

    // Verify xmm_packssdw + xmm_packuswb button packing (sub_00480650 joyGetPosEx path)
    {
        zweinx::runtime::XmmReg a{}, b{}, c{}, d{};
        a.i32[0] = 1; a.i32[1] = 0; a.i32[2] = 1; a.i32[3] = 0; // btn1..4
        b.i32[0] = 1; b.i32[1] = 0; b.i32[2] = 1; b.i32[3] = 0; // btn5..8
        c.i32[0] = -40000; c.i32[1] = 40000; c.i32[2] = 1; c.i32[3] = 0;
        const auto p1 = zweinx::runtime::xmm_packssdw(a, b);
        const auto p2 = zweinx::runtime::xmm_packssdw(c, d);
        assert(p1.i16[0] == 1 && p1.i16[1] == 0 && p1.i16[2] == 1 && p1.i16[3] == 0);
        assert(p1.i16[4] == 1 && p1.i16[5] == 0 && p1.i16[6] == 1 && p1.i16[7] == 0);
        assert(p2.i16[0] == -32768 && p2.i16[1] == 32767 && p2.i16[2] == 1);
        const auto packed = zweinx::runtime::xmm_packuswb(p1, p2);
        assert(packed.u8[0] == 1 && packed.u8[1] == 0 && packed.u8[2] == 1 && packed.u8[3] == 0);
        assert(packed.u8[4] == 1 && packed.u8[5] == 0 && packed.u8[6] == 1 && packed.u8[7] == 0);
        assert(packed.u8[8] == 0 && packed.u8[9] == 255 && packed.u8[10] == 1);
        std::cout << "[PASS] xmm_packssdw + xmm_packuswb joystick button unpack\n";
    }

    // Verify branchless OOB memory safety + fast_inline_sub_* math & sphere-skip helpers
    {
        uint8_t* mem = arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
        zweinx::runtime::mem_w32(mem, 0x00000000u, 0xdeadbeefu);
        zweinx::runtime::mem_w64(mem, 0xffffffffu, 0x1122334455667788ull);
        assert(zweinx::runtime::mem_r32(mem, 0x00000000u) == 0u);
        assert(zweinx::runtime::mem_r64(mem, 0xffffffffu) == 0ull);
        assert(zweinx::runtime::mem_rf32(mem, 0x00000004u) == 0.0f);

        const uint32_t scratch = arena.guest_heap_alloc(512, 16);
        zweinx::runtime::GuestCtx ctx{};
        ctx.esp = zweinx::runtime::GuestArena::kStackTop - 0x200u;

        // Mat4 * Mat4 (0x00476c00) & Mat4 transpose (0x00475900)
        const uint32_t ma = scratch + 0u;
        const uint32_t mb = scratch + 64u;
        const uint32_t mo = scratch + 128u;
        const uint32_t mt = scratch + 192u;
        for (int i = 0; i < 16; ++i) {
            zweinx::runtime::mem_wf32(mem, ma + i * 4u, static_cast<float>(i + 1));
            zweinx::runtime::mem_wf32(mem, mb + i * 4u, (i % 5 == 0) ? 2.0f : 0.0f);
        }
        ctx.ecx = ma;
        zweinx::runtime::push32(&ctx, mem, mb);
        zweinx::runtime::push32(&ctx, mem, mo);
        zweinx::runtime::fast_inline_sub_00476c00(&ctx, mem);
        for (int i = 0; i < 16; ++i) {
            assert(std::fabs(zweinx::runtime::mem_rf32(mem, mo + i * 4u) - static_cast<float>((i + 1) * 2)) < 1e-5f);
        }
        zweinx::runtime::push32(&ctx, mem, ma);
        zweinx::runtime::push32(&ctx, mem, mt);
        zweinx::runtime::fast_inline_sub_00475900(&ctx, mem);
        ctx.esp += 8u;
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                assert(zweinx::runtime::mem_rf32(mem, mt + (r * 4 + c) * 4u) == static_cast<float>(c * 4 + r + 1));
            }
        }

        // Triangle cross product (0x0046ff80): (b - a) x (c - a)
        const uint32_t va = scratch + 256u;
        const uint32_t vb = scratch + 272u;
        const uint32_t vc = scratch + 288u;
        const uint32_t vo = scratch + 304u;
        zweinx::runtime::mem_wf32(mem, va + 0u, 1.0f); zweinx::runtime::mem_wf32(mem, va + 4u, 2.0f); zweinx::runtime::mem_wf32(mem, va + 8u, 3.0f);
        zweinx::runtime::mem_wf32(mem, vb + 0u, 2.0f); zweinx::runtime::mem_wf32(mem, vb + 4u, 2.0f); zweinx::runtime::mem_wf32(mem, vb + 8u, 3.0f);
        zweinx::runtime::mem_wf32(mem, vc + 0u, 1.0f); zweinx::runtime::mem_wf32(mem, vc + 4u, 3.0f); zweinx::runtime::mem_wf32(mem, vc + 8u, 3.0f);
        zweinx::runtime::push32(&ctx, mem, vc);
        zweinx::runtime::push32(&ctx, mem, va);
        zweinx::runtime::push32(&ctx, mem, vb);
        zweinx::runtime::push32(&ctx, mem, vo);
        zweinx::runtime::fast_inline_sub_0046ff80(&ctx, mem);
        ctx.esp += 16u;
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, vo + 0u)) < 1e-5f);
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, vo + 4u)) < 1e-5f);
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, vo + 8u) - 1.0f) < 1e-5f);

        // Vec3 normalize cdecl wrapper (0x00474fb0)
        const uint32_t vn_in = scratch + 320u;
        const uint32_t vn_out = scratch + 336u;
        zweinx::runtime::mem_wf32(mem, vn_in + 0u, 3.0f);
        zweinx::runtime::mem_wf32(mem, vn_in + 4u, 4.0f);
        zweinx::runtime::mem_wf32(mem, vn_in + 8u, 0.0f);
        zweinx::runtime::push32(&ctx, mem, vn_in);
        zweinx::runtime::push32(&ctx, mem, vn_out);
        zweinx::runtime::fast_inline_sub_00474fb0(&ctx, mem);
        ctx.esp += 8u;
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, vn_out + 0u) - 0.6f) < 1e-5f);
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, vn_out + 4u) - 0.8f) < 1e-5f);

        // Mat4 partial zero ctor (0x004704e0) preserves 0x14/0x24/0x34
        const uint32_t mz = scratch + 384u;
        std::memset(arena.ptr(mz), 0x55, 64u);
        ctx.ecx = mz;
        zweinx::runtime::fast_inline_sub_004704e0(&ctx, mem);
        assert(zweinx::runtime::mem_r32(mem, mz + 0x00u) == 0u && zweinx::runtime::mem_r32(mem, mz + 0x0cu) == 0u);
        assert(zweinx::runtime::mem_r32(mem, mz + 0x14u) == 0x55555555u);
        assert(zweinx::runtime::mem_r32(mem, mz + 0x24u) == 0x55555555u);
        assert(zweinx::runtime::mem_r32(mem, mz + 0x34u) == 0x55555555u);
        assert(zweinx::runtime::mem_r32(mem, mz + 0x3cu) == 0u);

        // sinf / cosf fast paths (0x0042da40 / 0x0042da60 / 0x0055ce80 / 0x0055d040)
        const uint32_t ang_bits = 0x3f860a92u; // ~1.0471976 rad (~pi/3)
        zweinx::runtime::push32(&ctx, mem, ang_bits);
        zweinx::runtime::fast_inline_sub_0042da40(&ctx, mem);
        assert(std::fabs(ctx.fpu_pop() - std::sin(1.0471976)) < 1e-5);
        zweinx::runtime::fast_inline_sub_0042da60(&ctx, mem);
        assert(std::fabs(ctx.fpu_pop() - std::cos(1.0471976)) < 1e-5);
        ctx.esp += 4u;

        // PlaneFromPoints (0x00471600) + PlaneDotCoordAbsNorm (0x004716e0)
        const uint32_t pl_out = scratch + 448u;
        zweinx::runtime::push32(&ctx, mem, vc);
        zweinx::runtime::push32(&ctx, mem, va);
        zweinx::runtime::push32(&ctx, mem, vb);
        zweinx::runtime::push32(&ctx, mem, pl_out);
        zweinx::runtime::fast_inline_sub_00471600(&ctx, mem);
        ctx.esp += 16u;
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, pl_out + 8u) - 1.0f) < 1e-5f);
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, pl_out + 12u) + 3.0f) < 1e-5f);
        ctx.ecx = pl_out;
        const uint32_t pt_test = scratch + 464u;
        zweinx::runtime::mem_wf32(mem, pt_test + 0u, 1.0f);
        zweinx::runtime::mem_wf32(mem, pt_test + 4u, 2.0f);
        zweinx::runtime::mem_wf32(mem, pt_test + 8u, 7.0f);
        zweinx::runtime::push32(&ctx, mem, pt_test);
        zweinx::runtime::fast_inline_sub_004716e0(&ctx, mem);
        assert(std::fabs(ctx.fpu_pop() - 4.0) < 1e-5);

        // Vec3TransformCoord (0x00477a80 / 0x00477a8c) with 2x scale matrix mb
        const uint32_t tv_out = scratch + 480u;
        zweinx::runtime::push32(&ctx, mem, mb);
        zweinx::runtime::push32(&ctx, mem, va);
        zweinx::runtime::push32(&ctx, mem, tv_out);
        zweinx::runtime::fast_inline_sub_00477a80(&ctx, mem);
        ctx.esp += 12u;
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, tv_out + 0u) - 1.0f) < 1e-5f);
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, tv_out + 4u) - 2.0f) < 1e-5f);
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, tv_out + 8u) - 3.0f) < 1e-5f);
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, tv_out + 12u) - 2.0f) < 1e-5f);

        // Vec4::set (0x00477a20) + Vec4ArrayZero (0x0042d990) + Vec3::normalize (0x00470c70)
        ctx.ecx = tv_out;
        zweinx::runtime::push32(&ctx, mem, 0x40800000u);
        zweinx::runtime::push32(&ctx, mem, 0x40400000u);
        zweinx::runtime::push32(&ctx, mem, 0x40000000u);
        zweinx::runtime::push32(&ctx, mem, 0x3f800000u);
        zweinx::runtime::fast_inline_sub_00477a20(&ctx, mem);
        assert(zweinx::runtime::mem_rf32(mem, tv_out + 0u) == 1.0f);
        assert(zweinx::runtime::mem_rf32(mem, tv_out + 12u) == 4.0f);
        ctx.ecx = tv_out;
        zweinx::runtime::push32(&ctx, mem, 1u);
        zweinx::runtime::fast_inline_sub_0042d990(&ctx, mem);
        assert(zweinx::runtime::mem_r32(mem, tv_out + 0u) == 0u && zweinx::runtime::mem_r32(mem, tv_out + 12u) == 0u);
        ctx.ecx = vn_in;
        zweinx::runtime::mem_wf32(mem, vn_in + 0u, 0.0f);
        zweinx::runtime::mem_wf32(mem, vn_in + 4u, 3.0f);
        zweinx::runtime::mem_wf32(mem, vn_in + 8u, 4.0f);
        zweinx::runtime::push32(&ctx, mem, vn_out);
        zweinx::runtime::fast_inline_sub_00470c70(&ctx, mem);
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, vn_out + 4u) - 0.6f) < 1e-5f);
        assert(std::fabs(zweinx::runtime::mem_rf32(mem, vn_out + 8u) - 0.8f) < 1e-5f);

        std::cout << "[PASS] Branchless OOB memory + fastmath NEON/inline helpers\n";
    }

    // 14. Single-press StickR recenter latch, active player yaw (Ragna/Alwen), and GPU effect/post-process policies.
    {
        zweinx::runtime::SwitchCameraStickLatch latch{};
        // Single 1-frame tap must latch recenter for 24 frames despite brief post-release thumb wobble.
        assert(latch.update(true, true, 0.35f) == ((1u << 8) | (1u << 9)));
        for (uint32_t f = 0; f < 8u; ++f) {
            assert(latch.update(false, false, 0.40f) == ((1u << 8) | (1u << 9)));
        }
        for (uint32_t f = 0; f < 16u; ++f) {
            assert(latch.update(false, false, 0.0f) == ((1u << 8) | (1u << 9)));
        }
        assert(latch.update(false, false, 0.0f) == 0u);
        // Deliberate right-stick push after release guard cancels recenter immediately.
        assert(latch.update(true, false, 0.0f) == ((1u << 8) | (1u << 9)));
        for (uint32_t f = 0; f < 8u; ++f) {
            assert(latch.update(false, false, 0.0f) == ((1u << 8) | (1u << 9)));
        }
        assert(latch.update(false, false, 0.75f) == (1u << 9));
        assert(latch.update(false, false, -0.40f) == (1u << 8));

        zweinx::runtime::GuestArena cam_arena;
        uint8_t* cam_mem = cam_arena.ptr(zweinx::runtime::GuestArena::kArenaBase);
        zweinx::runtime::mem_wf32(cam_mem, 0x034a22a4u, 1.25f);
        zweinx::runtime::mem_wf32(cam_mem, 0x034a22a4u + 0x2490u, -0.75f);
        zweinx::runtime::mem_w32(cam_mem, 0x02d03674u, 0u);
        assert(std::fabs(zweinx::runtime::active_player_camera_reset_yaw_005303dd(cam_mem) - (-1.25f)) < 1e-6f);
        zweinx::runtime::mem_w32(cam_mem, 0x02d03674u, 1u);
        assert(std::fabs(zweinx::runtime::active_player_camera_reset_yaw_005303dd(cam_mem) - 0.75f) < 1e-6f);
        zweinx::runtime::mem_w32(cam_mem, 0x02d03674u, 99u);
        assert(std::fabs(zweinx::runtime::active_player_camera_reset_yaw_005303dd(cam_mem) - (-1.25f)) < 1e-6f);

        // Transparent/blended effect sampler policy drops 4x aniso & trilinear while opaque 3D keeps both.
        const auto sp_world = zweinx::rhi::compute_deko3d_sampler_policy(false, false, false);
        assert(sp_world.linear_mip && !sp_world.nearest_mip && sp_world.max_anisotropy == 4.0f);
        const auto sp_fx = zweinx::rhi::compute_deko3d_sampler_policy(false, false, true);
        assert(!sp_fx.linear_mip && sp_fx.nearest_mip && sp_fx.max_anisotropy == 1.0f);
        const auto sp_ui = zweinx::rhi::compute_deko3d_sampler_policy(false, true, true);
        assert(!sp_ui.linear_mip && !sp_ui.nearest_mip && sp_ui.max_anisotropy == 1.0f);

        // Post-process frag_00..06 opaque detection + REVSUBTRACT no-op discard elimination.
        zweinx::rhi::Deko3dDrawAlphaState ps_fx{};
        ps_fx.ps_id = 102u;
        ps_fx.afunc = 5;
        ps_fx.aref = 0.0f;
        ps_fx.v2_alpha_one = true;
        assert(zweinx::rhi::classify_deko3d_opaque_draw(ps_fx));
        ps_fx.v2_alpha_one = false;
        assert(!zweinx::rhi::classify_deko3d_opaque_draw(ps_fx));

        zweinx::rhi::Deko3dDrawAlphaState ps_blur{};
        ps_blur.ps_id = 100u;
        ps_blur.afunc = 5;
        ps_blur.aref = 0.0f;
        ps_blur.v2_alpha_one = true;
        ps_blur.tex0_opaque = ps_blur.tex1_opaque = ps_blur.tex2_opaque = ps_blur.tex3_opaque = true;
        assert(zweinx::rhi::classify_deko3d_opaque_draw(ps_blur));
        ps_blur.tex2_opaque = false;
        assert(!zweinx::rhi::classify_deko3d_opaque_draw(ps_blur));

        zweinx::rhi::Deko3dDrawAlphaState rev_sub{};
        rev_sub.vs_id = 108u;
        rev_sub.afunc = 5;
        rev_sub.aref = 0.0f;
        rev_sub.depth_write = false;
        rev_sub.blend_enabled = true;
        rev_sub.blend_src = 5u;
        rev_sub.blend_dst = 2u;
        rev_sub.blend_op = 3u; // D3DBLENDOP_REVSUBTRACT: dst - src*a == dst when a==0
        assert(zweinx::rhi::classify_deko3d_opaque_draw(rev_sub));
        rev_sub.blend_src = 2u; // ONE/ONE is NOT a no-op when a==0
        assert(!zweinx::rhi::classify_deko3d_opaque_draw(rev_sub));
        rev_sub.vs_id = 172u; // Altena waterfall planar-clip guard must stay protected
        rev_sub.blend_src = 5u;
        assert(!zweinx::rhi::classify_deko3d_opaque_draw(rev_sub));

        std::cout << "[PASS] StickR latch + active player yaw + Deko3d effect/post-process policies\n";
    }

    return 0;
}
