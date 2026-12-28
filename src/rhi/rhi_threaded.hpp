#pragma once

#include "rhi/rhi.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#if defined(__SWITCH__)
#include <switch.h>
#else
#include <thread>
#endif

namespace zweinx::rhi {

// Asynchronous SPSC render-thread wrapper around an inner rhi::Backend (e.g. Deko3dBackend on Switch Core 1).
// Core 0 records lightweight POD commands into preallocated 2 MiB chunks with zero locks per draw;
// Core 1 drains chunks continuously in FIFO order, overlapping command-buffer recording and GPU submission
// with game simulation on Core 0.
class ThreadedRhiBackend final : public Backend {
public:
    explicit ThreadedRhiBackend(std::unique_ptr<Backend> inner, int worker_core_id = 1);
    ~ThreadedRhiBackend() override;

    ThreadedRhiBackend(const ThreadedRhiBackend&) = delete;
    ThreadedRhiBackend& operator=(const ThreadedRhiBackend&) = delete;

    Backend* inner() const noexcept { return inner_.get(); }

    bool init(uint32_t width, uint32_t height) override;
    bool needs_rtt_y_flip() const override { return inner_->needs_rtt_y_flip(); }
    bool supports_astc() const override { return inner_->supports_astc(); }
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
    void add_d3d9_cpu_ns(uint64_t ns) override;

    void enqueue_custom(std::function<void(Backend&)> fn);
    void flush();

private:
    static constexpr size_t kChunkCount = 8;
    static constexpr size_t kChunkBytes = 1u * 1024u * 1024u;
    static constexpr size_t kMidFrameFlushBytes = 256u * 1024u;
    static constexpr uint64_t kMaxFramesInFlight = 2;

    struct Chunk {
        std::vector<uint8_t> buf;
        size_t used = 0;
    };

    enum class CmdType : uint8_t {
        BeginFrame = 1,
        EndFrameAndPresent,
        SetViewport,
        Clear,
        UpdateBuffer,
        DestroyBuffer,
        UpdateTexture,
        UpdateTextureMips,
        DestroyTexture,
        SetRenderTarget,
        BindShaders,
        SetVsConstants,
        SetPsConstants,
        SetBlendState,
        SetDepthState,
        SetCullMode,
        BindTexture,
        SetSamplerWrap,
        SetSamplerFilter,
        DrawIndexed,
        AddD3d9CpuNs,
        SyncCall,
    };

    struct CmdHeader {
        CmdType type;
        uint8_t pad0;
        uint16_t pad1;
        uint32_t total_bytes;
    };

    void start_worker();
    void stop_worker();
    void worker_loop();
    void execute_chunk(const Chunk& chunk);

    uint8_t* alloc_cmd(CmdType type, size_t total_bytes);
    void submit_active_chunk();
    void acquire_active_chunk();
    void run_sync(std::function<void(Backend&)> fn);

    std::unique_ptr<Backend> inner_;
    [[maybe_unused]] int worker_core_id_ = 1;
    bool worker_started_ = false;
    bool worker_stop_ = false;

    Chunk chunks_[kChunkCount]{};
    int active_chunk_ = -1;

    std::mutex queue_mtx_;
    std::condition_variable queue_cv_;
    std::vector<int> ready_queue_;
    std::vector<int> free_queue_;

    std::mutex frame_mtx_;
    std::condition_variable frame_cv_;
    uint64_t frames_submitted_ = 0;
    uint64_t frames_completed_ = 0;

    std::mutex sync_mtx_;
    std::condition_variable sync_cv_;
    bool sync_done_ = false;
    std::function<void(Backend&)> sync_fn_;

#if defined(__SWITCH__)
    Thread worker_thread_{};
    bool has_nx_thread_ = false;
#else
    std::thread worker_thread_;
#endif
};

} // namespace zweinx::rhi
