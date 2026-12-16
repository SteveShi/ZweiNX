#include "hle/d3d9_hle.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace zweinx::hle {
namespace {

uint32_t arg_u32(runtime::GuestArena& arena, const runtime::GuestCtx& ctx, uint32_t index) {
    return runtime::mem_r32(arena.ptr(runtime::GuestArena::kArenaBase), ctx.esp + 4u + index * 4u);
}

void stdcall_ret(runtime::GuestArena& arena, runtime::GuestCtx& ctx, uint32_t arg_count, uint32_t ret_val) {
    uint8_t* mem = arena.ptr(runtime::GuestArena::kArenaBase);
    (void)runtime::pop32(&ctx, mem);
    ctx.esp += arg_count * 4u;
    ctx.eax = ret_val;
}

uint32_t fnv1a_32(const char* data, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(data[i]);
        h *= 16777619u;
    }
    return h;
}

uint32_t bytes_per_pixel(uint32_t d3d_fmt) {
    switch (d3d_fmt) {
        case 28: case 50: return 1;                   // A8 / L8
        case 23: case 24: case 25: case 26: return 2; // R5G6B5 / X1R5G5B5 / A1R5G5B5 / A4R4G4B4
        default: return 4;                            // A8R8G8B8 / X8R8G8B8
    }
}

uint32_t prim_to_vert_count(uint32_t prim_type, uint32_t prim_count) {
    switch (prim_type) {
        case 4: return prim_count * 3u; // D3DPT_TRIANGLELIST
        case 5: return prim_count + 2u; // D3DPT_TRIANGLESTRIP
        case 6: return prim_count + 2u; // D3DPT_TRIANGLEFAN
        default: return prim_count * 3u;
    }
}

} // namespace

D3D9Hle::D3D9Hle(runtime::GuestArena& arena, rhi::Backend* rhi_backend)
    : arena_(arena), rhi_(rhi_backend) {}

void D3D9Hle::register_shader_hash(const std::string& sha256_12, uint32_t shader_id) {
    shader_hashes_[sha256_12] = shader_id;
}

uint32_t D3D9Hle::vtable_for(ComKind kind, uint32_t slots) {
    const auto key = static_cast<uint8_t>(kind);
    auto it = vtables_.find(key);
    if (it != vtables_.end()) return it->second;

    const uint32_t vt_va = arena_.guest_heap_alloc(slots * 4u, 16);
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    for (uint32_t i = 0; i < slots; ++i) {
        const uint32_t stub = next_stub_va_;
        next_stub_va_ += 4u;
        stub_map_[stub] = {kind, i};
        runtime::mem_w32(mem, vt_va + i * 4u, stub);
    }
    vtables_[key] = vt_va;
    return vt_va;
}

uint32_t D3D9Hle::alloc_com_object(ComKind kind, uint32_t vtable_slots) {
    const uint32_t vt_va = vtable_for(kind, vtable_slots);
    const uint32_t obj_va = arena_.guest_heap_alloc(16, 16);
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    runtime::mem_w32(mem, obj_va, vt_va);

    ComObject obj{};
    obj.kind = kind;
    obj.guest_va = obj_va;
    objects_[obj_va] = obj;
    return obj_va;
}

void D3D9Hle::fill_device_caps(uint32_t pcaps) {
    if (!arena_.in_bounds(pcaps, 304)) return;
    std::memset(arena_.ptr(pcaps), 0, 304);
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    runtime::mem_w32(mem, pcaps + 0x00, 1);          // D3DDEVTYPE_HAL
    runtime::mem_w32(mem, pcaps + 0x0c, 0x00020000u); // DevCaps
    runtime::mem_w32(mem, pcaps + 0x10, 0x00010000u); // PrimitiveMiscCaps
    runtime::mem_w32(mem, pcaps + 0x14, 0x000000ffu); // RasterCaps
    runtime::mem_w32(mem, pcaps + 0x18, 0xffu);       // ZCmpCaps
    runtime::mem_w32(mem, pcaps + 0x1c, 0x1fffu);     // SrcBlendCaps
    runtime::mem_w32(mem, pcaps + 0x20, 0x1fffu);     // DestBlendCaps
    runtime::mem_w32(mem, pcaps + 0x24, 0xffu);       // AlphaCmpCaps
    runtime::mem_w32(mem, pcaps + 0x2c, 0x000000ffu); // TextureCaps
    runtime::mem_w32(mem, pcaps + 0x30, 0x03030300u); // TextureFilterCaps
    runtime::mem_w32(mem, pcaps + 0x3c, 0x3fu);       // TextureAddressCaps
    runtime::mem_w32(mem, pcaps + 0x44, 4096);        // MaxTextureWidth (D3DCAPS9 offset 0x44)
    runtime::mem_w32(mem, pcaps + 0x48, 4096);        // MaxTextureHeight
    runtime::mem_w32(mem, pcaps + 0x90, 4096);        // Compatibility alias
    runtime::mem_w32(mem, pcaps + 0x94, 4096);
    runtime::mem_w32(mem, pcaps + 0x98, 8);           // MaxTextureBlendStages
    runtime::mem_w32(mem, pcaps + 0x9c, 8);           // MaxSimultaneousTextures
    runtime::mem_w32(mem, pcaps + 0xa0, 8);           // MaxActiveLights
    runtime::mem_w32(mem, pcaps + 0xa8, 4);           // MaxVertexBlendMatrices
    runtime::mem_w32(mem, pcaps + 0xb0, 65535);       // MaxPrimitiveCount
    runtime::mem_w32(mem, pcaps + 0xb4, 65535);       // MaxVertexIndex
    runtime::mem_w32(mem, pcaps + 0xb8, 16);          // MaxStreams
    runtime::mem_w32(mem, pcaps + 0xbc, 256);         // MaxStreamStride
    runtime::mem_w32(mem, pcaps + 0xc0, 0xfffe0200u); // VertexShaderVersion 2.0
    runtime::mem_w32(mem, pcaps + 0xc4, 256);         // MaxVertexShaderConst
    runtime::mem_w32(mem, pcaps + 0xc8, 0xffff0200u); // PixelShaderVersion 2.0
    runtime::mem_w32(mem, pcaps + 0xcc, 0xffff0200u); // Compatibility alias
}

