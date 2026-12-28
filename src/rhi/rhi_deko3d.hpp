#pragma once

#include "rhi/rhi.hpp"
#include "rhi/rhi_deko3d_policy.hpp"

#include <deko3d.hpp>
#include <array>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace zweinx::rhi {

class Deko3dBackend final : public Backend {
public:
    static constexpr uint32_t kNumFramebuffers = 3;
    static constexpr uint32_t kMaxInFlight = 2;
    static constexpr uint32_t kMaxTextures = 2048;
    static constexpr uint32_t kMaxSamplers = 128;

    Deko3dBackend() = default;
    ~Deko3dBackend() override;

    bool init(uint32_t width, uint32_t height) override;
    bool supports_astc() const override { return true; }
    void shutdown() override;
    void begin_frame() override;
    void end_frame_and_present() override;

    void set_viewport(const Viewport& vp) override;
    void clear(uint32_t flags, uint32_t argb, float depth, uint8_t stencil) override;

    BufferHandle create_buffer(size_t size, bool dynamic, bool is_index) override;
    void update_buffer(BufferHandle h, size_t offset, const void* data, size_t size) override;
    void destroy_buffer(BufferHandle h) override;

    TextureHandle create_texture(uint32_t width, uint32_t height, TextureFormat fmt, bool render_target) override;
    TextureHandle create_texture_mips(uint32_t width, uint32_t height, uint32_t mip_levels,
                                      TextureFormat fmt, bool opaque_alpha) override;
    void update_texture(TextureHandle h, const void* data, size_t size) override;
    void update_texture_mips(TextureHandle h, const void* data, size_t size,
                             uint32_t mip_levels, bool all_pixels_opaque) override;
    bool read_texture(TextureHandle h, uint8_t* rgba_out, size_t size) override;
    void destroy_texture(TextureHandle h) override;
    void set_render_target(TextureHandle color, TextureHandle depth) override;

    ShaderHandle load_shader_pair(uint32_t vs_id, uint32_t ps_id) override;
    void bind_shaders(ShaderHandle pair) override;
    void set_vs_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) override;
    void set_ps_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) override;

    void set_blend_state(const BlendState& state) override;
    void set_depth_state(const DepthState& state) override;
    void set_cull_mode(uint8_t d3d_cull_mode, bool flip_winding = false) override;
    void bind_texture(uint32_t stage, TextureHandle tex) override;
    void set_sampler_wrap(uint32_t stage, uint8_t addr_u, uint8_t addr_v) override;
    void set_sampler_filter(uint32_t stage, bool point_filter, bool no_mip) override;
    void draw_indexed(PrimitiveTopology topo, BufferHandle vb, uint32_t stride, BufferHandle ib, uint32_t index_count,
                      uint32_t start_index = 0, int32_t base_vertex = 0,
                      VertexLayout layout = VertexLayout::UiSimple, bool index_32bit = false) override;
    void add_d3d9_cpu_ns(uint64_t ns) override { stat_d3d9_ns_ += ns; }
    void set_output_resolution(uint32_t out_w, uint32_t out_h);

    bool default_shaders_loaded() const { return default_shaders_loaded_; }
    uint32_t tex_pool_used_bytes() const { return tex_pool_.used_bytes; }

