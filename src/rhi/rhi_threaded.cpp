#include "rhi/rhi_threaded.hpp"

#include <algorithm>
#include <cstring>

namespace zweinx::rhi {

namespace {

constexpr size_t align8(size_t n) noexcept {
    return (n + 7u) & ~size_t(7u);
}

struct CmdViewport { Viewport vp; };
struct CmdClear { uint32_t flags; uint32_t argb; float depth; uint8_t stencil; };
struct CmdUpdateBuffer { BufferHandle h; size_t offset; size_t size; };
struct CmdHandle { uint32_t h; };
struct CmdUpdateTexture { TextureHandle h; size_t size; };
struct CmdUpdateTextureMips { TextureHandle h; size_t size; uint32_t mip_levels; uint8_t all_opaque; };
struct CmdSetRenderTarget { TextureHandle color; TextureHandle depth; };
struct CmdSetConsts { uint32_t start_reg; uint32_t vec4_count; };
struct CmdBlend { BlendState state; };
struct CmdDepth { DepthState state; };
struct CmdCull { uint8_t mode; uint8_t flip; };
struct CmdBindTex { uint32_t stage; TextureHandle tex; };
struct CmdSampWrap { uint32_t stage; uint8_t u; uint8_t v; };
struct CmdSampFilter { uint32_t stage; uint8_t point; uint8_t no_mip; };
struct CmdDrawIndexed {
    PrimitiveTopology topo;
    VertexLayout layout;
    uint8_t index_32bit;
    uint8_t pad;
    BufferHandle vb;
    uint32_t stride;
    BufferHandle ib;
    uint32_t index_count;
    uint32_t start_index;
    int32_t base_vertex;
};
struct CmdCpuNs { uint64_t ns; };

} // namespace

ThreadedRhiBackend::ThreadedRhiBackend(std::unique_ptr<Backend> inner, int worker_core_id)
    : inner_(std::move(inner)), worker_core_id_(worker_core_id) {
    for (size_t i = 0; i < kChunkCount; ++i) {
        chunks_[i].buf.resize(kChunkBytes);
        chunks_[i].used = 0;
        free_queue_.push_back(static_cast<int>(i));
    }
}

ThreadedRhiBackend::~ThreadedRhiBackend() {
    stop_worker();
}

void ThreadedRhiBackend::start_worker() {
    if (worker_started_) return;
    worker_stop_ = false;
    worker_started_ = true;
#if defined(__SWITCH__)
    const Result rc = threadCreate(
        &worker_thread_,
        [](void* arg) {
            static_cast<ThreadedRhiBackend*>(arg)->worker_loop();
        },
        this, nullptr, 0x100000u, 0x2Bu, worker_core_id_);
    if (R_SUCCEEDED(rc)) {
        has_nx_thread_ = true;
        threadStart(&worker_thread_);
    } else {
        worker_started_ = false;
    }
#else
    worker_thread_ = std::thread([this]() { worker_loop(); });
#endif
}

void ThreadedRhiBackend::stop_worker() {
    if (!worker_started_) return;
    submit_active_chunk();
    {
        std::lock_guard<std::mutex> lk(queue_mtx_);
        worker_stop_ = true;
    }
    queue_cv_.notify_all();
#if defined(__SWITCH__)
    if (has_nx_thread_) {
        threadWaitForExit(&worker_thread_);
        threadClose(&worker_thread_);
        has_nx_thread_ = false;
    }
#else
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
#endif
    worker_started_ = false;
}

void ThreadedRhiBackend::acquire_active_chunk() {
    if (active_chunk_ >= 0) return;
    std::unique_lock<std::mutex> lk(queue_mtx_);
    queue_cv_.wait(lk, [&]() { return !free_queue_.empty(); });
    active_chunk_ = free_queue_.back();
    free_queue_.pop_back();
    chunks_[active_chunk_].used = 0;
}

void ThreadedRhiBackend::submit_active_chunk() {
    if (active_chunk_ < 0) return;
    const int idx = active_chunk_;
    active_chunk_ = -1;
    if (chunks_[idx].used == 0) {
        std::lock_guard<std::mutex> lk(queue_mtx_);
        free_queue_.push_back(idx);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(queue_mtx_);
        ready_queue_.push_back(idx);
    }
    queue_cv_.notify_one();
}

uint8_t* ThreadedRhiBackend::alloc_cmd(CmdType type, size_t total_bytes) {
    const size_t aligned = align8(total_bytes);
    if (active_chunk_ >= 0 && chunks_[active_chunk_].used + aligned > kChunkBytes) {
        submit_active_chunk();
    }
    acquire_active_chunk();
    Chunk& c = chunks_[active_chunk_];
    uint8_t* p = c.buf.data() + c.used;
    c.used += aligned;
    CmdHeader hdr{type, 0, 0, static_cast<uint32_t>(aligned)};
    std::memcpy(p, &hdr, sizeof(hdr));
    return p + sizeof(hdr);
}

void ThreadedRhiBackend::run_sync(std::function<void(Backend&)> fn) {
    if (!worker_started_) {
        fn(*inner_);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(sync_mtx_);
        sync_fn_ = std::move(fn);
        sync_done_ = false;
    }
    (void)alloc_cmd(CmdType::SyncCall, sizeof(CmdHeader));
    submit_active_chunk();
    std::unique_lock<std::mutex> lk(sync_mtx_);
    sync_cv_.wait(lk, [&]() { return sync_done_; });
}

void ThreadedRhiBackend::enqueue_custom(std::function<void(Backend&)> fn) {
    run_sync(std::move(fn));
}

void ThreadedRhiBackend::flush() {
    run_sync([](Backend&) {});
}

void ThreadedRhiBackend::worker_loop() {
    while (true) {
        int idx = -1;
        {
            std::unique_lock<std::mutex> lk(queue_mtx_);
            queue_cv_.wait(lk, [&]() { return !ready_queue_.empty() || worker_stop_; });
            if (ready_queue_.empty() && worker_stop_) break;
            idx = ready_queue_.front();
            ready_queue_.erase(ready_queue_.begin());
        }
        execute_chunk(chunks_[idx]);
        {
            std::lock_guard<std::mutex> lk(queue_mtx_);
            chunks_[idx].used = 0;
            free_queue_.push_back(idx);
        }
        queue_cv_.notify_one();
    }
}

void ThreadedRhiBackend::execute_chunk(const Chunk& chunk) {
    size_t pos = 0;
    const uint8_t* base = chunk.buf.data();
    while (pos + sizeof(CmdHeader) <= chunk.used) {
        CmdHeader hdr{};
        std::memcpy(&hdr, base + pos, sizeof(hdr));
        const uint8_t* body = base + pos + sizeof(CmdHeader);
        pos += hdr.total_bytes;

        switch (hdr.type) {
            case CmdType::BeginFrame:
                inner_->begin_frame();
                break;
            case CmdType::EndFrameAndPresent:
                inner_->end_frame_and_present();
                {
                    std::lock_guard<std::mutex> lk(frame_mtx_);
                    ++frames_completed_;
                }
                frame_cv_.notify_all();
                break;
            case CmdType::SetViewport: {
                CmdViewport c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->set_viewport(c.vp);
                break;
            }
            case CmdType::Clear: {
                CmdClear c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->clear(c.flags, c.argb, c.depth, c.stencil);
                break;
            }
            case CmdType::UpdateBuffer: {
                CmdUpdateBuffer c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->update_buffer(c.h, c.offset, body + sizeof(c), c.size);
                break;
            }
            case CmdType::DestroyBuffer: {
                CmdHandle c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->destroy_buffer(c.h);
                break;
            }
            case CmdType::UpdateTexture: {
                CmdUpdateTexture c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->update_texture(c.h, body + sizeof(c), c.size);
                break;
            }
            case CmdType::UpdateTextureMips: {
                CmdUpdateTextureMips c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->update_texture_mips(c.h, body + sizeof(c), c.size, c.mip_levels, c.all_opaque != 0);
                break;
            }
            case CmdType::DestroyTexture: {
                CmdHandle c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->destroy_texture(c.h);
                break;
            }
            case CmdType::SetRenderTarget: {
                CmdSetRenderTarget c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->set_render_target(c.color, c.depth);
                break;
            }
            case CmdType::BindShaders: {
                CmdHandle c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->bind_shaders(c.h);
                break;
            }
            case CmdType::SetVsConstants: {
                CmdSetConsts c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->set_vs_constants(c.start_reg, reinterpret_cast<const float*>(body + sizeof(c)), c.vec4_count);
                break;
            }
            case CmdType::SetPsConstants: {
                CmdSetConsts c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->set_ps_constants(c.start_reg, reinterpret_cast<const float*>(body + sizeof(c)), c.vec4_count);
                break;
            }
            case CmdType::SetBlendState: {
                CmdBlend c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->set_blend_state(c.state);
                break;
            }
            case CmdType::SetDepthState: {
                CmdDepth c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->set_depth_state(c.state);
                break;
            }
            case CmdType::SetCullMode: {
                CmdCull c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->set_cull_mode(c.mode, c.flip != 0);
                break;
            }
            case CmdType::BindTexture: {
                CmdBindTex c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->bind_texture(c.stage, c.tex);
                break;
            }
            case CmdType::SetSamplerWrap: {
                CmdSampWrap c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->set_sampler_wrap(c.stage, c.u, c.v);
                break;
            }
            case CmdType::SetSamplerFilter: {
                CmdSampFilter c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->set_sampler_filter(c.stage, c.point != 0, c.no_mip != 0);
                break;
            }
            case CmdType::DrawIndexed: {
                CmdDrawIndexed c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->draw_indexed(c.topo, c.vb, c.stride, c.ib, c.index_count,
                                     c.start_index, c.base_vertex, c.layout, c.index_32bit != 0);
                break;
            }
            case CmdType::AddD3d9CpuNs: {
                CmdCpuNs c{};
                std::memcpy(&c, body, sizeof(c));
                inner_->add_d3d9_cpu_ns(c.ns);
                break;
            }
            case CmdType::SyncCall: {
                std::function<void(Backend&)> fn;
                {
                    std::lock_guard<std::mutex> lk(sync_mtx_);
                    fn = std::move(sync_fn_);
                }
                if (fn) fn(*inner_);
                {
                    std::lock_guard<std::mutex> lk(sync_mtx_);
                    sync_done_ = true;
                }
                sync_cv_.notify_all();
                break;
            }
        }
    }
}

bool ThreadedRhiBackend::init(uint32_t width, uint32_t height) {
    start_worker();
    bool ok = false;
    run_sync([&](Backend& b) { ok = b.init(width, height); });
    if (!ok) {
        stop_worker();
    }
    return ok;
}

void ThreadedRhiBackend::shutdown() {
    if (worker_started_) {
        run_sync([](Backend& b) { b.shutdown(); });
        stop_worker();
    } else if (inner_) {
        inner_->shutdown();
    }
}

void ThreadedRhiBackend::begin_frame() {
    if (!worker_started_) { inner_->begin_frame(); return; }
    (void)alloc_cmd(CmdType::BeginFrame, sizeof(CmdHeader));
}

void ThreadedRhiBackend::end_frame_and_present() {
    if (!worker_started_) { inner_->end_frame_and_present(); return; }
    (void)alloc_cmd(CmdType::EndFrameAndPresent, sizeof(CmdHeader));
    submit_active_chunk();
    const uint64_t submitted = ++frames_submitted_;
    std::unique_lock<std::mutex> lk(frame_mtx_);
    frame_cv_.wait(lk, [&]() { return (submitted - frames_completed_) < kMaxFramesInFlight; });
}

void ThreadedRhiBackend::set_viewport(const Viewport& vp) {
    if (!worker_started_) { inner_->set_viewport(vp); return; }
    CmdViewport c{vp};
    std::memcpy(alloc_cmd(CmdType::SetViewport, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

void ThreadedRhiBackend::clear(uint32_t flags, uint32_t argb, float depth, uint8_t stencil) {
    if (!worker_started_) { inner_->clear(flags, argb, depth, stencil); return; }
    CmdClear c{flags, argb, depth, stencil};
    std::memcpy(alloc_cmd(CmdType::Clear, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

BufferHandle ThreadedRhiBackend::create_buffer(size_t size, bool dynamic, bool is_index) {
    BufferHandle h = 0;
    run_sync([&](Backend& b) { h = b.create_buffer(size, dynamic, is_index); });
    return h;
}

void ThreadedRhiBackend::update_buffer(BufferHandle h, size_t offset, const void* data, size_t size) {
    if (!worker_started_) { inner_->update_buffer(h, offset, data, size); return; }
    if (!data || size == 0) return;
    const size_t total = sizeof(CmdHeader) + sizeof(CmdUpdateBuffer) + size;
    if (total > kChunkBytes) {
        run_sync([&](Backend& b) { b.update_buffer(h, offset, data, size); });
        return;
    }
    uint8_t* dst = alloc_cmd(CmdType::UpdateBuffer, total);
    CmdUpdateBuffer c{h, offset, size};
    std::memcpy(dst, &c, sizeof(c));
    std::memcpy(dst + sizeof(c), data, size);
    if (active_chunk_ >= 0 && chunks_[active_chunk_].used >= kMidFrameFlushBytes) {
        submit_active_chunk();
    }
}

void ThreadedRhiBackend::destroy_buffer(BufferHandle h) {
    if (!worker_started_) { inner_->destroy_buffer(h); return; }
    CmdHandle c{h};
    std::memcpy(alloc_cmd(CmdType::DestroyBuffer, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

TextureHandle ThreadedRhiBackend::create_texture(uint32_t width, uint32_t height, TextureFormat fmt, bool render_target) {
    TextureHandle h = 0;
    run_sync([&](Backend& b) { h = b.create_texture(width, height, fmt, render_target); });
    return h;
}

TextureHandle ThreadedRhiBackend::create_texture_mips(uint32_t width, uint32_t height, uint32_t mip_levels,
                                                      TextureFormat fmt, bool opaque_alpha) {
    TextureHandle h = 0;
    run_sync([&](Backend& b) { h = b.create_texture_mips(width, height, mip_levels, fmt, opaque_alpha); });
    return h;
}

void ThreadedRhiBackend::update_texture(TextureHandle h, const void* data, size_t size) {
    if (!worker_started_) { inner_->update_texture(h, data, size); return; }
    if (!data || size == 0) return;
    const size_t total = sizeof(CmdHeader) + sizeof(CmdUpdateTexture) + size;
    if (total > kChunkBytes / 2u) {
        run_sync([&](Backend& b) { b.update_texture(h, data, size); });
        return;
    }
    uint8_t* dst = alloc_cmd(CmdType::UpdateTexture, total);
    CmdUpdateTexture c{h, size};
    std::memcpy(dst, &c, sizeof(c));
    std::memcpy(dst + sizeof(c), data, size);
}

void ThreadedRhiBackend::update_texture_mips(TextureHandle h, const void* data, size_t size,
                                             uint32_t mip_levels, bool all_pixels_opaque) {
    if (!worker_started_) { inner_->update_texture_mips(h, data, size, mip_levels, all_pixels_opaque); return; }
    if (!data || size == 0) return;
    const size_t total = sizeof(CmdHeader) + sizeof(CmdUpdateTextureMips) + size;
    if (total > kChunkBytes / 2u) {
        run_sync([&](Backend& b) { b.update_texture_mips(h, data, size, mip_levels, all_pixels_opaque); });
        return;
    }
    uint8_t* dst = alloc_cmd(CmdType::UpdateTextureMips, total);
    CmdUpdateTextureMips c{h, size, mip_levels, all_pixels_opaque ? uint8_t(1) : uint8_t(0)};
    std::memcpy(dst, &c, sizeof(c));
    std::memcpy(dst + sizeof(c), data, size);
}

bool ThreadedRhiBackend::read_texture(TextureHandle h, uint8_t* rgba_out, size_t size) {
    bool ok = false;
    run_sync([&](Backend& b) { ok = b.read_texture(h, rgba_out, size); });
    return ok;
}

void ThreadedRhiBackend::destroy_texture(TextureHandle h) {
    if (!worker_started_) { inner_->destroy_texture(h); return; }
    CmdHandle c{h};
    std::memcpy(alloc_cmd(CmdType::DestroyTexture, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

void ThreadedRhiBackend::set_render_target(TextureHandle color, TextureHandle depth) {
    if (!worker_started_) { inner_->set_render_target(color, depth); return; }
    CmdSetRenderTarget c{color, depth};
    std::memcpy(alloc_cmd(CmdType::SetRenderTarget, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

ShaderHandle ThreadedRhiBackend::load_shader_pair(uint32_t vs_id, uint32_t ps_id) {
    // Preloaded shader table is immutable after init(); safe to read directly without stalling Core 1.
    return inner_->load_shader_pair(vs_id, ps_id);
}

void ThreadedRhiBackend::bind_shaders(ShaderHandle pair) {
    if (!worker_started_) { inner_->bind_shaders(pair); return; }
    CmdHandle c{pair};
    std::memcpy(alloc_cmd(CmdType::BindShaders, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

void ThreadedRhiBackend::set_vs_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) {
    if (!worker_started_) { inner_->set_vs_constants(start_reg, vec4_data, vec4_count); return; }
    if (!vec4_data || vec4_count == 0) return;
    const size_t bytes = static_cast<size_t>(vec4_count) * 16u;
    uint8_t* dst = alloc_cmd(CmdType::SetVsConstants, sizeof(CmdHeader) + sizeof(CmdSetConsts) + bytes);
    CmdSetConsts c{start_reg, vec4_count};
    std::memcpy(dst, &c, sizeof(c));
    std::memcpy(dst + sizeof(c), vec4_data, bytes);
}

void ThreadedRhiBackend::set_ps_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) {
    if (!worker_started_) { inner_->set_ps_constants(start_reg, vec4_data, vec4_count); return; }
    if (!vec4_data || vec4_count == 0) return;
    const size_t bytes = static_cast<size_t>(vec4_count) * 16u;
    uint8_t* dst = alloc_cmd(CmdType::SetPsConstants, sizeof(CmdHeader) + sizeof(CmdSetConsts) + bytes);
    CmdSetConsts c{start_reg, vec4_count};
    std::memcpy(dst, &c, sizeof(c));
    std::memcpy(dst + sizeof(c), vec4_data, bytes);
}

void ThreadedRhiBackend::set_blend_state(const BlendState& state) {
    if (!worker_started_) { inner_->set_blend_state(state); return; }
    CmdBlend c{state};
    std::memcpy(alloc_cmd(CmdType::SetBlendState, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

void ThreadedRhiBackend::set_depth_state(const DepthState& state) {
    if (!worker_started_) { inner_->set_depth_state(state); return; }
    CmdDepth c{state};
    std::memcpy(alloc_cmd(CmdType::SetDepthState, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

void ThreadedRhiBackend::set_cull_mode(uint8_t d3d_cull_mode, bool flip_winding) {
    if (!worker_started_) { inner_->set_cull_mode(d3d_cull_mode, flip_winding); return; }
    CmdCull c{d3d_cull_mode, flip_winding ? uint8_t(1) : uint8_t(0)};
    std::memcpy(alloc_cmd(CmdType::SetCullMode, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

void ThreadedRhiBackend::bind_texture(uint32_t stage, TextureHandle tex) {
    if (!worker_started_) { inner_->bind_texture(stage, tex); return; }
    CmdBindTex c{stage, tex};
    std::memcpy(alloc_cmd(CmdType::BindTexture, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

void ThreadedRhiBackend::set_sampler_wrap(uint32_t stage, uint8_t addr_u, uint8_t addr_v) {
    if (!worker_started_) { inner_->set_sampler_wrap(stage, addr_u, addr_v); return; }
    CmdSampWrap c{stage, addr_u, addr_v};
    std::memcpy(alloc_cmd(CmdType::SetSamplerWrap, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

void ThreadedRhiBackend::set_sampler_filter(uint32_t stage, bool point_filter, bool no_mip) {
    if (!worker_started_) { inner_->set_sampler_filter(stage, point_filter, no_mip); return; }
    CmdSampFilter c{stage, point_filter ? uint8_t(1) : uint8_t(0), no_mip ? uint8_t(1) : uint8_t(0)};
    std::memcpy(alloc_cmd(CmdType::SetSamplerFilter, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

void ThreadedRhiBackend::draw_indexed(PrimitiveTopology topo, BufferHandle vb, uint32_t stride, BufferHandle ib,
                                      uint32_t index_count, uint32_t start_index, int32_t base_vertex,
                                      VertexLayout layout, bool index_32bit) {
    if (!worker_started_) {
        inner_->draw_indexed(topo, vb, stride, ib, index_count, start_index, base_vertex, layout, index_32bit);
        return;
    }
    CmdDrawIndexed c{topo, layout, index_32bit ? uint8_t(1) : uint8_t(0), 0,
                     vb, stride, ib, index_count, start_index, base_vertex};
    std::memcpy(alloc_cmd(CmdType::DrawIndexed, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
    if (active_chunk_ >= 0 && chunks_[active_chunk_].used >= kMidFrameFlushBytes) {
        submit_active_chunk();
    }
}

void ThreadedRhiBackend::add_d3d9_cpu_ns(uint64_t ns) {
    if (!worker_started_) { inner_->add_d3d9_cpu_ns(ns); return; }
    CmdCpuNs c{ns};
    std::memcpy(alloc_cmd(CmdType::AddD3d9CpuNs, sizeof(CmdHeader) + sizeof(c)), &c, sizeof(c));
}

} // namespace zweinx::rhi
