#include "rhi/rhi_deko3d.hpp"

#include <cstring>
#include <switch.h>

namespace zweinx::rhi {
namespace {

constexpr uint32_t kCmdBufSize = 256u * 1024u;
constexpr uint32_t kDataPoolSize = 16u * 1024u * 1024u;

uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

} // namespace

Deko3dBackend::~Deko3dBackend() {
    shutdown();
}

bool Deko3dBackend::init(uint32_t width, uint32_t height) {
    if (initialized_) {
        return true;
    }
    width_ = width;
    height_ = height;

    device_ = dk::DeviceMaker{}.create();
    queue_ = dk::QueueMaker{device_}.setFlags(DkQueueFlags_Graphics).create();

    dk::ImageLayoutMaker layout_maker{device_};
    layout_maker.setFlags(DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression);
    layout_maker.setFormat(DkImageFormat_RGBA8_Unorm);
    layout_maker.setDimensions(width_, height_);

    dk::ImageLayout fb_layout;
    layout_maker.initialize(fb_layout);

    const uint32_t fb_size = align_up(static_cast<uint32_t>(fb_layout.getSize()), DK_MEMBLOCK_ALIGNMENT);
    fb_memblock_ = dk::MemBlockMaker{device_, kNumFramebuffers * fb_size}
        .setFlags(DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
        .create();

    std::array<DkImage const*, kNumFramebuffers> swap_imgs{};
    for (uint32_t i = 0; i < kNumFramebuffers; ++i) {
        framebuffers_[i].initialize(fb_layout, fb_memblock_, i * fb_size);
        swap_imgs[i] = &framebuffers_[i];
    }

    swapchain_ = dk::SwapchainMaker{device_, nwindowGetDefault(), swap_imgs}.create();

    cmdbuf_memblock_ = dk::MemBlockMaker{device_, kCmdBufSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();
    cmdbuf_ = dk::CmdBufMaker{device_}.create();
    cmdbuf_.addMemory(cmdbuf_memblock_, 0, kCmdBufSize);

    data_memblock_ = dk::MemBlockMaker{device_, kDataPoolSize}
        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
        .create();

    initialized_ = true;
    return true;
}

void Deko3dBackend::shutdown() {
    if (!initialized_) {
        return;
    }
    queue_.waitIdle();
    swapchain_.destroy();
    cmdbuf_.destroy();
    data_memblock_.destroy();
    cmdbuf_memblock_.destroy();
    fb_memblock_.destroy();
    queue_.destroy();
    device_.destroy();
    buffers_.clear();
    initialized_ = false;
}

void Deko3dBackend::begin_frame() {
    if (!initialized_) return;
    current_slot_ = queue_.acquireImage(swapchain_);
    cmdbuf_.clear();
    dk::ImageView color_target{framebuffers_[current_slot_]};
    cmdbuf_.bindRenderTargets(&color_target, nullptr);
    const DkViewport vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    const DkScissor sc{0, 0, width_, height_};
    cmdbuf_.setViewports(0, {vp});
    cmdbuf_.setScissors(0, {sc});
}

void Deko3dBackend::end_frame_and_present() {
    if (!initialized_ || current_slot_ < 0) return;
    cmdbuf_.barrier(DkBarrier_Fragments, 0);
    queue_.submitCommands(cmdbuf_.finishList());
    queue_.presentImage(swapchain_, current_slot_);
    current_slot_ = -1;
}

void Deko3dBackend::set_viewport(const Viewport& vp) {
    if (!initialized_) return;
    const DkViewport dkvp{vp.x, vp.y, vp.width, vp.height, vp.min_depth, vp.max_depth};
    cmdbuf_.setViewports(0, {dkvp});
}

void Deko3dBackend::clear(uint32_t flags, uint32_t argb, float /*depth*/, uint8_t /*stencil*/) {
    if (!initialized_) return;
    if (flags & 1u) {
        const float r = static_cast<float>((argb >> 16) & 0xffu) / 255.0f;
        const float g = static_cast<float>((argb >> 8) & 0xffu) / 255.0f;
        const float b = static_cast<float>(argb & 0xffu) / 255.0f;
        const float a = static_cast<float>((argb >> 24) & 0xffu) / 255.0f;
        cmdbuf_.clearColor(0, DkColorMask_RGBA, r, g, b, a);
    }
}

BufferHandle Deko3dBackend::create_buffer(size_t size, bool /*dynamic*/, bool is_index) {
    const uint32_t off = align_up(data_cursor_, 256u);
    if (off + size > kDataPoolSize) {
        return 0;
    }
    data_cursor_ = off + static_cast<uint32_t>(size);
    const uint32_t h = next_handle_++;
    buffers_[h] = DkBuf{off, size, is_index};
    return h;
}

void Deko3dBackend::update_buffer(BufferHandle h, size_t offset, const void* data, size_t size) {
    auto it = buffers_.find(h);
    if (it == buffers_.end() || !data || offset + size > it->second.size) return;
    auto* dst = static_cast<uint8_t*>(data_memblock_.getCpuAddr()) + it->second.offset + offset;
    std::memcpy(dst, data, size);
}

void Deko3dBackend::destroy_buffer(BufferHandle h) {
    buffers_.erase(h);
}

TextureHandle Deko3dBackend::create_texture(uint32_t /*width*/, uint32_t /*height*/, TextureFormat /*fmt*/, bool /*render_target*/) {
    return next_handle_++;
}

void Deko3dBackend::update_texture(TextureHandle /*h*/, const void* /*data*/, size_t /*size*/) {}
void Deko3dBackend::destroy_texture(TextureHandle /*h*/) {}
void Deko3dBackend::set_render_target(TextureHandle /*color*/, TextureHandle /*depth*/) {}
ShaderHandle Deko3dBackend::load_shader_pair(uint32_t /*vs_id*/, uint32_t /*ps_id*/) { return 1; }
void Deko3dBackend::bind_shaders(ShaderHandle /*pair*/) {}
void Deko3dBackend::set_vs_constants(uint32_t /*start_reg*/, const float* /*vec4_data*/, uint32_t /*vec4_count*/) {}
void Deko3dBackend::set_ps_constants(uint32_t /*start_reg*/, const float* /*vec4_data*/, uint32_t /*vec4_count*/) {}

void Deko3dBackend::set_blend_state(const BlendState& state) {
    if (!initialized_) return;
    dk::ColorState cs;
    cs.setBlendEnable(0, state.enabled);
    cmdbuf_.bindColorState(cs);
}

void Deko3dBackend::set_depth_state(const DepthState& state) {
    if (!initialized_) return;
    dk::DepthStencilState ds;
    ds.setDepthTestEnable(state.test_enabled);
    ds.setDepthWriteEnable(state.write_enabled);
    cmdbuf_.bindDepthStencilState(ds);
}

void Deko3dBackend::bind_texture(uint32_t /*stage*/, TextureHandle /*tex*/) {}

void Deko3dBackend::draw_indexed(PrimitiveTopology /*topo*/, BufferHandle vb, uint32_t stride, BufferHandle ib, uint32_t index_count) {
    if (!initialized_) return;
    auto vbit = buffers_.find(vb);
    auto ibit = buffers_.find(ib);
    if (vbit == buffers_.end() || ibit == buffers_.end()) return;
    const DkGpuAddr base = data_memblock_.getGpuAddr();
    cmdbuf_.bindVtxBuffer(0, base + vbit->second.offset, static_cast<uint32_t>(vbit->second.size));
    cmdbuf_.bindVtxBufferState({DkVtxBufferState{stride, 0}});
    cmdbuf_.bindIdxBuffer(DkIdxFormat_Uint16, base + ibit->second.offset);
    cmdbuf_.drawIndexed(DkPrimitive_Triangles, index_count, 1, 0, 0, 0);
}

} // namespace zweinx::rhi