uint32_t D3D9Hle::acquire_tex_staging(uint32_t byte_size) {
    const uint32_t idx = staging_slot_ & 1u;
    ++staging_slot_;
    if (byte_size > shared_tex_staging_cap_[idx]) {
        const uint32_t cap = std::max(byte_size, 16u * 1024u * 1024u);
        shared_tex_staging_va_[idx] = arena_.guest_heap_alloc(cap, 4096);
        shared_tex_staging_cap_[idx] = shared_tex_staging_va_[idx] ? cap : 0;
    }
    return shared_tex_staging_va_[idx];
}

void D3D9Hle::lock_rect_common(ComObject& obj, uint32_t locked_rect_va, uint32_t rect_va) {
    const uint32_t bpp = bytes_per_pixel(obj.d3d_fmt);
    const uint32_t pitch = obj.width * bpp;
    obj.lock_staging_va = acquire_tex_staging(obj.byte_size);
    uint32_t lx = 0, ly = 0, lw = obj.width, lh = obj.height;
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    if (rect_va != 0 && arena_.in_bounds(rect_va, 16)) {
        const int32_t l = std::clamp<int32_t>(static_cast<int32_t>(runtime::mem_r32(mem, rect_va + 0)), 0, static_cast<int32_t>(obj.width));
        const int32_t t = std::clamp<int32_t>(static_cast<int32_t>(runtime::mem_r32(mem, rect_va + 4)), 0, static_cast<int32_t>(obj.height));
        const int32_t r = std::clamp<int32_t>(static_cast<int32_t>(runtime::mem_r32(mem, rect_va + 8)), l, static_cast<int32_t>(obj.width));
        const int32_t b = std::clamp<int32_t>(static_cast<int32_t>(runtime::mem_r32(mem, rect_va + 12)), t, static_cast<int32_t>(obj.height));
        lx = static_cast<uint32_t>(l);
        ly = static_cast<uint32_t>(t);
        lw = static_cast<uint32_t>(r - l);
        lh = static_cast<uint32_t>(b - t);
    }
    obj.lock_x = lx;
    obj.lock_y = ly;
    obj.lock_w = lw;
    obj.lock_h = lh;
    if (arena_.in_bounds(locked_rect_va, 8)) {
        runtime::mem_w32(mem, locked_rect_va + 0, pitch);
        runtime::mem_w32(mem, locked_rect_va + 4, obj.lock_staging_va + ly * pitch + lx * bpp);
    }
}

void D3D9Hle::upload_texture_converted(ComObject& obj) {
    const uint32_t staging_va = obj.lock_staging_va ? obj.lock_staging_va : obj.staging_va;
    if (!arena_.in_bounds(staging_va, obj.byte_size) || obj.width == 0 || obj.height == 0) return;
    const uint8_t* src = arena_.ptr(staging_va);
    const size_t pixels = static_cast<size_t>(obj.width) * obj.height;
    if (obj.rgba_cache.size() != pixels * 4u) {
        obj.rgba_cache.assign(pixels * 4u, 0);
    }
    auto& rgba = obj.rgba_cache;

    const uint32_t bpp = bytes_per_pixel(obj.d3d_fmt);
    const uint32_t pitch = obj.width * bpp;
    const uint32_t lx = (obj.lock_w > 0 && obj.lock_h > 0) ? obj.lock_x : 0u;
    const uint32_t ly = (obj.lock_w > 0 && obj.lock_h > 0) ? obj.lock_y : 0u;
    const uint32_t x_end = (obj.lock_w > 0 && obj.lock_h > 0) ? std::min(obj.width, lx + obj.lock_w) : obj.width;
    const uint32_t y_end = (obj.lock_w > 0 && obj.lock_h > 0) ? std::min(obj.height, ly + obj.lock_h) : obj.height;

    for (uint32_t y = ly; y < y_end; ++y) {
        for (uint32_t x = lx; x < x_end; ++x) {
            const size_t dst_off = (static_cast<size_t>(y) * obj.width + x) * 4u;
            const uint8_t* sp = src + static_cast<size_t>(y) * pitch + static_cast<size_t>(x) * bpp;
            if (obj.d3d_fmt == 23) { // R5G6B5
                uint16_t p = 0;
                std::memcpy(&p, sp, 2);
                rgba[dst_off + 0] = static_cast<uint8_t>(((p >> 11) & 31u) * 255u / 31u);
                rgba[dst_off + 1] = static_cast<uint8_t>(((p >> 5) & 63u) * 255u / 63u);
                rgba[dst_off + 2] = static_cast<uint8_t>((p & 31u) * 255u / 31u);
                rgba[dst_off + 3] = 255u;
            } else if (obj.d3d_fmt == 24 || obj.d3d_fmt == 25) { // X1R5G5B5 / A1R5G5B5
                uint16_t p = 0;
                std::memcpy(&p, sp, 2);
                rgba[dst_off + 0] = static_cast<uint8_t>(((p >> 10) & 31u) * 255u / 31u);
                rgba[dst_off + 1] = static_cast<uint8_t>(((p >> 5) & 31u) * 255u / 31u);
                rgba[dst_off + 2] = static_cast<uint8_t>((p & 31u) * 255u / 31u);
                rgba[dst_off + 3] = (obj.d3d_fmt == 24 || (p & 0x8000u)) ? 255u : 0u;
            } else if (obj.d3d_fmt == 26) { // A4R4G4B4
                uint16_t p = 0;
                std::memcpy(&p, sp, 2);
                rgba[dst_off + 0] = static_cast<uint8_t>(((p >> 8) & 15u) * 17u);
                rgba[dst_off + 1] = static_cast<uint8_t>(((p >> 4) & 15u) * 17u);
                rgba[dst_off + 2] = static_cast<uint8_t>((p & 15u) * 17u);
                rgba[dst_off + 3] = static_cast<uint8_t>(((p >> 12) & 15u) * 17u);
            } else if (obj.d3d_fmt == 21 || obj.d3d_fmt == 22) { // A8R8G8B8 / X8R8G8B8 (BGRA -> RGBA)
                rgba[dst_off + 0] = sp[2];
                rgba[dst_off + 1] = sp[1];
                rgba[dst_off + 2] = sp[0];
                rgba[dst_off + 3] = (obj.d3d_fmt == 22) ? 255u : sp[3];
            } else if (obj.d3d_fmt == 28) { // A8
                rgba[dst_off + 0] = 255u;
                rgba[dst_off + 1] = 255u;
                rgba[dst_off + 2] = 255u;
                rgba[dst_off + 3] = sp[0];
            } else if (obj.d3d_fmt == 50) { // L8
                rgba[dst_off + 0] = sp[0];
                rgba[dst_off + 1] = sp[0];
                rgba[dst_off + 2] = sp[0];
                rgba[dst_off + 3] = 255u;
            } else {
                rgba[dst_off + 0] = sp[0];
                rgba[dst_off + 1] = sp[1];
                rgba[dst_off + 2] = sp[2];
                rgba[dst_off + 3] = sp[3];
            }
        }
    }

    if (rhi_ && obj.rhi_handle) {
        rhi_->update_texture(obj.rhi_handle, rgba.data(), rgba.size());
    }
    if (obj.parent_tex_va) {
        auto pit = objects_.find(obj.parent_tex_va);
        if (pit != objects_.end()) {
            pit->second.rgba_cache = rgba;
            if (rhi_ && pit->second.rhi_handle) {
                rhi_->update_texture(pit->second.rhi_handle, rgba.data(), rgba.size());
            }
        }
    }
}

