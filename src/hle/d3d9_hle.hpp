#pragma once

#include "rhi/rhi.hpp"
#include "runtime/guest_arena.hpp"
#include "runtime/guest_cpu.hpp"

#include <array>
#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace zweinx::hle {

class D3D9Hle {
public:
    static constexpr uint32_t kComStubBase = 0x1FF00000u;
    static constexpr uint32_t kComStubEnd = 0x1FF80000u;

    D3D9Hle(runtime::GuestArena& arena, rhi::Backend* rhi_backend);

    uint32_t create_d3d9(uint32_t sdk_version);
    uint32_t assemble_shader(const char* src, uint32_t src_len, uint32_t out_buf_ptr_va);

    bool is_com_stub(uint32_t va) const { return va >= kComStubBase && va < kComStubEnd; }
    bool dispatch_com_stub(runtime::GuestCtx& ctx, uint32_t stub_va);

    void register_shader_hash(const std::string& sha256_12, uint32_t shader_id);

    uint32_t present_count() const { return present_count_; }
    uint32_t draw_call_count() const { return draw_call_count_; }
    uint32_t created_textures() const { return static_cast<uint32_t>(textures_.size()); }
    const std::set<uint32_t>& unhandled_device_slots() const { return unhandled_device_slots_; }

private:
    enum class ComKind : uint8_t {
        IDirect3D9 = 1,
        IDirect3DDevice9 = 2,
        IDirect3DTexture9 = 3,
        IDirect3DVertexBuffer9 = 4,
        IDirect3DIndexBuffer9 = 5,
        ID3DXBuffer = 6,
        IDirect3DSurface9 = 7,
        IDirect3DVertexShader9 = 8,
        IDirect3DPixelShader9 = 9,
        IDirect3DVertexDeclaration9 = 10,
    };

    struct ComObject {
        ComKind kind;
        uint32_t guest_va = 0;
        uint32_t rhi_handle = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t byte_size = 0;
        uint32_t staging_va = 0;
        uint32_t shader_id = 0;
        uint32_t d3d_fmt = 21; // D3DFMT_A8R8G8B8
        uint32_t parent_tex_va = 0;
        uint32_t lock_staging_va = 0;
        uint32_t lock_x = 0;
        uint32_t lock_y = 0;
        uint32_t lock_w = 0;
        uint32_t lock_h = 0;
        rhi::TextureFormat fmt = rhi::TextureFormat::RGBA8;
        std::vector<uint8_t> rgba_cache;
    };

    uint32_t alloc_com_object(ComKind kind, uint32_t vtable_slots);
    uint32_t vtable_for(ComKind kind, uint32_t slots);
    uint32_t acquire_tex_staging(uint32_t byte_size);
    void lock_rect_common(ComObject& obj, uint32_t locked_rect_va, uint32_t rect_va);
    void fill_device_caps(uint32_t pcaps);
    void upload_texture_converted(ComObject& obj);

    void handle_d3d9(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot);
    void handle_device(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot);
    void handle_texture(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot);
    void handle_surface(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot);
    void handle_buffer(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot, bool is_index);
    void handle_d3dx_buffer(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot);

    runtime::GuestArena& arena_;
    rhi::Backend* rhi_ = nullptr;

    std::unordered_map<uint8_t, uint32_t> vtables_;
    std::unordered_map<uint32_t, ComObject> objects_;
    std::unordered_map<uint32_t, std::pair<ComKind, uint32_t>> stub_map_;
    std::unordered_map<std::string, uint32_t> shader_hashes_;

    uint32_t next_stub_va_ = kComStubBase;
    uint32_t shared_tex_staging_va_[2] = {0, 0};
    uint32_t shared_tex_staging_cap_[2] = {0, 0};
    uint32_t staging_slot_ = 0;
    uint32_t backbuffer_va_ = 0;
    uint32_t depthbuffer_va_ = 0;
    uint32_t screen_w_ = 1280;
    uint32_t screen_h_ = 720;
    uint32_t active_rt_w_ = 1280;
    uint32_t active_rt_h_ = 720;
    bool rendering_to_texture_ = false;

    uint32_t present_count_ = 0;
    uint32_t draw_call_count_ = 0;
    uint32_t bound_tex0_va_ = 0;
    uint32_t bound_vb_ = 0;
    uint32_t bound_vb_stride_ = 0;
    uint32_t bound_ib_ = 0;
    uint32_t bound_vs_ = 0;
    uint32_t bound_ps_ = 0;
    uint32_t bound_fvf_ = 0;
    rhi::BufferHandle transient_vb_ = 0;
    rhi::BufferHandle transient_ib_ = 0;
    rhi::Viewport current_vp_{};
    rhi::BlendState blend_{};
    rhi::DepthState depth_{};
    std::unordered_map<uint32_t, uint32_t> render_states_;
    std::unordered_map<uint32_t, std::array<float, 16>> transforms_;
    std::vector<uint32_t> textures_;
    std::set<uint32_t> unhandled_device_slots_;
};

} // namespace zweinx::hle