private:
    struct PoolAllocator {
        uint32_t capacity = 0;
        uint32_t used_bytes = 0;
        std::map<uint32_t, uint32_t> free_blocks;

        void reset(uint32_t cap);
        uint32_t alloc(uint32_t size, uint32_t align);
        void free(uint32_t offset, uint32_t size);
    };

    struct DkBuf {
        uint32_t offset = 0;
        size_t size = 0;
        bool alive = false;
        bool dynamic = false;
        bool is_index = false;
        uint32_t active_offset = 0;
        size_t active_size = 0;
        uint32_t active_ring_slot = 0;
        bool active_in_ring = false;
        bool v2_alpha_scanned = false;
        bool all_v2_alpha_one = false;
        uint32_t v2_alpha_stride = 0;
        uint64_t content_gen = 0;
        uint64_t data_used_epoch = 0;
        uint64_t used_epoch = 0;
        std::vector<uint8_t> v2_alpha_flags;
        std::vector<uint8_t> shadow;
    };

    struct DrawV2AlphaKey {
        uint32_t vb = 0;
        uint32_t ib = 0;
        uint64_t vb_gen = 0;
        uint64_t ib_gen = 0;
        uint32_t start_index = 0;
        uint32_t index_count = 0;
        int32_t base_vertex = 0;
        uint32_t stride_and_idx32 = 0;

        bool operator==(const DrawV2AlphaKey& o) const noexcept {
            return vb == o.vb && ib == o.ib && vb_gen == o.vb_gen && ib_gen == o.ib_gen &&
                   start_index == o.start_index && index_count == o.index_count &&
                   base_vertex == o.base_vertex && stride_and_idx32 == o.stride_and_idx32;
        }
    };

    struct DrawV2AlphaKeyHash {
        size_t operator()(const DrawV2AlphaKey& k) const noexcept {
            uint64_t h = 14695981039346656037ull;
            auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ull; };
            mix((static_cast<uint64_t>(k.vb) << 32) | k.ib);
            mix(k.vb_gen ^ (k.ib_gen * 0x9e3779b97f4a7c15ull));
            mix((static_cast<uint64_t>(k.start_index) << 32) | k.index_count);
            mix((static_cast<uint64_t>(static_cast<uint32_t>(k.base_vertex)) << 32) | k.stride_and_idx32);
            return static_cast<size_t>(h);
        }
    };

    struct DkTex {
        dk::Image image{};
        dk::Image depth_image{};
        dk::Image scaled_image{};
        dk::Image scaled_depth_image{};
        uint32_t color_off = 0;
        uint32_t color_size = 0;
        uint32_t depth_off = 0;
        uint32_t depth_size = 0;
        uint32_t scaled_color_off = 0;
        uint32_t scaled_color_size = 0;
        uint32_t scaled_depth_off = 0;
        uint32_t scaled_depth_size = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t scaled_w = 0;
        uint32_t scaled_h = 0;
        uint32_t desc_slot = 0;
        uint32_t mip_levels = 1;
        TextureFormat fmt = TextureFormat::RGBA8;
        bool alive = false;
        bool render_target = false;
        bool has_depth = false;
        bool is_depth_only = false;
        bool has_scaled = false;
        bool has_scaled_depth = false;
        bool opaque_alpha = false;
        bool all_pixels_opaque = false;
    };

    struct RetiredResource {
        bool is_tex = false;
        uint32_t off0 = 0;
        uint32_t sz0 = 0;
        uint32_t off1 = 0;
        uint32_t sz1 = 0;
        uint32_t desc_slot = 0;
    };

    struct CmdBufOverflowCtx {
        Deko3dBackend* self = nullptr;
        int slot = -1; // -1 for upload_cmdbuf_, 0..kMaxInFlight-1 for frame cmdbufs_
    };

    static void on_cmdbuf_add_mem(void* user_data, DkCmdBuf cmdbuf, size_t min_req_size);
    void reset_cmdbuf_if_overflowed(int slot);

    dk::CmdBuf& cur_cmdbuf() { return cmdbufs_[frame_slot_]; }
    bool load_dksh_file(const std::string& path, dk::Shader& out_shader);
    void ensure_in_frame();
    void flush_cmdbuf_mid_frame();
    void wait_slot(uint32_t slot);
    void on_slot_complete(uint32_t slot);
    void wait_all_idle();
    void retire_or_free(const RetiredResource& r);
    void reclaim_gpu_resources();
    uint32_t ring_alloc(size_t size);
    TextureHandle create_texture_impl(uint32_t width, uint32_t height, uint32_t req_mips,
                                      TextureFormat fmt, bool render_target, bool opaque_alpha);
    void upload_texture_to_image(const DkTex& tex, const void* data, size_t size);
    void upload_astc_mips_to_image(const DkTex& tex, const void* data, size_t size, uint32_t mip_levels);
    void flush_upload_batch();
    void bind_frame_base_state();
    void apply_active_viewport_scissor();
    void bind_active_render_target();
    void flush_render_target();
    void apply_pending_output_resolution();
    void active_tex_dims(const DkTex& t, uint32_t& pw, uint32_t& ph) const;
    const dk::Image& active_color_image(const DkTex& t) const;
    const dk::Image& active_depth_image(const DkTex& t) const;
    bool compute_draw_v2_alpha_one(BufferHandle vb, uint32_t stride, BufferHandle ib, uint32_t index_count,
                                   uint32_t start_index, int32_t base_vertex, VertexLayout layout, bool index_32bit);
    Deko3dDrawAlphaState build_draw_alpha_state(bool v2_alpha_one) const;
    bool is_opaque_draw(bool v2_alpha_one = false) const;
    bool can_disable_opaque_blend(bool v2_alpha_one) const;
    void sync_bound_shaders(bool v2_alpha_one = false);
    void mark_all_consts_dirty();

    bool initialized_ = false;
    bool in_frame_ = false;
    bool default_shaders_loaded_ = false;
    bool descriptors_dirty_ = false;
    bool images_dirty_ = false;
    bool buf_cache_dirty_ = false;
    bool rt_dirty_ = false;
    bool upload_batch_open_ = false;
    uint32_t upload_staging_cursor_ = 0;
    uint32_t width_ = 1280;
    uint32_t height_ = 720;
    uint32_t out_width_ = 1280;
    uint32_t out_height_ = 720;
    uint32_t pending_out_w_ = 0;
    uint32_t pending_out_h_ = 0;
    bool use_scaled_rt_ = false;
    uint32_t frame_slot_ = 0;
    TextureHandle active_rt_ = 0;
    TextureHandle active_ds_ = 0;
    std::array<TextureHandle, 4> bound_tex_{};
    std::array<uint8_t, 4> bound_samp_{};
    std::array<DkResHandle, 4> cmd_bound_tex_{};
    bool cmd_tex_valid_ = false;
    ShaderHandle active_shader_pair_ = 1;
    uint32_t cmd_shader_key_ = 0;
    uint32_t cmd_vtx_layout_ = UINT32_MAX;
    BlendState current_blend_{};
    BlendState cmd_blend_{};
    bool cmd_blend_valid_ = false;
    bool cmd_blend_enabled_ = false;
    DepthState current_depth_{};
    DepthState cmd_depth_{};
    bool cmd_depth_valid_ = false;
    uint8_t current_cull_mode_ = 1;
    uint8_t cmd_cull_mode_ = 0xffu;
    Viewport current_vp_{};
    bool has_custom_vp_ = false;
    std::array<float, 97 * 4> vs_consts_{};
    std::array<float, 20 * 4> ps_consts_{};
    bool vs_ubo_dirty_ = true;
    bool ps_ubo_dirty_ = true;

    dk::UniqueDevice device_;
    dk::UniqueQueue queue_;
    dk::UniqueMemBlock fb_memblock_;
    dk::UniqueMemBlock tex_memblock_;
    dk::UniqueMemBlock code_memblock_;
    dk::UniqueMemBlock desc_memblock_;
    dk::UniqueMemBlock query_memblock_;
    dk::UniqueMemBlock upload_cmd_memblock_;
    dk::UniqueMemBlock data_memblock_;
    std::array<dk::UniqueMemBlock, kMaxInFlight> cmdbuf_memblocks_{};
    std::array<dk::UniqueMemBlock, kMaxInFlight> ubo_ring_memblocks_{};
    std::array<dk::UniqueMemBlock, kMaxInFlight> dynamic_ring_memblocks_{};
    std::array<dk::UniqueMemBlock, kMaxInFlight> staging_memblocks_{};
    std::array<dk::UniqueCmdBuf, kMaxInFlight> cmdbufs_{};
    std::array<std::vector<dk::UniqueMemBlock>, kMaxInFlight> cmdbuf_overflow_{};
    std::array<CmdBufOverflowCtx, kMaxInFlight> cmdbuf_cb_ctx_{};
    std::vector<dk::UniqueMemBlock> upload_cmd_overflow_{};
    CmdBufOverflowCtx upload_cb_ctx_{};
    std::array<dk::Fence, kMaxInFlight> frame_fences_{};
    std::array<bool, kMaxInFlight> frame_submitted_{};
    std::array<bool, kMaxInFlight> slot_has_gpu_query_{};
    std::array<uint64_t, kMaxInFlight> slot_epochs_{};
    std::array<uint32_t, kMaxInFlight> ubo_ring_cursors_{};
    std::array<uint32_t, kMaxInFlight> dynamic_ring_cursors_{};
    std::array<uint32_t, kMaxInFlight> staging_cursors_{};
    std::array<std::vector<BufferHandle>, kMaxInFlight> slot_renamed_{};
    std::array<std::vector<RetiredResource>, kMaxInFlight> retire_queues_{};

    dk::UniqueCmdBuf upload_cmdbuf_;
    dk::UniqueSwapchain swapchain_;
    std::array<dk::Image, kNumFramebuffers> framebuffers_{};
    dk::Image virtual_fb_{};
    dk::Image depth_buffer_{};
    dk::Image white_image_{};
    dk::Image self_copy_img_{};
    uint32_t self_copy_off_ = 0;
    uint32_t self_copy_size_ = 0;
    uint32_t self_copy_w_ = 0;
    uint32_t self_copy_h_ = 0;
    uint32_t self_copy_desc_slot_ = 0;
    bool self_copy_opaque_ = false;
    dk::Shader default_vs_{};
    dk::Shader default_fs_{};
    dk::Shader default_ui_opaque_fs_{};
    dk::Shader default_ui_fast_opaque_fs_{};
    dk::Shader default_ui_fast_cutout_fs_{};
    dk::Shader mesh_ff_fs_{};
    dk::Shader mesh_ff_opaque_fs_{};
    dk::Shader mesh_ff_fast_opaque_fs_{};
    dk::Shader mesh_ff_fast_fog_opaque_fs_{};
    dk::Shader mesh_ff_fast_spec_opaque_fs_{};
    dk::Shader mesh_ff_fast_specfog_opaque_fs_{};
    dk::Shader mesh_ff_fast_cutout_fs_{};
    dk::Shader quad_4uv_vs_{};
    bool default_ui_opaque_loaded_ = false;
    bool default_ui_fast_opaque_loaded_ = false;
    bool default_ui_fast_cutout_loaded_ = false;
    bool mesh_ff_loaded_ = false;
    bool mesh_ff_opaque_loaded_ = false;
    bool mesh_ff_fast_opaque_loaded_ = false;
    bool mesh_ff_fast_fog_opaque_loaded_ = false;
    bool mesh_ff_fast_spec_opaque_loaded_ = false;
    bool mesh_ff_fast_specfog_opaque_loaded_ = false;
    bool mesh_ff_fast_cutout_loaded_ = false;
    bool quad_4uv_loaded_ = false;
    std::array<dk::Shader, 128> loaded_shaders_{};
    std::array<bool, 128> shader_loaded_{};
    std::array<dk::Shader, 128> loaded_shaders_opaque_{};
    std::array<bool, 128> shader_opaque_loaded_{};
    uint64_t next_buf_gen_ = 1;
    std::unordered_map<DrawV2AlphaKey, bool, DrawV2AlphaKeyHash> draw_v2_alpha_cache_;

    PoolAllocator data_pool_{};
    PoolAllocator tex_pool_{};
    uint32_t code_cursor_ = 0;
    uint32_t next_desc_slot_ = 1; // slot 0 reserved for 1x1 white fallback
    std::vector<uint32_t> free_desc_slots_;
    uint32_t sampler_set_offset_ = 0;
    uint64_t epoch_ = 1;
    uint64_t completed_epoch_ = 0;
    std::vector<DkBuf> buffers_;
    std::vector<uint32_t> free_buf_handles_;
    std::vector<DkTex> textures_;
    std::vector<uint32_t> free_tex_handles_;

    // Lightweight per-window Switch telemetry (printed every 300 frames).
    uint64_t stat_window_tick_ = 0;
    uint32_t stat_frames_ = 0;
    uint32_t stat_draws_ = 0;
    uint32_t stat_rtsw_ = 0;
    uint32_t stat_tex_up_ = 0;
    static constexpr uint32_t kMaxGpuPasses = 16;
    uint32_t stat_tris_ = 0;