uint32_t D3D9Hle::create_d3d9(uint32_t /*sdk_version*/) {
    return alloc_com_object(ComKind::IDirect3D9, 20);
}

uint32_t D3D9Hle::assemble_shader(const char* src, uint32_t src_len, uint32_t out_buf_ptr_va) {
    if (!src || src_len == 0 || !arena_.in_bounds(out_buf_ptr_va, 4)) {
        return 0x80004005u;
    }
    const uint32_t buf_va = alloc_com_object(ComKind::ID3DXBuffer, 8);
    auto& obj = objects_[buf_va];
    obj.shader_id = fnv1a_32(src, src_len);
    obj.byte_size = 4;
    obj.staging_va = arena_.guest_heap_alloc(4, 4);
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    runtime::mem_w32(mem, obj.staging_va, obj.shader_id);
    runtime::mem_w32(mem, out_buf_ptr_va, buf_va);
    return 0;
}

bool D3D9Hle::dispatch_com_stub(runtime::GuestCtx& ctx, uint32_t stub_va) {
    auto sit = stub_map_.find(stub_va);
    if (sit == stub_map_.end()) return false;

    const uint32_t this_va = arg_u32(arena_, ctx, 0);
    auto oit = objects_.find(this_va);
    if (oit == objects_.end()) {
        stdcall_ret(arena_, ctx, 1, 0x80004005u);
        return true;
    }
    const auto [kind, slot] = sit->second;
    switch (kind) {
        case ComKind::IDirect3D9: handle_d3d9(ctx, oit->second, slot); break;
        case ComKind::IDirect3DDevice9: handle_device(ctx, oit->second, slot); break;
        case ComKind::IDirect3DTexture9: handle_texture(ctx, oit->second, slot); break;
        case ComKind::IDirect3DSurface9: handle_surface(ctx, oit->second, slot); break;
        case ComKind::IDirect3DVertexBuffer9: handle_buffer(ctx, oit->second, slot, false); break;
        case ComKind::IDirect3DIndexBuffer9: handle_buffer(ctx, oit->second, slot, true); break;
        case ComKind::ID3DXBuffer: handle_d3dx_buffer(ctx, oit->second, slot); break;
        default: stdcall_ret(arena_, ctx, 1, 1); break;
    }
    return true;
}

