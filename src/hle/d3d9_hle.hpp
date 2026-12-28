#pragma once

#include "packs/packs.hpp"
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
    static constexpr uint32_t kComStubBase = 0x3FF00000u;
    static constexpr uint32_t kComStubEnd = 0x3FF80000u;

    D3D9Hle(runtime::GuestArena& arena, rhi::Backend* rhi_backend);

    void set_display_resolution(uint32_t w, uint32_t h) {
        screen_w_ = active_rt_w_ = w;
        screen_h_ = active_rt_h_ = h;
    }

    uint32_t create_d3d9(uint32_t sdk_version);
    uint32_t assemble_shader(const char* src, uint32_t src_len, uint32_t out_buf_ptr_va);

    bool is_com_stub(uint32_t va) const { return va >= kComStubBase && va < kComStubEnd; }
    bool dispatch_com_stub(runtime::GuestCtx& ctx, uint32_t stub_va);

    void set_render_state_fast(uint32_t state, uint32_t val);
    uint32_t get_render_state_fast(uint32_t state) const {
        return (state < render_states_.size()) ? render_states_[state] : 0u;
    }
    void set_tss_fast(uint32_t stage, uint32_t type, uint32_t val);
    void set_sampler_fast(uint32_t samp, uint32_t type, uint32_t val);
    void set_texture_fast(uint32_t stage, uint32_t tex_va);
    void set_vs_const_f_fast(uint32_t start, const float* data, uint32_t count);
    void set_vs_const_f_va_fast(uint32_t start, uint32_t data_va, uint32_t count);
    void set_indices_fast(uint32_t ib_va);
    void set_vs_fast(uint32_t vs_va);
    void set_stream_source_fast(uint32_t stream, uint32_t vb_va, uint32_t offset, uint32_t stride);
    void draw_indexed_fast(uint32_t ptype, int32_t base_vertex, uint32_t start_index, uint32_t prim_count);

    bool rhi_supports_astc() const { return rhi_ && rhi_->supports_astc(); }
    void register_pending_astc(uint32_t rgb_va, uint32_t alpha_va, packs::ZastTexture&& tex);
    bool try_create_astc_texture_00483050(uint8_t* mem, uint32_t tex_obj_va, uint32_t w, uint32_t h,
                                          uint32_t rgb_va, uint32_t alpha_va, uint32_t mip_flag);

    uint32_t present_count() const { return present_count_; }
    uint32_t draw_call_count() const { return draw_call_count_; }
    uint32_t created_textures() const { return created_textures_; }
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
        ComKind kind{};
        bool alive = false;
        uint32_t obj_id = 0;
        uint32_t ref_count = 1;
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
        uint32_t lock_buf_off = 0;
        uint32_t lock_buf_size = 0;
        rhi::TextureFormat fmt = rhi::TextureFormat::RGBA8;
        bool has_readback_data = false;
        bool is_depth_surface = false;
        bool is_sysmem = false;
        bool lock_buf_readonly = false;
        std::vector<uint8_t> rgba_cache;
        std::vector<uint8_t> dxt_cache;
    };

    ComObject* lookup_obj(uint32_t va);
    ComObject& resolve_surface_target(ComObject& obj);
    void downgrade_bcn_to_rgba8(ComObject& target);
    void adopt_astc_texture(uint32_t src_va, uint32_t dst_va);
    uint32_t alloc_com_object(ComKind kind, uint32_t vtable_slots);
    uint32_t release_com_object(uint32_t va);
    uint32_t vtable_for(ComKind kind, uint32_t slots);
    uint32_t acquire_tex_staging(uint32_t byte_size);
    bool lock_rect_common(ComObject& obj, uint32_t locked_rect_va, uint32_t rect_va);
    void fill_device_caps(uint32_t pcaps);
    void upload_texture_converted(ComObject& obj);
    void sync_ff_ps_constants();
    void apply_render_target(bool reset_viewport);
    void ensure_transient_buffers(size_t vb_bytes, size_t ib_bytes);
    rhi::BufferHandle ensure_seq_ib16(uint32_t count);
    void transform_ff_pos(float& x, float& y, float& z, bool is_rhw, bool flip_rtt_y) const;

    void handle_d3d9(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot);
    void handle_device(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot);
    void handle_texture(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot);
    void handle_surface(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot);
    void handle_buffer(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot, bool is_index);
    void handle_d3dx_buffer(runtime::GuestCtx& ctx, ComObject& obj, uint32_t slot);

    runtime::GuestArena& arena_;
    rhi::Backend* rhi_ = nullptr;

    std::unordered_map<uint8_t, uint32_t> vtables_;
    std::vector<ComObject> objects_;
    std::vector<uint32_t> free_obj_ids_;
    std::vector<std::pair<ComKind, uint32_t>> stub_table_;

    uint32_t next_stub_va_ = kComStubBase;
    uint32_t shared_tex_staging_va_[2] = {0, 0};
    uint32_t shared_tex_staging_cap_[2] = {0, 0};
    uint32_t staging_slot_ = 0;
    uint32_t backbuffer_va_ = 0;
    uint32_t depthbuffer_va_ = 0;
    uint32_t active_rt_surf_va_ = 0;
    uint32_t active_ds_surf_va_ = 0;
    uint32_t screen_w_ = 1280;
    uint32_t screen_h_ = 720;
    uint32_t active_rt_w_ = 1280;
    uint32_t active_rt_h_ = 720;
    bool rendering_to_texture_ = false;

    uint32_t present_count_ = 0;
    uint32_t draw_call_count_ = 0;
    [[maybe_unused]] uint32_t prev_present_draws_ = 0;
    uint32_t created_textures_ = 0;
    std::array<uint32_t, 8> bound_tex_va_{};
    std::array<std::array<uint32_t, 32>, 8> tss_{};
    std::array<std::array<uint32_t, 16>, 8> sampler_states_{};
    std::array<uint32_t, 256> render_states_{};
    uint32_t bound_vb_ = 0;
    uint32_t bound_vb_stride_ = 0;
    uint32_t bound_ib_ = 0;
    bool bound_ib_32bit_ = false;
    uint32_t bound_vs_ = 0;
    uint32_t bound_ps_ = 0;
    uint32_t bound_vs_id_ = 0;
    uint32_t bound_ps_id_ = 0;
    uint32_t bound_fvf_ = 0;
    bool alpha_test_enabled_ = false;
    uint32_t alpha_ref_ = 0;
    uint32_t alpha_func_ = 8; // D3DCMP_ALWAYS
    bool ff_ps_dirty_ = true;
    rhi::BufferHandle transient_vb_ = 0;
    rhi::BufferHandle transient_ib_ = 0;
    rhi::BufferHandle seq_ib_16_ = 0;
    size_t transient_vb_cap_ = 0;
    size_t transient_ib_cap_ = 0;
    uint32_t seq_ib_16_count_ = 0;
    rhi::Viewport current_vp_{};
    rhi::BlendState blend_{};
    rhi::DepthState depth_{};
    uint8_t cull_mode_ = 3; // D3DCULL_CCW
    int8_t last_vs_yflip_ = -1;
    std::array<bool, 128> vs_has_ot1_{};
    std::array<bool, 128> vs_has_ofog_{};
    struct Quad4UvVert { float x, y, z, r, g, b, a, u0, v0, u1, v1, u2, v2, u3, v3, sr, sg, sb, sa; };
    struct SimpleVert { float x, y, z, u, v, r, g, b, a, sr, sg, sb, sa; };
    std::vector<uint32_t> up_idxs32_;
    std::vector<Quad4UvVert> up_quad_verts_;
    std::vector<SimpleVert> up_simple_verts_;
    std::vector<uint8_t> tex_upload_scratch_;
    // Fixed slots: 0=World(256), 1=View(2), 2=Projection(3), 3..10=Texture0..7(16..23)
    std::array<std::array<float, 16>, 11> transforms_{{
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
        {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1},
    }};
    mutable bool wvp_dirty_ = true;
    mutable std::array<float, 16> cached_wvp_{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    struct PendingAstcTex {
        uint32_t rgb_va = 0;
        uint32_t alpha_va = 0;
        packs::ZastTexture tex;
    };
    std::vector<PendingAstcTex> pending_astc_;
    std::set<uint32_t> unhandled_device_slots_;
};

} // namespace zweinx::hle
