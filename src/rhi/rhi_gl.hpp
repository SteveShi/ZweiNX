#pragma once

#include "rhi/rhi.hpp"

#include <array>
#include <string>
#include <unordered_map>
#include <vector>

struct SDL_Window;

namespace zweinx::rhi {

class GlBackend final : public Backend {
public:
    explicit GlBackend(bool hidden_window = true);
    ~GlBackend() override;

    bool init(uint32_t width, uint32_t height) override;
    bool needs_rtt_y_flip() const override { return true; }
    void shutdown() override;
    void begin_frame() override;
    void end_frame_and_present() override;

    void set_viewport(const Viewport& vp) override;
    void clear(uint32_t flags, uint32_t argb, float depth, uint8_t stencil) override;

    BufferHandle create_buffer(size_t size, bool dynamic, bool is_index) override;
    void update_buffer(BufferHandle h, size_t offset, const void* data, size_t size) override;
    void destroy_buffer(BufferHandle h) override;

    TextureHandle create_texture(uint32_t width, uint32_t height, TextureFormat fmt, bool render_target) override;
    void update_texture(TextureHandle h, const void* data, size_t size) override;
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

    bool save_framebuffer_ppm(const std::string& path) const;

private:
    struct GlBuffer {
        uint32_t gl_id = 0;
        size_t size = 0;
        bool is_index = false;
    };
    struct GlTexture {
        uint32_t gl_id = 0;
        uint32_t fbo_id = 0;
        uint32_t depth_rbo = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        bool opaque_alpha = false;
        TextureFormat fmt = TextureFormat::RGBA8;
    };

    bool hidden_window_ = true;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    SDL_Window* window_ = nullptr;
    void* gl_ctx_ = nullptr;
    uint32_t default_vao_ = 0;
    uint32_t default_prog_ = 0;
    uint32_t active_prog_ = 0;
    uint32_t vs_ubo_ = 0;
    uint32_t ps_ubo_ = 0;
    bool vs_consts_dirty_ = true;
    bool ps_consts_dirty_ = true;
    bool depth_write_enabled_ = true;
    uint32_t offscreen_fbo_ = 0;
    uint32_t active_fbo_ = 0;
    uint32_t offscreen_color_ = 0;
    uint32_t offscreen_depth_ = 0;
    uint32_t white_tex_ = 0;
    TextureHandle active_rt_ = 0;
    std::array<TextureHandle, 8> bound_tex_{};
    uint32_t self_copy_tex_ = 0;
    uint32_t self_copy_fbo_ = 0;
    uint32_t self_copy_w_ = 0;
    uint32_t self_copy_h_ = 0;

    uint32_t next_handle_ = 1;
    std::unordered_map<uint32_t, GlBuffer> buffers_;
    std::unordered_map<uint32_t, GlTexture> textures_;
    std::unordered_map<uint64_t, uint32_t> shader_progs_;
    std::vector<float> vs_consts_;
    std::vector<float> ps_consts_;
    std::array<uint8_t, 8> wrap_u_{};
    std::array<uint8_t, 8> wrap_v_{};
    std::array<bool, 8> point_filter_{};
};

} // namespace zweinx::rhi