void D3D9Hle::handle_d3d9(runtime::GuestCtx& ctx, ComObject& /*obj*/, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 1: case 2: stdcall_ret(arena_, ctx, 1, 1); return;
        case 4: stdcall_ret(arena_, ctx, 1, 1); return; // GetAdapterCount
        case 5: { // GetAdapterIdentifier
            const uint32_t dst = arg_u32(arena_, ctx, 3);
            if (arena_.in_bounds(dst, 1024)) {
                std::memset(arena_.ptr(dst), 0, 1024);
                std::strncpy(reinterpret_cast<char*>(arena_.ptr(dst)), "ZweiNX Maxwell/GL", 32);
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 6: stdcall_ret(arena_, ctx, 3, 1); return; // GetAdapterModeCount
        case 7: { // EnumAdapterModes(this, Adapter, Format, Mode, pMode)
            const uint32_t pmode = arg_u32(arena_, ctx, 4);
            if (arena_.in_bounds(pmode, 16)) {
                runtime::mem_w32(mem, pmode + 0, 1280);
                runtime::mem_w32(mem, pmode + 4, 720);
                runtime::mem_w32(mem, pmode + 8, 60);
                runtime::mem_w32(mem, pmode + 12, 22);
            }
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 8: { // GetAdapterDisplayMode
            const uint32_t pmode = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(pmode, 16)) {
                runtime::mem_w32(mem, pmode + 0, 1280);
                runtime::mem_w32(mem, pmode + 4, 720);
                runtime::mem_w32(mem, pmode + 8, 60);
                runtime::mem_w32(mem, pmode + 12, 22);
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 9: stdcall_ret(arena_, ctx, 6, 0); return;  // CheckDeviceType
        case 10: stdcall_ret(arena_, ctx, 7, 0); return; // CheckDeviceFormat
        case 11: stdcall_ret(arena_, ctx, 7, 0); return; // CheckDeviceMultiSampleType
        case 12: stdcall_ret(arena_, ctx, 6, 0); return; // CheckDepthStencilMatch
        case 13: stdcall_ret(arena_, ctx, 5, 0); return; // CheckDeviceFormatConversion
        case 14: fill_device_caps(arg_u32(arena_, ctx, 3)); stdcall_ret(arena_, ctx, 4, 0); return;
        case 16: { // CreateDevice
            const uint32_t pp_va = arg_u32(arena_, ctx, 5);
            const uint32_t out_dev_va = arg_u32(arena_, ctx, 6);
            uint32_t w = 1280, h = 720;
            if (arena_.in_bounds(pp_va, 8)) {
                const uint32_t pw = runtime::mem_r32(mem, pp_va);
                const uint32_t ph = runtime::mem_r32(mem, pp_va + 4);
                if (pw >= 320 && ph >= 240) { w = pw; h = ph; }
            }
            screen_w_ = w;
            screen_h_ = h;
            active_rt_w_ = w;
            active_rt_h_ = h;
            rendering_to_texture_ = false;
            current_vp_ = {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
            if (rhi_) {
                rhi_->init(w, h);
                transient_vb_ = rhi_->create_buffer(256 * 1024, true, false);
                transient_ib_ = rhi_->create_buffer(64 * 1024, true, true);
            }
            backbuffer_va_ = alloc_com_object(ComKind::IDirect3DSurface9, 20);
            depthbuffer_va_ = alloc_com_object(ComKind::IDirect3DSurface9, 20);
            const uint32_t dev_va = alloc_com_object(ComKind::IDirect3DDevice9, 120);
            if (arena_.in_bounds(out_dev_va, 4)) runtime::mem_w32(mem, out_dev_va, dev_va);
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        default: stdcall_ret(arena_, ctx, 1, 0); return;
    }
}

void D3D9Hle::handle_device(runtime::GuestCtx& ctx, ComObject& /*obj*/, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 1: case 2: stdcall_ret(arena_, ctx, 1, 1); return;
        case 3: stdcall_ret(arena_, ctx, 1, 0); return; // TestCooperativeLevel
        case 4: stdcall_ret(arena_, ctx, 1, 256u * 1024u * 1024u); return; // GetAvailableTextureMem
        case 5: stdcall_ret(arena_, ctx, 1, 0); return; // EvictManagedResources
        case 6: stdcall_ret(arena_, ctx, 2, 0); return; // GetDirect3D
        case 7: fill_device_caps(arg_u32(arena_, ctx, 1)); stdcall_ret(arena_, ctx, 2, 0); return;
        case 8: { // GetDisplayMode
            const uint32_t pmode = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(pmode, 16)) {
                runtime::mem_w32(mem, pmode + 0, screen_w_);
                runtime::mem_w32(mem, pmode + 4, screen_h_);
                runtime::mem_w32(mem, pmode + 8, 60);
                runtime::mem_w32(mem, pmode + 12, 22);
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 9: stdcall_ret(arena_, ctx, 2, 0); return;  // GetCreationParameters
        case 10: stdcall_ret(arena_, ctx, 4, 0); return; // SetCursorProperties
        case 11: stdcall_ret(arena_, ctx, 4, 0); return; // SetCursorPosition
        case 12: stdcall_ret(arena_, ctx, 2, 0); return; // ShowCursor
        case 13: stdcall_ret(arena_, ctx, 3, 0); return; // CreateAdditionalSwapChain
        case 14: stdcall_ret(arena_, ctx, 3, 0); return; // GetSwapChain
        case 15: stdcall_ret(arena_, ctx, 1, 1); return; // GetNumberOfSwapChains
        case 16: stdcall_ret(arena_, ctx, 2, 0); return; // Reset
        case 17: { // Present
            if (rhi_) rhi_->end_frame_and_present();
            ++present_count_;
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 18: { // GetBackBuffer(this, SwapChain, BackBuffer, Type, ppBackBuffer)
            const uint32_t out_va = arg_u32(arena_, ctx, 4);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, backbuffer_va_);
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 19: stdcall_ret(arena_, ctx, 3, 0); return; // GetRasterStatus
        case 20: stdcall_ret(arena_, ctx, 2, 0); return; // SetDialogBoxMode
        case 21: stdcall_ret(arena_, ctx, 4, 0); return; // SetGammaRamp(this, iSwapChain, Flags, pRamp)
        case 22: stdcall_ret(arena_, ctx, 3, 0); return; // GetGammaRamp(this, iSwapChain, pRamp)
        case 23: { // CreateTexture
            const uint32_t w = std::max(arg_u32(arena_, ctx, 1), 1u);
            const uint32_t h = std::max(arg_u32(arena_, ctx, 2), 1u);
            const uint32_t usage = arg_u32(arena_, ctx, 4);
            const uint32_t d3d_fmt = arg_u32(arena_, ctx, 5);
            const uint32_t out_va = arg_u32(arena_, ctx, 7);
            const uint32_t tex_va = alloc_com_object(ComKind::IDirect3DTexture9, 24);
            auto& tobj = objects_[tex_va];
            tobj.width = w;
            tobj.height = h;
            tobj.d3d_fmt = d3d_fmt;
            tobj.byte_size = w * h * bytes_per_pixel(d3d_fmt);
            tobj.fmt = rhi::TextureFormat::RGBA8;
            if (rhi_) tobj.rhi_handle = rhi_->create_texture(w, h, tobj.fmt, (usage & 1u) != 0);
            textures_.push_back(tex_va);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, tex_va);
            stdcall_ret(arena_, ctx, 9, 0);
            return;
        }
        case 26: { // CreateVertexBuffer
            const uint32_t len = std::max(arg_u32(arena_, ctx, 1), 16u);
            const uint32_t usage = arg_u32(arena_, ctx, 2);
            const uint32_t out_va = arg_u32(arena_, ctx, 5);
            const uint32_t vb_va = alloc_com_object(ComKind::IDirect3DVertexBuffer9, 16);
            auto& bobj = objects_[vb_va];
            bobj.byte_size = len;
            bobj.staging_va = arena_.guest_heap_alloc(len, 16);
            if (rhi_) bobj.rhi_handle = rhi_->create_buffer(len, (usage & 0x200u) != 0, false);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, vb_va);
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 27: { // CreateIndexBuffer
            const uint32_t len = std::max(arg_u32(arena_, ctx, 1), 16u);
            const uint32_t usage = arg_u32(arena_, ctx, 2);
            const uint32_t out_va = arg_u32(arena_, ctx, 5);
            const uint32_t ib_va = alloc_com_object(ComKind::IDirect3DIndexBuffer9, 16);
            auto& bobj = objects_[ib_va];
            bobj.byte_size = len;
            bobj.staging_va = arena_.guest_heap_alloc(len, 16);
            if (rhi_) bobj.rhi_handle = rhi_->create_buffer(len, (usage & 0x200u) != 0, true);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, ib_va);
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 28: case 29: { // CreateRenderTarget / CreateDepthStencilSurface
            const uint32_t out_va = arg_u32(arena_, ctx, 7);
            const uint32_t s_va = alloc_com_object(ComKind::IDirect3DSurface9, 20);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, s_va);
            stdcall_ret(arena_, ctx, 9, 0);
            return;
        }
        case 30: { // UpdateSurface(this, pSrcSurf, pSrcRect, pDstSurf, pDstPt)
            auto sit = objects_.find(arg_u32(arena_, ctx, 1));
            auto dit = objects_.find(arg_u32(arena_, ctx, 3));
            if (sit != objects_.end() && dit != objects_.end() && !sit->second.rgba_cache.empty()) {
                dit->second.rgba_cache = sit->second.rgba_cache;
                if (rhi_ && dit->second.rhi_handle) {
                    rhi_->update_texture(dit->second.rhi_handle, dit->second.rgba_cache.data(), dit->second.rgba_cache.size());
                }
                if (dit->second.parent_tex_va) {
                    auto pit = objects_.find(dit->second.parent_tex_va);
                    if (pit != objects_.end()) {
                        pit->second.rgba_cache = sit->second.rgba_cache;
                        if (rhi_ && pit->second.rhi_handle) {
                            rhi_->update_texture(pit->second.rhi_handle, pit->second.rgba_cache.data(), pit->second.rgba_cache.size());
                        }
                    }
                }
            }
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 31: { // UpdateTexture(this, pSrcTex, pDstTex)
            auto sit = objects_.find(arg_u32(arena_, ctx, 1));
            auto dit = objects_.find(arg_u32(arena_, ctx, 2));
            if (sit != objects_.end() && dit != objects_.end() && !sit->second.rgba_cache.empty()) {
                dit->second.rgba_cache = sit->second.rgba_cache;
                if (rhi_ && dit->second.rhi_handle) {
                    rhi_->update_texture(dit->second.rhi_handle, dit->second.rgba_cache.data(), dit->second.rgba_cache.size());
                }
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 32: stdcall_ret(arena_, ctx, 3, 0); return; // GetRenderTargetData
        case 33: stdcall_ret(arena_, ctx, 3, 0); return; // GetFrontBufferData
        case 34: { // StretchRect(this, pSrcSurf, pSrcRect, pDstSurf, pDstRect, Filter)
            auto sit = objects_.find(arg_u32(arena_, ctx, 1));
            auto dit = objects_.find(arg_u32(arena_, ctx, 3));
            if (sit != objects_.end() && dit != objects_.end() && !sit->second.rgba_cache.empty()) {
                dit->second.rgba_cache = sit->second.rgba_cache;
                if (rhi_ && dit->second.rhi_handle) {
                    rhi_->update_texture(dit->second.rhi_handle, dit->second.rgba_cache.data(), dit->second.rgba_cache.size());
                }
                if (dit->second.parent_tex_va) {
                    auto pit = objects_.find(dit->second.parent_tex_va);
                    if (pit != objects_.end()) {
                        pit->second.rgba_cache = sit->second.rgba_cache;
                        if (rhi_ && pit->second.rhi_handle) {
                            rhi_->update_texture(pit->second.rhi_handle, pit->second.rgba_cache.data(), pit->second.rgba_cache.size());
                        }
                    }
                }
            }
            stdcall_ret(arena_, ctx, 6, 0);
            return;
        }
        case 35: stdcall_ret(arena_, ctx, 4, 0); return; // ColorFill
        case 36: { // CreateOffscreenPlainSurface(this, Width, Height, Format, Pool, ppSurface, pShared)
            const uint32_t w = std::max(arg_u32(arena_, ctx, 1), 1u);
            const uint32_t h = std::max(arg_u32(arena_, ctx, 2), 1u);
            const uint32_t d3d_fmt = arg_u32(arena_, ctx, 3);
            const uint32_t out_va = arg_u32(arena_, ctx, 5);
            const uint32_t s_va = alloc_com_object(ComKind::IDirect3DSurface9, 20);
            auto& sobj = objects_[s_va];
            sobj.width = w;
            sobj.height = h;
            sobj.d3d_fmt = d3d_fmt;
            sobj.byte_size = w * h * bytes_per_pixel(d3d_fmt);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, s_va);
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 37: { // SetRenderTarget(this, RenderTargetIndex, pRenderTarget)
            const uint32_t idx = arg_u32(arena_, ctx, 1);
            const uint32_t surf_va = arg_u32(arena_, ctx, 2);
            if (idx == 0) {
                if (surf_va == 0 || surf_va == backbuffer_va_) {
                    active_rt_w_ = screen_w_;
                    active_rt_h_ = screen_h_;
                    rendering_to_texture_ = false;
                    current_vp_ = {0.0f, 0.0f, static_cast<float>(screen_w_), static_cast<float>(screen_h_), 0.0f, 1.0f};
                    if (rhi_) rhi_->set_render_target(0, 0);
                } else {
                    auto it = objects_.find(surf_va);
                    if (it != objects_.end() && it->second.rhi_handle != 0) {
                        active_rt_w_ = it->second.width ? it->second.width : screen_w_;
                        active_rt_h_ = it->second.height ? it->second.height : screen_h_;
                        rendering_to_texture_ = true;
                        current_vp_ = {0.0f, 0.0f, static_cast<float>(active_rt_w_), static_cast<float>(active_rt_h_), 0.0f, 1.0f};
                        if (rhi_) rhi_->set_render_target(it->second.rhi_handle, 0);
                    }
                }
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 38: { // GetRenderTarget
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, backbuffer_va_);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 39: stdcall_ret(arena_, ctx, 2, 0); return; // SetDepthStencilSurface
        case 40: { // GetDepthStencilSurface
            const uint32_t out_va = arg_u32(arena_, ctx, 1);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, depthbuffer_va_);
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 41: if (rhi_) rhi_->begin_frame(); stdcall_ret(arena_, ctx, 1, 0); return;
        case 42: stdcall_ret(arena_, ctx, 1, 0); return;
        case 43: { // Clear
            const uint32_t flags = arg_u32(arena_, ctx, 3);
            const uint32_t color = arg_u32(arena_, ctx, 4);
            const uint32_t z_bits = arg_u32(arena_, ctx, 5);
            float z = 1.0f;
            std::memcpy(&z, &z_bits, 4);
            const uint32_t stencil = arg_u32(arena_, ctx, 6);
            if (rhi_) rhi_->clear(flags, color, z, static_cast<uint8_t>(stencil));
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 44: { // SetTransform(this, State, pMatrix)
            const uint32_t st = arg_u32(arena_, ctx, 1);
            const uint32_t mat_va = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(mat_va, 64)) {
                std::array<float, 16> m{};
                std::memcpy(m.data(), arena_.ptr(mat_va), 64);
                transforms_[st] = m;
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 45: { // GetTransform
            const uint32_t st = arg_u32(arena_, ctx, 1);
            const uint32_t mat_va = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(mat_va, 64)) {
                auto it = transforms_.find(st);
                if (it != transforms_.end()) std::memcpy(arena_.ptr(mat_va), it->second.data(), 64);
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 47: { // SetViewport
            const uint32_t vp_va = arg_u32(arena_, ctx, 1);
            if (arena_.in_bounds(vp_va, 24)) {
                current_vp_.x = static_cast<float>(runtime::mem_r32(mem, vp_va + 0));
                current_vp_.y = static_cast<float>(runtime::mem_r32(mem, vp_va + 4));
                current_vp_.width = static_cast<float>(runtime::mem_r32(mem, vp_va + 8));
                current_vp_.height = static_cast<float>(runtime::mem_r32(mem, vp_va + 12));
                current_vp_.min_depth = runtime::mem_rf32(mem, vp_va + 16);
                current_vp_.max_depth = runtime::mem_rf32(mem, vp_va + 20);
                if (rhi_) rhi_->set_viewport(current_vp_);
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 48: { // GetViewport
            const uint32_t vp_va = arg_u32(arena_, ctx, 1);
            if (arena_.in_bounds(vp_va, 24)) {
                runtime::mem_w32(mem, vp_va + 0, static_cast<uint32_t>(current_vp_.x));
                runtime::mem_w32(mem, vp_va + 4, static_cast<uint32_t>(current_vp_.y));
                runtime::mem_w32(mem, vp_va + 8, static_cast<uint32_t>(current_vp_.width));
                runtime::mem_w32(mem, vp_va + 12, static_cast<uint32_t>(current_vp_.height));
                runtime::mem_wf32(mem, vp_va + 16, current_vp_.min_depth);
                runtime::mem_wf32(mem, vp_va + 20, current_vp_.max_depth);
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 49: stdcall_ret(arena_, ctx, 2, 0); return; // SetMaterial
        case 51: stdcall_ret(arena_, ctx, 3, 0); return; // SetLight
        case 53: stdcall_ret(arena_, ctx, 3, 0); return; // LightEnable
        case 57: { // SetRenderState
            const uint32_t state = arg_u32(arena_, ctx, 1);
            const uint32_t val = arg_u32(arena_, ctx, 2);
            render_states_[state] = val;
            if (state == 7) depth_.test_enabled = (val != 0);
            else if (state == 14) depth_.write_enabled = (val != 0);
            else if (state == 27) blend_.enabled = (val != 0);
            else if (state == 19) blend_.src_factor = static_cast<uint8_t>(val);
            else if (state == 20) blend_.dst_factor = static_cast<uint8_t>(val);
            if (rhi_) {
                rhi_->set_depth_state(depth_);
                rhi_->set_blend_state(blend_);
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 58: { // GetRenderState
            const uint32_t state = arg_u32(arena_, ctx, 1);
            const uint32_t dst = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(dst, 4)) runtime::mem_w32(mem, dst, render_states_[state]);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 64: stdcall_ret(arena_, ctx, 3, 0); return; // GetTexture
        case 65: { // SetTexture
            const uint32_t stage = arg_u32(arena_, ctx, 1);
            const uint32_t tex_va = arg_u32(arena_, ctx, 2);
            if (stage == 0) bound_tex0_va_ = tex_va;
            auto it = objects_.find(tex_va);
            if (rhi_) rhi_->bind_texture(stage, it != objects_.end() ? it->second.rhi_handle : 0);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 66: stdcall_ret(arena_, ctx, 4, 0); return; // GetTextureStageState
        case 67: stdcall_ret(arena_, ctx, 4, 0); return; // SetTextureStageState
        case 68: stdcall_ret(arena_, ctx, 4, 0); return; // GetSamplerState
        case 69: stdcall_ret(arena_, ctx, 4, 0); return; // SetSamplerState
        case 70: { // ValidateDevice(this, pNumPasses)
            const uint32_t dst = arg_u32(arena_, ctx, 1);
            if (arena_.in_bounds(dst, 4)) runtime::mem_w32(mem, dst, 1);
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 75: stdcall_ret(arena_, ctx, 2, 0); return; // SetScissorRect
        case 76: stdcall_ret(arena_, ctx, 2, 0); return; // GetScissorRect
        case 77: stdcall_ret(arena_, ctx, 2, 0); return; // SetSoftwareVertexProcessing
        case 78: stdcall_ret(arena_, ctx, 1, 0); return; // GetSoftwareVertexProcessing
        case 79: stdcall_ret(arena_, ctx, 2, 0); return; // SetNPatchMode
        case 80: stdcall_ret(arena_, ctx, 1, 0); return; // GetNPatchMode
        case 81: { // DrawPrimitive
            ++draw_call_count_;
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 82: { // DrawIndexedPrimitive
            const uint32_t prim_count = arg_u32(arena_, ctx, 6);
            if (rhi_ && bound_vb_ && bound_ib_) {
                rhi_->draw_indexed(rhi::PrimitiveTopology::TriangleList, bound_vb_, bound_vb_stride_, bound_ib_, prim_count * 3u);
            }
            ++draw_call_count_;
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 83: { // DrawPrimitiveUP(this, PrimType, PrimCount, pVerts, Stride)
            const uint32_t ptype = arg_u32(arena_, ctx, 1);
            const uint32_t pcnt = arg_u32(arena_, ctx, 2);
            const uint32_t vdata = arg_u32(arena_, ctx, 3);
            const uint32_t stride = arg_u32(arena_, ctx, 4);
            const uint32_t vcnt = prim_to_vert_count(ptype, pcnt);
            if (rhi_ && transient_vb_ && transient_ib_ && stride >= 16 && vcnt >= 3 && vcnt <= 4096 &&
                arena_.in_bounds(vdata, static_cast<size_t>(vcnt) * stride)) {
                struct SimpleVert { float x, y, z, u, v, r, g, b, a; };
                std::vector<SimpleVert> verts(vcnt);
                const bool is_rhw = (bound_fvf_ & 0x04u) != 0;
                const bool has_normal = (bound_fvf_ & 0x10u) != 0;
                const bool has_diffuse = (bound_fvf_ & 0x40u) != 0;
                const bool has_specular = (bound_fvf_ & 0x80u) != 0;
                const bool has_tex = (bound_fvf_ & 0x0f00u) != 0;

                uint32_t off = is_rhw ? 16u : 12u;
                if (has_normal) off += 12u;
                const uint32_t diffuse_off = off;
                if (has_diffuse) off += 4u;
                if (has_specular) off += 4u;
                const uint32_t uv_off = off;

                for (uint32_t i = 0; i < vcnt; ++i) {
                    const uint32_t base = vdata + i * stride;
                    float x = runtime::mem_rf32(mem, base + 0);
                    float y = runtime::mem_rf32(mem, base + 4);
                    float z = runtime::mem_rf32(mem, base + 8);
                    if (is_rhw) {
                        const float vw = current_vp_.width > 0.0f ? current_vp_.width : static_cast<float>(active_rt_w_);
                        const float vh = current_vp_.height > 0.0f ? current_vp_.height : static_cast<float>(active_rt_h_);
                        x = ((x - current_vp_.x) / vw) * 2.0f - 1.0f;
                        y = rendering_to_texture_
                                ? (((y - current_vp_.y) / vh) * 2.0f - 1.0f)
                                : (1.0f - ((y - current_vp_.y) / vh) * 2.0f);
                        z = std::clamp(z * 2.0f - 1.0f, -0.999f, 0.999f);
                    }
                    float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
                    if (has_diffuse && diffuse_off + 4u <= stride) {
                        const uint32_t c = runtime::mem_r32(mem, base + diffuse_off);
                        a = static_cast<float>((c >> 24) & 0xffu) / 255.0f;
                        r = static_cast<float>((c >> 16) & 0xffu) / 255.0f;
                        g = static_cast<float>((c >> 8) & 0xffu) / 255.0f;
                        b = static_cast<float>(c & 0xffu) / 255.0f;
                    }
                    float u = 0.0f, v = 0.0f;
                    if (has_tex && uv_off + 8u <= stride) {
                        u = runtime::mem_rf32(mem, base + uv_off);
                        v = runtime::mem_rf32(mem, base + uv_off + 4u);
                    }
                    verts[i] = {x, y, z, u, v, r, g, b, a};
                }
                std::vector<uint16_t> idxs;
                if (ptype == 5) { // TriangleStrip
                    for (uint32_t i = 0; i < pcnt; ++i) {
                        idxs.push_back(static_cast<uint16_t>(i));
                        idxs.push_back(static_cast<uint16_t>(i + 1));
                        idxs.push_back(static_cast<uint16_t>(i + 2));
                    }
                } else if (ptype == 6) { // TriangleFan
                    for (uint32_t i = 0; i < pcnt; ++i) {
                        idxs.push_back(0);
                        idxs.push_back(static_cast<uint16_t>(i + 1));
                        idxs.push_back(static_cast<uint16_t>(i + 2));
                    }
                } else {
                    for (uint32_t i = 0; i < pcnt * 3u; ++i) idxs.push_back(static_cast<uint16_t>(i));
                }
                rhi_->update_buffer(transient_vb_, 0, verts.data(), verts.size() * sizeof(SimpleVert));
                rhi_->update_buffer(transient_ib_, 0, idxs.data(), idxs.size() * sizeof(uint16_t));
                rhi_->draw_indexed(rhi::PrimitiveTopology::TriangleList, transient_vb_, sizeof(SimpleVert), transient_ib_, static_cast<uint32_t>(idxs.size()));
            }
            ++draw_call_count_;
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 84: { // DrawIndexedPrimitiveUP
            ++draw_call_count_;
            stdcall_ret(arena_, ctx, 9, 0);
            return;
        }
        case 86: { // CreateVertexDeclaration
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            const uint32_t d_va = alloc_com_object(ComKind::IDirect3DVertexDeclaration9, 8);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, d_va);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 87: stdcall_ret(arena_, ctx, 2, 0); return; // SetVertexDeclaration
        case 89: bound_fvf_ = arg_u32(arena_, ctx, 1); stdcall_ret(arena_, ctx, 2, 0); return; // SetFVF
        case 91: { // CreateVertexShader(this, pFunction, ppShader)
            const uint32_t fn_va = arg_u32(arena_, ctx, 1);
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            const uint32_t sh_va = alloc_com_object(ComKind::IDirect3DVertexShader9, 8);
            if (arena_.in_bounds(fn_va, 4)) objects_[sh_va].shader_id = runtime::mem_r32(mem, fn_va);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, sh_va);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 92: { // SetVertexShader
            bound_vs_ = arg_u32(arena_, ctx, 1);
            if (rhi_ && bound_vs_) rhi_->bind_shaders(rhi_->load_shader_pair(bound_vs_, bound_ps_));
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 94: { // SetVertexShaderConstantF
            const uint32_t start = arg_u32(arena_, ctx, 1);
            const uint32_t data_va = arg_u32(arena_, ctx, 2);
            const uint32_t count = arg_u32(arena_, ctx, 3);
            if (rhi_ && arena_.in_bounds(data_va, static_cast<size_t>(count) * 16u)) {
                rhi_->set_vs_constants(start, reinterpret_cast<const float*>(arena_.ptr(data_va)), count);
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 100: { // SetStreamSource
            const uint32_t vb_va = arg_u32(arena_, ctx, 2);
            const uint32_t stride = arg_u32(arena_, ctx, 4);
            auto it = objects_.find(vb_va);
            bound_vb_ = (it != objects_.end()) ? it->second.rhi_handle : 0;
            bound_vb_stride_ = stride;
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 104: { // SetIndices
            const uint32_t ib_va = arg_u32(arena_, ctx, 1);
            auto it = objects_.find(ib_va);
            bound_ib_ = (it != objects_.end()) ? it->second.rhi_handle : 0;
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 106: { // CreatePixelShader(this, pFunction, ppShader)
            const uint32_t fn_va = arg_u32(arena_, ctx, 1);
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            const uint32_t sh_va = alloc_com_object(ComKind::IDirect3DPixelShader9, 8);
            if (arena_.in_bounds(fn_va, 4)) objects_[sh_va].shader_id = runtime::mem_r32(mem, fn_va);
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, sh_va);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 107: { // SetPixelShader
            bound_ps_ = arg_u32(arena_, ctx, 1);
            if (rhi_ && bound_ps_) rhi_->bind_shaders(rhi_->load_shader_pair(bound_vs_, bound_ps_));
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 109: { // SetPixelShaderConstantF
            const uint32_t start = arg_u32(arena_, ctx, 1);
            const uint32_t data_va = arg_u32(arena_, ctx, 2);
            const uint32_t count = arg_u32(arena_, ctx, 3);
            if (rhi_ && arena_.in_bounds(data_va, static_cast<size_t>(count) * 16u)) {
                rhi_->set_ps_constants(start, reinterpret_cast<const float*>(arena_.ptr(data_va)), count);
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        default:
            unhandled_device_slots_.insert(slot);
            stdcall_ret(arena_, ctx, 1, 0);
            return;
    }
}

void D3D9Hle::handle_texture(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 0: stdcall_ret(arena_, ctx, 3, 0); return; // QueryInterface
        case 1: case 2: stdcall_ret(arena_, ctx, 1, 1); return; // AddRef / Release
        case 3: stdcall_ret(arena_, ctx, 2, 0); return; // GetDevice
        case 4: stdcall_ret(arena_, ctx, 5, 0); return; // SetPrivateData
        case 5: stdcall_ret(arena_, ctx, 4, 0); return; // GetPrivateData
        case 6: stdcall_ret(arena_, ctx, 2, 0); return; // FreePrivateData
        case 7: stdcall_ret(arena_, ctx, 2, 0); return; // SetPriority
        case 8: stdcall_ret(arena_, ctx, 1, 0); return; // GetPriority
        case 9: stdcall_ret(arena_, ctx, 1, 0); return; // PreLoad
        case 10: stdcall_ret(arena_, ctx, 1, 3); return; // GetType -> D3DRTYPE_TEXTURE
        case 11: stdcall_ret(arena_, ctx, 2, 0); return; // SetLOD
        case 12: stdcall_ret(arena_, ctx, 1, 0); return; // GetLOD
        case 13: stdcall_ret(arena_, ctx, 1, 1); return; // GetLevelCount -> 1
        case 14: stdcall_ret(arena_, ctx, 2, 0); return; // SetAutoGenFilterType
        case 15: stdcall_ret(arena_, ctx, 1, 2); return; // GetAutoGenFilterType
        case 16: stdcall_ret(arena_, ctx, 1, 0); return; // GenerateMipSubLevels
        case 17: { // GetLevelDesc(this, Level, pDesc)
            const uint32_t desc_va = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(desc_va, 32)) {
                runtime::mem_w32(mem, desc_va + 0, obj.d3d_fmt);
                runtime::mem_w32(mem, desc_va + 4, 3); // D3DRTYPE_TEXTURE
                runtime::mem_w32(mem, desc_va + 24, obj.width);
                runtime::mem_w32(mem, desc_va + 28, obj.height);
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 18: { // GetSurfaceLevel(this, Level, ppSurfaceLevel)
            const uint32_t out_va = arg_u32(arena_, ctx, 2);
            const uint32_t s_va = alloc_com_object(ComKind::IDirect3DSurface9, 20);
            objects_[s_va].parent_tex_va = obj.guest_va;
            objects_[s_va].width = obj.width;
            objects_[s_va].height = obj.height;
            objects_[s_va].d3d_fmt = obj.d3d_fmt;
            objects_[s_va].byte_size = obj.byte_size;
            objects_[s_va].rhi_handle = obj.rhi_handle;
            if (arena_.in_bounds(out_va, 4)) runtime::mem_w32(mem, out_va, s_va);
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 19: { // LockRect(this, Level, pLockedRect, pRect, Flags)
            lock_rect_common(obj, arg_u32(arena_, ctx, 2), arg_u32(arena_, ctx, 3));
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 20: { // UnlockRect(this, Level)
            upload_texture_converted(obj);
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 21: stdcall_ret(arena_, ctx, 2, 0); return; // AddDirtyRect(this, pDirtyRect)
        default: stdcall_ret(arena_, ctx, 1, 0); return;
    }
}

void D3D9Hle::handle_surface(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 1: case 2: stdcall_ret(arena_, ctx, 1, 1); return;
        case 12: { // GetDesc
            const uint32_t desc_va = arg_u32(arena_, ctx, 1);
            if (arena_.in_bounds(desc_va, 32)) {
                runtime::mem_w32(mem, desc_va + 0, obj.d3d_fmt);
                runtime::mem_w32(mem, desc_va + 24, obj.width ? obj.width : screen_w_);
                runtime::mem_w32(mem, desc_va + 28, obj.height ? obj.height : screen_h_);
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 13: { // LockRect(this, pLockedRect, pRect, Flags)
            lock_rect_common(obj, arg_u32(arena_, ctx, 1), arg_u32(arena_, ctx, 2));
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 14: // UnlockRect(this)
            upload_texture_converted(obj);
            stdcall_ret(arena_, ctx, 1, 0);
            return;
        default: stdcall_ret(arena_, ctx, 1, 0); return;
    }
}

void D3D9Hle::handle_buffer(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot, bool /*is_index*/) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 1: case 2: stdcall_ret(arena_, ctx, 1, 1); return;
        case 11: { // Lock
            const uint32_t offset = arg_u32(arena_, ctx, 1);
            const uint32_t ppb_va = arg_u32(arena_, ctx, 3);
            if (arena_.in_bounds(ppb_va, 4)) runtime::mem_w32(mem, ppb_va, obj.staging_va + offset);
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 12: { // Unlock
            if (rhi_ && obj.rhi_handle && arena_.in_bounds(obj.staging_va, obj.byte_size)) {
                rhi_->update_buffer(obj.rhi_handle, 0, arena_.ptr(obj.staging_va), obj.byte_size);
            }
            stdcall_ret(arena_, ctx, 1, 0);
            return;
        }
        default: stdcall_ret(arena_, ctx, 1, 0); return;
    }
}

void D3D9Hle::handle_d3dx_buffer(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot) {
    switch (slot) {
        case 1: case 2: stdcall_ret(arena_, ctx, 1, 1); return;
        case 3: stdcall_ret(arena_, ctx, 1, obj.staging_va); return;
        case 4: stdcall_ret(arena_, ctx, 1, obj.byte_size); return;
        default: stdcall_ret(arena_, ctx, 1, 0); return;
    }
}

} // namespace zweinx::hle