#ifdef ZWEINX_PROFILE_RECOMP
    struct GpuPassMeta {
        uint32_t rt = 0;
        uint32_t rw = 0;
        uint32_t rh = 0;
        uint32_t vpw = 0;
        uint32_t vph = 0;
        uint32_t draws = 0;
        uint32_t tris = 0;
        uint32_t non_fast = 0;
        uint32_t cutout = 0;
        uint32_t zw0 = 0;
        uint32_t custom_ps = 0;
        uint32_t multi_tex = 0;
    };
    std::array<std::array<GpuPassMeta, kMaxGpuPasses>, kMaxInFlight> slot_passes_{};
    std::array<uint32_t, kMaxInFlight> slot_pass_count_{};
    std::array<GpuPassMeta, kMaxGpuPasses> last_passes_{};
    std::array<double, kMaxGpuPasses> last_pass_ms_{};
    uint32_t last_pass_count_ = 0;
    uint32_t stat_afunc_hist_[9]{};
    uint32_t stat_af5_blend_ = 0;
    uint32_t stat_af5_arefhi_ = 0;
    uint32_t stat_af5_textrans_ = 0;
    uint32_t stat_cull_hist_[4]{};
    uint32_t stat_zw0_ = 0;
    uint32_t stat_bl_noop_ = 0;
    uint32_t stat_fast_sh_ = 0;
    uint32_t stat_opaque_draws_ = 0;
#endif
    uint32_t stat_read_tex_ = 0;
    uint32_t stat_mid_flush_ = 0;
    uint32_t stat_self_copy_ = 0;
    uint32_t stat_gpu_frames_ = 0;
    uint64_t stat_buf_bytes_ = 0;
    uint64_t stat_gpu_ns_ = 0;
    uint64_t stat_wait_fence_ns_ = 0;
    uint64_t stat_wait_acq_ns_ = 0;
    uint64_t stat_d3d9_ns_ = 0;
};

} // namespace zweinx::rhi
