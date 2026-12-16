#include "hle/d3d9_hle.hpp"

#include <cstring>

namespace zweinx::hle {
namespace {

uint32_t arg_u32(runtime::GuestArena& arena, const runtime::GuestCtx& ctx, uint32_t index) {
    // stdcall stack after push32(ret_va): [esp+0]=ret_va, [esp+4]=this/arg0, [esp+8]=arg1...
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

} // namespace

D3D9Hle::D3D9Hle(runtime::GuestArena& arena, rhi::Backend* rhi_backend)
    : arena_(arena), rhi_(rhi_backend) {}

void D3D9Hle::register_shader_hash(const std::string& sha256_12, uint32_t shader_id) {
    shader_hashes_[sha256_12] = shader_id;
}

uint32_t D3D9Hle::vtable_for(ComKind kind, uint32_t slots) {
    const auto key = static_cast<uint8_t>(kind);
    auto it = vtables_.find(key);
    if (it != vtables_.end()) {
        return it->second;
    }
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
    if (sit == stub_map_.end()) {
        return false;
    }
    const uint32_t this_va = arg_u32(arena_, ctx, 0);
    auto oit = objects_.find(this_va);
    if (oit == objects_.end()) {
        stdcall_ret(arena_, ctx, 1, 0x80004005u);
        return true;
    }
    const auto [kind, slot] = sit->second;
    switch (kind) {
        case ComKind::IDirect3D9:
            handle_d3d9(ctx, oit->second, slot);
            break;
        case ComKind::IDirect3DDevice9:
            handle_device(ctx, oit->second, slot);
            break;
        case ComKind::IDirect3DTexture9:
            handle_texture(ctx, oit->second, slot);
            break;
        case ComKind::IDirect3DVertexBuffer9:
            handle_buffer(ctx, oit->second, slot, false);
            break;
        case ComKind::IDirect3DIndexBuffer9:
            handle_buffer(ctx, oit->second, slot, true);
            break;
        case ComKind::ID3DXBuffer:
            handle_d3dx_buffer(ctx, oit->second, slot);
            break;
    }
    return true;
}

void D3D9Hle::handle_d3d9(runtime::GuestCtx& ctx, ComObject& /*obj*/, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 1: // AddRef
        case 2: // Release
            stdcall_ret(arena_, ctx, 1, 1);
            return;
        case 5: { // GetAdapterIdentifier(this, Adapter, Flags, pIdentifier)
            const uint32_t dst = arg_u32(arena_, ctx, 3);
            if (arena_.in_bounds(dst, 1024)) {
                std::memset(arena_.ptr(dst), 0, 1024);
                std::strncpy(reinterpret_cast<char*>(arena_.ptr(dst)), "ZweiNX Maxwell/GL", 32);
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 8: { // GetAdapterDisplayMode(this, Adapter, pMode)
            const uint32_t pmode = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(pmode, 16)) {
                runtime::mem_w32(mem, pmode + 0, 1280);
                runtime::mem_w32(mem, pmode + 4, 720);
                runtime::mem_w32(mem, pmode + 8, 60);
                runtime::mem_w32(mem, pmode + 12, 22); // D3DFMT_X8R8G8B8
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 14: { // GetDeviceCaps(this, Adapter, DeviceType, pCaps)
            const uint32_t pcaps = arg_u32(arena_, ctx, 3);
            if (arena_.in_bounds(pcaps, 304)) {
                std::memset(arena_.ptr(pcaps), 0, 304);
                runtime::mem_w32(mem, pcaps + 0x90, 4096); // MaxTextureWidth
                runtime::mem_w32(mem, pcaps + 0x94, 4096); // MaxTextureHeight
                runtime::mem_w32(mem, pcaps + 0xc4, 0xfffe0200u); // VS 2.0
                runtime::mem_w32(mem, pcaps + 0xcc, 0xffff0200u); // PS 2.0
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 16: { // CreateDevice(this, Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPP, ppDevice)
            const uint32_t pp_va = arg_u32(arena_, ctx, 5);
            const uint32_t out_dev_va = arg_u32(arena_, ctx, 6);
            uint32_t w = 1280, h = 720;
            if (arena_.in_bounds(pp_va, 8)) {
                const uint32_t pw = runtime::mem_r32(mem, pp_va);
                const uint32_t ph = runtime::mem_r32(mem, pp_va + 4);
                if (pw >= 320 && ph >= 240) {
                    w = pw;
                    h = ph;
                }
            }
            if (rhi_) {
                rhi_->init(w, h);
            }
            const uint32_t dev_va = alloc_com_object(ComKind::IDirect3DDevice9, 120);
            if (arena_.in_bounds(out_dev_va, 4)) {
                runtime::mem_w32(mem, out_dev_va, dev_va);
            }
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        default:
            stdcall_ret(arena_, ctx, 1, 0);
            return;
    }
}

void D3D9Hle::handle_device(runtime::GuestCtx& ctx, ComObject& /*obj*/, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 1:
        case 2:
            stdcall_ret(arena_, ctx, 1, 1);
            return;
        case 17: { // Present(this, pSrc, pDst, hWnd, pDirty)
            if (rhi_) {
                rhi_->end_frame_and_present();
            }
            ++present_count_;
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 23: { // CreateTexture(this, W, H, Levels, Usage, Format, Pool, ppTex, pShared)
            const uint32_t w = arg_u32(arena_, ctx, 1);
            const uint32_t h = arg_u32(arena_, ctx, 2);
            const uint32_t usage = arg_u32(arena_, ctx, 4);
            const uint32_t out_va = arg_u32(arena_, ctx, 7);
            const uint32_t tex_va = alloc_com_object(ComKind::IDirect3DTexture9, 24);
            auto& tobj = objects_[tex_va];
            tobj.width = w;
            tobj.height = h;
            tobj.byte_size = w * h * 4u;
            tobj.fmt = rhi::TextureFormat::RGBA8;
            tobj.staging_va = arena_.guest_heap_alloc(tobj.byte_size, 16);
            if (rhi_) {
                tobj.rhi_handle = rhi_->create_texture(w, h, tobj.fmt, (usage & 1u) != 0);
            }
            textures_.push_back(tex_va);
            if (arena_.in_bounds(out_va, 4)) {
                runtime::mem_w32(mem, out_va, tex_va);
            }
            stdcall_ret(arena_, ctx, 9, 0);
            return;
        }
        case 26: { // CreateVertexBuffer(this, Length, Usage, FVF, Pool, ppVB, pShared)
            const uint32_t len = arg_u32(arena_, ctx, 1);
            const uint32_t usage = arg_u32(arena_, ctx, 2);
            const uint32_t out_va = arg_u32(arena_, ctx, 5);
            const uint32_t vb_va = alloc_com_object(ComKind::IDirect3DVertexBuffer9, 16);
            auto& bobj = objects_[vb_va];
            bobj.byte_size = len;
            bobj.staging_va = arena_.guest_heap_alloc(len, 16);
            if (rhi_) {
                bobj.rhi_handle = rhi_->create_buffer(len, (usage & 0x200u) != 0, false);
            }
            if (arena_.in_bounds(out_va, 4)) {
                runtime::mem_w32(mem, out_va, vb_va);
            }
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 27: { // CreateIndexBuffer(this, Length, Usage, Format, Pool, ppIB, pShared)
            const uint32_t len = arg_u32(arena_, ctx, 1);
            const uint32_t usage = arg_u32(arena_, ctx, 2);
            const uint32_t out_va = arg_u32(arena_, ctx, 5);
            const uint32_t ib_va = alloc_com_object(ComKind::IDirect3DIndexBuffer9, 16);
            auto& bobj = objects_[ib_va];
            bobj.byte_size = len;
            bobj.staging_va = arena_.guest_heap_alloc(len, 16);
            if (rhi_) {
                bobj.rhi_handle = rhi_->create_buffer(len, (usage & 0x200u) != 0, true);
            }
            if (arena_.in_bounds(out_va, 4)) {
                runtime::mem_w32(mem, out_va, ib_va);
            }
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 41: // BeginScene(this)
            if (rhi_) {
                rhi_->begin_frame();
            }
            stdcall_ret(arena_, ctx, 1, 0);
            return;
        case 42: // EndScene(this)
            stdcall_ret(arena_, ctx, 1, 0);
            return;
        case 43: { // Clear(this, Count, pRects, Flags, Color, Z, Stencil)
            const uint32_t flags = arg_u32(arena_, ctx, 3);
            const uint32_t color = arg_u32(arena_, ctx, 4);
            const uint32_t z_bits = arg_u32(arena_, ctx, 5);
            float z = 1.0f;
            std::memcpy(&z, &z_bits, 4);
            const uint32_t stencil = arg_u32(arena_, ctx, 6);
            if (rhi_) {
                rhi_->clear(flags, color, z, static_cast<uint8_t>(stencil));
            }
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 47: { // SetViewport(this, pViewport)
            const uint32_t vp_va = arg_u32(arena_, ctx, 1);
            if (rhi_ && arena_.in_bounds(vp_va, 24)) {
                rhi::Viewport vp{};
                vp.x = static_cast<float>(runtime::mem_r32(mem, vp_va + 0));
                vp.y = static_cast<float>(runtime::mem_r32(mem, vp_va + 4));
                vp.width = static_cast<float>(runtime::mem_r32(mem, vp_va + 8));
                vp.height = static_cast<float>(runtime::mem_r32(mem, vp_va + 12));
                vp.min_depth = runtime::mem_rf32(mem, vp_va + 16);
                vp.max_depth = runtime::mem_rf32(mem, vp_va + 20);
                rhi_->set_viewport(vp);
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 57: { // SetRenderState(this, State, Value)
            const uint32_t state = arg_u32(arena_, ctx, 1);
            const uint32_t val = arg_u32(arena_, ctx, 2);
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
        case 65: { // SetTexture(this, Stage, pTexture)
            const uint32_t stage = arg_u32(arena_, ctx, 1);
            const uint32_t tex_va = arg_u32(arena_, ctx, 2);
            uint32_t rhi_tex = 0;
            auto it = objects_.find(tex_va);
            if (it != objects_.end()) {
                rhi_tex = it->second.rhi_handle;
            }
            if (rhi_) {
                rhi_->bind_texture(stage, rhi_tex);
            }
            stdcall_ret(arena_, ctx, 3, 0);
            return;
        }
        case 82: { // DrawIndexedPrimitive(this, Type, BaseVtx, MinIdx, NumVerts, StartIdx, PrimCount)
            const uint32_t prim_count = arg_u32(arena_, ctx, 6);
            if (rhi_ && bound_vb_ && bound_ib_) {
                rhi_->draw_indexed(rhi::PrimitiveTopology::TriangleList, bound_vb_, bound_vb_stride_, bound_ib_, prim_count * 3u);
            }
            ++draw_call_count_;
            stdcall_ret(arena_, ctx, 7, 0);
            return;
        }
        case 92: { // SetVertexShader(this, pShader)
            bound_vs_ = arg_u32(arena_, ctx, 1);
            if (rhi_ && bound_vs_) {
                rhi_->bind_shaders(rhi_->load_shader_pair(bound_vs_, bound_ps_));
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 94: { // SetVertexShaderConstantF(this, StartReg, pConstantData, Vector4fCount)
            const uint32_t start = arg_u32(arena_, ctx, 1);
            const uint32_t data_va = arg_u32(arena_, ctx, 2);
            const uint32_t count = arg_u32(arena_, ctx, 3);
            if (rhi_ && arena_.in_bounds(data_va, static_cast<size_t>(count) * 16u)) {
                rhi_->set_vs_constants(start, reinterpret_cast<const float*>(arena_.ptr(data_va)), count);
            }
            stdcall_ret(arena_, ctx, 4, 0);
            return;
        }
        case 100: { // SetStreamSource(this, StreamNum, pStreamData, Offset, Stride)
            const uint32_t vb_va = arg_u32(arena_, ctx, 2);
            const uint32_t stride = arg_u32(arena_, ctx, 4);
            auto it = objects_.find(vb_va);
            bound_vb_ = (it != objects_.end()) ? it->second.rhi_handle : 0;
            bound_vb_stride_ = stride;
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 104: { // SetIndices(this, pIndexData)
            const uint32_t ib_va = arg_u32(arena_, ctx, 1);
            auto it = objects_.find(ib_va);
            bound_ib_ = (it != objects_.end()) ? it->second.rhi_handle : 0;
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 107: { // SetPixelShader(this, pShader)
            bound_ps_ = arg_u32(arena_, ctx, 1);
            if (rhi_ && bound_ps_) {
                rhi_->bind_shaders(rhi_->load_shader_pair(bound_vs_, bound_ps_));
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        case 109: { // SetPixelShaderConstantF(this, StartReg, pConstantData, Vector4fCount)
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
            stdcall_ret(arena_, ctx, 1, 0);
            return;
    }
}

void D3D9Hle::handle_texture(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 1:
        case 2:
            stdcall_ret(arena_, ctx, 1, 1);
            return;
        case 19: { // LockRect(this, Level, pLockedRect, pRect, Flags)
            const uint32_t rect_va = arg_u32(arena_, ctx, 2);
            if (arena_.in_bounds(rect_va, 8)) {
                runtime::mem_w32(mem, rect_va + 0, obj.width * 4u); // Pitch
                runtime::mem_w32(mem, rect_va + 4, obj.staging_va); // pBits
            }
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 20: { // UnlockRect(this, Level)
            if (rhi_ && obj.rhi_handle && arena_.in_bounds(obj.staging_va, obj.byte_size)) {
                rhi_->update_texture(obj.rhi_handle, arena_.ptr(obj.staging_va), obj.byte_size);
            }
            stdcall_ret(arena_, ctx, 2, 0);
            return;
        }
        default:
            stdcall_ret(arena_, ctx, 1, 0);
            return;
    }
}

void D3D9Hle::handle_buffer(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot, bool /*is_index*/) {
    uint8_t* mem = arena_.ptr(runtime::GuestArena::kArenaBase);
    switch (slot) {
        case 1:
        case 2:
            stdcall_ret(arena_, ctx, 1, 1);
            return;
        case 11: { // Lock(this, Offset, Size, ppbData, Flags)
            const uint32_t offset = arg_u32(arena_, ctx, 1);
            const uint32_t ppb_va = arg_u32(arena_, ctx, 3);
            if (arena_.in_bounds(ppb_va, 4)) {
                runtime::mem_w32(mem, ppb_va, obj.staging_va + offset);
            }
            stdcall_ret(arena_, ctx, 5, 0);
            return;
        }
        case 12: { // Unlock(this)
            if (rhi_ && obj.rhi_handle && arena_.in_bounds(obj.staging_va, obj.byte_size)) {
                rhi_->update_buffer(obj.rhi_handle, 0, arena_.ptr(obj.staging_va), obj.byte_size);
            }
            stdcall_ret(arena_, ctx, 1, 0);
            return;
        }
        default:
            stdcall_ret(arena_, ctx, 1, 0);
            return;
    }
}

void D3D9Hle::handle_d3dx_buffer(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot) {
    switch (slot) {
        case 1:
        case 2:
            stdcall_ret(arena_, ctx, 1, 1);
            return;
        case 3: // GetBufferPointer(this)
            stdcall_ret(arena_, ctx, 1, obj.staging_va);
            return;
        case 4: // GetBufferSize(this)
            stdcall_ret(arena_, ctx, 1, obj.byte_size);
            return;
        default:
            stdcall_ret(arena_, ctx, 1, 0);
            return;
    }
}

} // namespace zweinx::hle
