#pragma once

#include "rhi/rhi.hpp"

#include <deko3d.hpp>
#include <array>
#include <string>
#include <unordered_map>

namespace zweinx::rhi {

class Deko3dBackend final : public Backend {
public:
    static constexpr uint32_t kNumFramebuffers = 2;
    static constexpr uint32_t kMaxTextures = 1024;
    static constexpr uint32_t kMaxSamplers = 16;

    Deko3dBackend() = default;
    ~Deko3dBackend() override;

    bool init(uint32_t width, uint32_t height) override;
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
    void destroy_texture(TextureHandle h) override;
    void set_render_target(TextureHandle color, TextureHandle depth) override;

    ShaderHandle load_shader_pair(uint32_t vs_id, uint32_t ps_id) override;
    void bind_shaders(ShaderHandle pair) override;
    void set_vs_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) override;
    void set_ps_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) override;

    void set_blend_state(const BlendState& state) override;
    void set_depth_state(const DepthState& state) override;
    void bind_texture(uint32_t stage, TextureHandle tex) override;
    void draw_indexed(PrimitiveTopology topo, BufferHandle vb, uint32_t stride, BufferHandle ib, uint32_t index_count) override;

    bool default_shaders_loaded() const { return default_shaders_loaded_; }
    uint32_t tex_pool_used_bytes() const { return tex_cursor_; }

private:
    struct DkBuf {
        uint32_t offset = 0;
        size_t size = 0;
        bool dynamic = false;
        bool is_index = false;
        uint32_t active_offset = 0;
        size_t active_size = 0;
    };

    struct DkTex {
        dk::Image image{};
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t desc_slot = 0;
        bool render_target = false;
    };

    bool load_dksh_file(const std::string& path, dk::Shader& out_shader);
    void upload_rgba_to_image(const dk::Image& img, uint32_t w, uint32_t h, const void* data, size_t size);
    void bind_active_render_target();

    bool initialized_ = false;
    bool in_frame_ = false;
    bool default_shaders_loaded_ = false;
    uint32_t width_ = 1280;
    uint32_t height_ = 720;
    int current_slot_ = -1;
    TextureHandle active_rt_ = 0;
    TextureHandle bound_tex0_ = 0;

    dk::UniqueDevice device_;
    dk::UniqueQueue queue_;
    dk::UniqueMemBlock fb_memblock_;
    dk::UniqueMemBlock tex_memblock_;
    dk::UniqueMemBlock staging_memblock_;
    dk::UniqueMemBlock code_memblock_;
    dk::UniqueMemBlock desc_memblock_;
    dk::UniqueMemBlock ubo_memblock_;
    dk::UniqueMemBlock cmdbuf_memblock_;
    dk::UniqueMemBlock upload_cmd_memblock_;
    dk::UniqueMemBlock data_memblock_;
    dk::UniqueMemBlock dynamic_ring_memblock_;
    dk::UniqueCmdBuf cmdbuf_;
    dk::UniqueCmdBuf upload_cmdbuf_;
    dk::UniqueSwapchain swapchain_;
    std::array<dk::Image, kNumFramebuffers> framebuffers_{};
    dk::Image depth_buffer_{};
    dk::Image white_image_{};
    dk::Shader default_vs_{};
    dk::Shader default_fs_{};

    uint32_t data_cursor_ = 0;
    uint32_t dynamic_ring_cursor_ = 0;
    uint32_t tex_cursor_ = 0;
    uint32_t code_cursor_ = 0;
    uint32_t next_desc_slot_ = 1; // slot 0 reserved for 1x1 white fallback
    uint32_t next_handle_ = 1;
    uint32_t sampler_set_offset_ = 0;
    std::unordered_map<uint32_t, DkBuf> buffers_;
    std::unordered_map<uint32_t, DkTex> textures_;
};

} // namespace zweinx::rhi
