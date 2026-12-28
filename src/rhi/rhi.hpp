#pragma once

#include <cstddef>
#include <cstdint>

namespace zweinx::rhi {

using BufferHandle = uint32_t;
using TextureHandle = uint32_t;
using ShaderHandle = uint32_t;

enum class TextureFormat : uint8_t {
    RGBA8 = 0,
    BGRA8 = 1,
    RGB565 = 2,
    DXT1 = 3,
    DXT3 = 4,
    DXT5 = 5,
    D24S8 = 6,
    RGBX8 = 7,
    ASTC_4x4 = 8,
};

inline uint32_t calc_full_mip_levels(uint32_t width, uint32_t height) noexcept {
    uint32_t levels = 1u;
    uint32_t m = width > height ? width : height;
    while (m > 1u) {
        m >>= 1u;
        ++levels;
    }
    return levels;
}

inline size_t calc_astc4x4_level_bytes(uint32_t width, uint32_t height) noexcept {
    return static_cast<size_t>((width + 3u) / 4u) * static_cast<size_t>((height + 3u) / 4u) * 16u;
}

inline size_t calc_astc4x4_mip_bytes(uint32_t width, uint32_t height, uint32_t mip_levels) noexcept {
    size_t total = 0;
    uint32_t w = width;
    uint32_t h = height;
    for (uint32_t lvl = 0; lvl < mip_levels; ++lvl) {
        total += calc_astc4x4_level_bytes(w, h);
        w = w > 1u ? (w >> 1u) : 1u;
        h = h > 1u ? (h >> 1u) : 1u;
    }
    return total;
}

enum class PrimitiveTopology : uint8_t {
    TriangleList = 0,
    TriangleStrip = 1,
    TriangleFan = 2,
    LineList = 3,
};

enum class VertexLayout : uint8_t {
    UiSimple = 0,
    Mesh7Vec4 = 1,
    Quad4Uv = 2,
};

struct BlendState {
    bool enabled = false;
    uint8_t src_factor = 1;
    uint8_t dst_factor = 0;
    uint8_t op = 1;
};

struct DepthState {
    bool test_enabled = true;
    bool write_enabled = true;
    uint8_t compare_func = 4;
};

struct Viewport {
    float x = 0.0f;
    float y = 0.0f;
    float width = 1280.0f;
    float height = 720.0f;
    float min_depth = 0.0f;
    float max_depth = 1.0f;
};

class Backend {
public:
    virtual ~Backend() = default;

    virtual bool init(uint32_t width, uint32_t height) = 0;
    // OpenGL FBOs place texture v=0 at NDC y=-1 (bottom), whereas Deko3d OriginUpperLeft places v=0 at NDC y=+1 (top).
    virtual bool needs_rtt_y_flip() const { return false; }
    virtual bool supports_astc() const { return false; }
    virtual void shutdown() = 0;
    virtual void begin_frame() = 0;
    virtual void end_frame_and_present() = 0;

    virtual void set_viewport(const Viewport& vp) = 0;
    virtual void clear(uint32_t flags, uint32_t argb, float depth, uint8_t stencil) = 0;

    virtual BufferHandle create_buffer(size_t size, bool dynamic, bool is_index) = 0;
    virtual void update_buffer(BufferHandle h, size_t offset, const void* data, size_t size) = 0;
    virtual void destroy_buffer(BufferHandle h) = 0;

    virtual TextureHandle create_texture(uint32_t width, uint32_t height, TextureFormat fmt, bool render_target) = 0;
    virtual TextureHandle create_texture_mips(uint32_t width, uint32_t height, uint32_t mip_levels,
                                              TextureFormat fmt, bool opaque_alpha) {
        (void)mip_levels;
        const TextureFormat eff = (fmt == TextureFormat::RGBA8 && opaque_alpha) ? TextureFormat::RGBX8 : fmt;
        return create_texture(width, height, eff, false);
    }
    virtual void update_texture(TextureHandle h, const void* data, size_t size) = 0;
    virtual void update_texture_mips(TextureHandle h, const void* data, size_t size,
                                     uint32_t mip_levels, bool all_pixels_opaque) {
        (void)mip_levels;
        (void)all_pixels_opaque;
        update_texture(h, data, size);
    }
    virtual bool read_texture(TextureHandle h, uint8_t* rgba_out, size_t size) {
        (void)h; (void)rgba_out; (void)size; return false;
    }
    virtual void destroy_texture(TextureHandle h) = 0;
    virtual void set_render_target(TextureHandle color, TextureHandle depth) = 0;

    virtual ShaderHandle load_shader_pair(uint32_t vs_id, uint32_t ps_id) = 0;
    virtual void bind_shaders(ShaderHandle pair) = 0;
    virtual void set_vs_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) = 0;
    virtual void set_ps_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) = 0;

    virtual void set_blend_state(const BlendState& state) = 0;
    virtual void set_depth_state(const DepthState& state) = 0;
    virtual void set_cull_mode(uint8_t d3d_cull_mode, bool flip_winding = false) {
        (void)d3d_cull_mode; (void)flip_winding;
    }
    virtual void bind_texture(uint32_t stage, TextureHandle tex) = 0;
    virtual void set_sampler_wrap(uint32_t stage, uint8_t addr_u, uint8_t addr_v) {
        (void)stage; (void)addr_u; (void)addr_v;
    }
    virtual void set_sampler_filter(uint32_t stage, bool point_filter, bool no_mip) {
        (void)stage; (void)point_filter; (void)no_mip;
    }
    virtual void draw_indexed(PrimitiveTopology topo, BufferHandle vb, uint32_t stride, BufferHandle ib, uint32_t index_count,
                              uint32_t start_index = 0, int32_t base_vertex = 0,
                              VertexLayout layout = VertexLayout::UiSimple, bool index_32bit = false) = 0;
    virtual void add_d3d9_cpu_ns(uint64_t /*ns*/) {}
};

} // namespace zweinx::rhi
